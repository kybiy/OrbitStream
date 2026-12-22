#include "host/CaptureEncodePipeline.h"

#include "host/FrameCadence.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <functional>
#include <thread>

#include "capture/DesktopDuplicator.h"
#include "capture/WindowCapture.h"
#include "core/Clock.h"
#include "core/Geometry.h"
#include "core/Log.h"
#include "encoder/NvencEncoder.h"
#include "platform/D3D11.h"

namespace orbit::host {

using platform::ComPtr;

struct CaptureEncodePipeline::Impl {
    CaptureEncodeOptions options;
    platform::OutputLocation output;
    platform::D3D11Context d3d;
    std::unique_ptr<capture::DesktopDuplicator> duplicator;
    std::unique_ptr<capture::WindowCapture> windowCapture;
    std::unique_ptr<capture::CursorCompositor> cursor;
    std::unique_ptr<platform::VideoProcessor> converter;
    std::unique_ptr<encoder::IVideoEncoder> encoder;
    ComPtr<ID3D11Texture2D> composite;  // desktop + cursor (only when cursor is drawn)

    RateMeter captureRate, encodeRate, encodedBytes;
    TimingMeter convertMs, encodeMs, hostLatencyMs;
    std::atomic<std::uint64_t> framesEncoded{0}, keyframes{0}, captureRestarts{0};
    std::atomic<std::uint32_t> sourceW{0}, sourceH{0};
    std::string adapterName;  // immutable after Create(): safe to read from any thread

    // Game-window diagnostics.
    CaptureHealthMonitor healthMonitor;
    std::atomic<CaptureHealth> health{CaptureHealth::WaitingFirstFrame};
    std::atomic<std::uint64_t> framesAcquired{0}, windowSwitches{0};
    std::atomic<std::int64_t> lastFrameAgeUs{0};
    std::atomic<std::uint8_t> lastMaxLuma{0}, lastMeanLuma{0};
    std::atomic<std::uintptr_t> targetWindowAtomic{0};
    ComPtr<ID3D11Texture2D> lumaStaging;  // 8x8 BGRA sample grid
    bool lumaPending = false;

    // Copies an 8x8 grid of single pixels from the capture texture (no full readback).
    void QueueLumaSample(ID3D11Texture2D* src, std::uint32_t w, std::uint32_t h) {
        if (!src || w < 16 || h < 16) return;
        if (!lumaStaging) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = 8;
            d.Height = 8;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(d3d.device->CreateTexture2D(&d, nullptr, &lumaStaging))) return;
        }
        for (UINT gy = 0; gy < 8; ++gy) {
            for (UINT gx = 0; gx < 8; ++gx) {
                const UINT x = (2 * gx + 1) * w / 16, y = (2 * gy + 1) * h / 16;
                const D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
                d3d.context->CopySubresourceRegion(lumaStaging.Get(), 0, gx, gy, 0, src, 0, &box);
            }
        }
        lumaPending = true;
    }

    // Reads the previous sample without stalling the GPU (DO_NOT_WAIT).
    void CollectLumaSample(std::int64_t nowUs) {
        if (!lumaPending || !lumaStaging) return;
        D3D11_MAPPED_SUBRESOURCE map{};
        const HRESULT hr = d3d.context->Map(lumaStaging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
        lumaPending = false;
        if (FAILED(hr)) return;
        std::uint8_t px[8 * 8 * 4];
        for (int row = 0; row < 8; ++row) {
            std::memcpy(px + row * 32, static_cast<const std::uint8_t*>(map.pData) + row * map.RowPitch, 32);
        }
        d3d.context->Unmap(lumaStaging.Get(), 0);
        const auto s = ComputeLuma(px);
        healthMonitor.OnLuma(s, nowUs);
        lastMaxLuma = s.maxLuma;
        lastMeanLuma = s.meanLuma;
    }

    std::uint32_t CaptureWidth() const noexcept {
        return options.sourceKind == CaptureSourceKind::GameWindow
                   ? (windowCapture ? windowCapture->Width() : 0)
                   : (duplicator ? duplicator->Width() : 0);
    }
    std::uint32_t CaptureHeight() const noexcept {
        return options.sourceKind == CaptureSourceKind::GameWindow
                   ? (windowCapture ? windowCapture->Height() : 0)
                   : (duplicator ? duplicator->Height() : 0);
    }

    Status EnsureConverter() {
        const auto w = CaptureWidth(), h = CaptureHeight();
        if (w == 0 || h == 0) return Ok();
        if (converter && converter->InputWidth() == w && converter->InputHeight() == h) return Ok();
        auto vp = platform::VideoProcessor::Create(d3d.device.Get(), w, h, options.video.width, options.video.height,
                                                   options.video.fps, platform::VideoProcessor::Space::RgbFull709,
                                                   platform::VideoProcessor::Space::YuvStudio709);
        if (!vp) return std::unexpected(vp.error());
        converter = std::move(*vp);
        if (options.sourceKind == CaptureSourceKind::DesktopDiagnostic && options.video.captureCursor) {
            auto tex = platform::CreateTexture2D(d3d.device.Get(), w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
            if (!tex) return std::unexpected(tex.error());
            composite = std::move(*tex);
        }
        sourceW = w;
        sourceH = h;
        ORBIT_LOG_INFO("pipeline", "converter configured source={}x{} encode={}x{} mode={}", w, h,
                       options.video.width, options.video.height,
                       options.sourceKind == CaptureSourceKind::GameWindow ? "game-window" : "desktop-diagnostic");
        return Ok();
    }

    Status RecreateDuplicator() {
        duplicator.reset();
        auto out = platform::FindOutput(options.displayIndex);
        if (!out) return std::unexpected(out.error());
        // The display must still be driven by the adapter our device/encoder live on.
        DXGI_ADAPTER_DESC1 a{}, b{};
        out->adapter->GetDesc1(&a);
        output.adapter->GetDesc1(&b);
        if (a.AdapterLuid.LowPart != b.AdapterLuid.LowPart || a.AdapterLuid.HighPart != b.AdapterLuid.HighPart) {
            return MakeError(ErrorCode::DeviceLost, "display moved to another GPU; pipeline must be recreated");
        }
        auto dup = capture::DesktopDuplicator::Create(d3d.device.Get(), *out);
        if (!dup) return std::unexpected(dup.error());
        duplicator = std::move(*dup);
        output = std::move(*out);
        return EnsureConverter();
    }

    Status AttachWindowCapture(HWND target) {
        windowCapture.reset();
        lumaPending = false;
        if (!target || !::IsWindow(target) || !::IsWindowVisible(target)) {
            return MakeError(ErrorCode::Unavailable, "game window not currently available");
        }
        auto wc = capture::WindowCapture::Create(d3d.device.Get(), target, options.video.captureCursor,
                                                  static_cast<std::int64_t>(options.video.wgcMinUpdateIntervalUs), options.video.fps > 60 ? 3u : 2u);
        if (!wc) return std::unexpected(wc.error());
        windowCapture = std::move(*wc);
        options.targetWindow = target;
        targetWindowAtomic = reinterpret_cast<std::uintptr_t>(target);
        healthMonitor.Start(NowUs());
        return EnsureConverter();
    }
};

CaptureEncodePipeline::CaptureEncodePipeline(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
CaptureEncodePipeline::~CaptureEncodePipeline() = default;

Result<std::unique_ptr<CaptureEncodePipeline>> CaptureEncodePipeline::Create(const CaptureEncodeOptions& options) {
    ORBIT_TRY(options.video.Validate());
    auto impl = std::make_unique<Impl>();
    impl->options = options;

    if (options.sourceKind == CaptureSourceKind::GameWindow) {
        HWND target = options.targetWindow ? options.targetWindow : (options.resolveWindow ? options.resolveWindow() : nullptr);
        if (!target) return MakeError(ErrorCode::Unavailable, "no target game window provided");
        auto out = platform::FindOutput(options.displayIndex);
        if (!out) return std::unexpected(out.error());
        impl->output = std::move(*out);
        auto ctx = platform::CreateD3D11Device(impl->output.adapter.Get());
        if (!ctx) return std::unexpected(ctx.error());
        impl->d3d = std::move(*ctx);
        impl->adapterName = platform::AdapterName(impl->output.adapter.Get());

        auto enc = encoder::NvencEncoder::Create(impl->d3d.device.Get(), encoder::EncoderSettings::FromVideoConfig(options.video));
        if (!enc) {
            auto err = enc.error();
            err.message = std::format("hardware encoder unavailable on '{}': {}", impl->adapterName, err.message);
            return std::unexpected(err);
        }
        impl->encoder = std::move(*enc);

        auto wc = capture::WindowCapture::Create(impl->d3d.device.Get(), target, options.video.captureCursor,
                                                 static_cast<std::int64_t>(options.video.wgcMinUpdateIntervalUs), options.video.fps > 60 ? 3u : 2u);
        if (!wc) return std::unexpected(wc.error());
        impl->windowCapture = std::move(*wc);
        impl->options.targetWindow = target;
        impl->targetWindowAtomic = reinterpret_cast<std::uintptr_t>(target);
        impl->healthMonitor.Start(NowUs());
        ORBIT_TRY(impl->EnsureConverter());
        return std::unique_ptr<CaptureEncodePipeline>(new CaptureEncodePipeline(std::move(impl)));
    }

    auto out = platform::FindOutput(options.displayIndex);
    if (!out) return std::unexpected(out.error());
    impl->output = std::move(*out);
    auto ctx = platform::CreateD3D11Device(impl->output.adapter.Get());
    if (!ctx) return std::unexpected(ctx.error());
    impl->d3d = std::move(*ctx);
    impl->adapterName = platform::AdapterName(impl->output.adapter.Get());

    auto enc = encoder::NvencEncoder::Create(impl->d3d.device.Get(), encoder::EncoderSettings::FromVideoConfig(options.video));
    if (!enc) {
        auto err = enc.error();
        err.message = std::format("hardware encoder unavailable on '{}': {}", platform::AdapterName(impl->output.adapter.Get()),
                                  err.message);
        return std::unexpected(err);  // never fall back to software silently
    }
    impl->encoder = std::move(*enc);

    if (options.video.captureCursor) {
        auto cur = capture::CursorCompositor::Create(impl->d3d.device.Get());
        if (!cur) return std::unexpected(cur.error());
        impl->cursor = std::move(*cur);
    }
    auto dup = capture::DesktopDuplicator::Create(impl->d3d.device.Get(), impl->output);
    if (!dup) return std::unexpected(dup.error());
    impl->duplicator = std::move(*dup);
    ORBIT_TRY(impl->EnsureConverter());
    return std::unique_ptr<CaptureEncodePipeline>(new CaptureEncodePipeline(std::move(impl)));
}

Status CaptureEncodePipeline::Run(std::stop_token stop, const FrameSink& sink) {
    auto& m = *impl_;
    const std::int64_t intervalUs = 1'000'000 / m.options.video.fps;
    std::int64_t nextTick = NowUs();
    // R5.4.1: game-window cadence (phase-locked by default; capture_cadence = fixed restores R5.4).
    FrameCadence cadence(intervalUs, m.options.video.phaseLockedCadence ? CadenceMode::PhaseLocked : CadenceMode::FixedTick);
    cadence.Reset(NowUs());
    // R5.4.3: periodic cadence summary in host.log (every 10 s while capturing a game window, and when Run ends).
    CadenceWindow cadenceWin;
    const capture::WindowCapture* cadenceCap = nullptr;
    std::uint64_t cadenceWgc = 0, cadenceDrained = 0;
    std::int64_t cadenceDefaultMinUs = -1, cadenceAppliedMinUs = -1;
    std::int64_t nextCadenceLogUs = 0;
    std::int64_t latestPresentedUs = 0;
    auto logCadence = [&](std::string_view when) {
        if (!cadenceCap) return;
        const auto s = cadenceWin.Make(NowUs(), cadenceWgc, cadenceDrained, cadence.EmptySlots());
        ORBIT_LOG_INFO("cadence",
                       "{} {:.1f}s: targetFps {} wgc {:.1f}/s (superseded {:.1f}/s) images {:.1f}/s encoded {:.1f} fps (interval p50 {:.2f} / p95 {:.2f} / "
                       "max {:.2f} ms) emptySlots {} repeats {} fastSource={} arrivalEwma {:.2f} ms encode {:.2f} ms (p95 {:.2f}) convert(cpu submit) {:.2f} ms "
                       "wait {:.2f} ms/frame minUpdateInterval {} us (Windows default {} us) mode={}",
                       when, s.seconds, m.options.video.fps, s.wgcPerSec, s.drainedPerSec, s.imagesPerSec, s.encodedFps, s.intervalP50Ms, s.intervalP95Ms,
                       s.intervalMaxMs, s.emptySlots, s.repeats, cadence.FastSource() ? 1 : 0, cadence.ArrivalEwmaUs() / 1000.0,
                       s.encodeMs, s.encodeP95Ms, s.convertMs, s.waitMs, cadenceAppliedMinUs, cadenceDefaultMinUs,
                       cadence.Mode() == CadenceMode::PhaseLocked ? "phase-locked" : "fixed");
    };
    struct CadenceFinalLog {
        std::function<void()> fn;
        ~CadenceFinalLog() {
            if (fn) fn();
        }
    } cadenceFinal{[&] { logCadence("cadence summary (capture ended)"); }};
    std::uint64_t frameNumber = 0;
    std::int64_t latestImageUs = 0;
    bool dirty = true;
    bool freshImage = false;
    int restartBackoffMs = 50;
    bool capturePaused = false;
    std::int64_t nextResolveUs = 0, nextHealthUs = 0, nextLumaUs = 0, lastRecoveryUs = 0;
    std::int64_t lastAttachFailLogUs = 0;
    CaptureHealth reportedHealth = CaptureHealth::WaitingFirstFrame;

    auto setPaused = [&](bool p) {
        if (capturePaused != p) {
            capturePaused = p;
            m.healthMonitor.SetPaused(p);
            if (m.options.onCapturePaused) m.options.onCapturePaused(p);
            // The client drops its decoder state on Paused: resume with an IDR so it can decode at once.
            if (!p) {
                keyframeRequested_ = true;
                dirty = true;
            }
        }
    };
    auto attach = [&](HWND target, std::string_view why) -> bool {
        const HWND previous = m.options.targetWindow;
        ORBIT_LOG_INFO("capture-health", "attaching hwnd=0x{:X} ({})", reinterpret_cast<std::uintptr_t>(target), why);
        if (auto st = m.AttachWindowCapture(target); !st) {
            if (NowUs() - lastAttachFailLogUs > 5'000'000) {
                ORBIT_LOG_WARN("pipeline", "cannot capture game window 0x{:X} ({}): {}",
                               reinterpret_cast<std::uintptr_t>(target), why, st.error().Describe());
                lastAttachFailLogUs = NowUs();
            }
            return false;
        }
        if (previous != target) ++m.windowSwitches;
        ++m.captureRestarts;
        reportedHealth = CaptureHealth::WaitingFirstFrame;
        keyframeRequested_ = true;
        dirty = true;
        ORBIT_LOG_INFO("pipeline", "game window capture attached hwnd=0x{:X} ({}) size={}x{}",
                       reinterpret_cast<std::uintptr_t>(target), why, m.windowCapture->Width(), m.windowCapture->Height());
        return true;
    };

    while (!stop.stop_requested()) {
        if (m.options.sourceKind == CaptureSourceKind::GameWindow) {
            const std::int64_t loopNow = NowUs();
            if (m.options.resolveWindow && loopNow >= nextResolveUs) {
                nextResolveUs = loopNow + 250'000;
                const HWND best = m.options.resolveWindow();
                if (best && (!m.windowCapture || best != m.options.targetWindow)) {
                    const bool switching = m.windowCapture && best != m.options.targetWindow;
                    if (attach(best, switching ? "better game window selected" : "window available")) setPaused(false);
                } else if (!best && m.windowCapture && !::IsWindow(m.options.targetWindow)) {
                    m.windowCapture.reset();
                }
            }
            if (!m.windowCapture) {
                // Never fall back to desktop capture: stay paused until the session offers a window
                // (the coordinator decides whether the game has ended).
                setPaused(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }

            // R5.4.1: wait for the next WGC frame or the cadence deadline on a high-resolution timer.
            const std::int64_t now = NowUs();
            const bool pendingWake = dirty || keyframeRequested_.load();
            if (cadenceCap != m.windowCapture.get()) {  // new (or recreated) WGC session: restart the window
                if (cadenceCap) logCadence("cadence summary (capture re-attached)");
                cadenceCap = m.windowCapture.get();
                cadenceWin.Start(now, cadenceCap->ArrivedEvents(), cadenceCap->DrainedFrames(), cadence.EmptySlots());
                cadenceDefaultMinUs = cadenceCap->DefaultMinUpdateIntervalUs();
                cadenceAppliedMinUs = cadenceCap->AppliedMinUpdateIntervalUs();
                nextCadenceLogUs = now + 10'000'000;
            }
            const std::int64_t wakeUs = std::min(cadence.WakeUs(now, pendingWake, m.options.repeatStaticFrames), now + 50'000);
            auto acquired = m.windowCapture->AcquireUntilUs(wakeUs);
            cadenceWin.OnWait(NowUs() - now);
            cadenceWgc = m.windowCapture ? m.windowCapture->ArrivedEvents() : cadenceWgc;
            cadenceDrained = m.windowCapture ? m.windowCapture->DrainedFrames() : cadenceDrained;
            if (!acquired) {
                ORBIT_LOG_INFO("pipeline", "game window capture interrupted (hwnd=0x{:X}): {}",
                               reinterpret_cast<std::uintptr_t>(m.options.targetWindow), acquired.error().Describe());
                m.windowCapture.reset();
                setPaused(true);
                nextResolveUs = 0;
                continue;
            }
            if (acquired->paused) {
                setPaused(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            setPaused(false);
            if (acquired->sizeChanged) {
                ORBIT_TRY(m.EnsureConverter());
                keyframeRequested_ = true;
            }
            if (acquired->newImage) {
                m.captureRate.Add();
                ++m.framesAcquired;
                m.healthMonitor.OnNewFrame(acquired->acquiredUs);
                latestImageUs = acquired->acquiredUs;
                // R5.4.3: cadence follows the DWM composition time, not when this thread got to see the frame
                // (it may have been busy encoding the previous one).
                latestPresentedUs = acquired->presentedUs ? acquired->presentedUs : acquired->acquiredUs;
                cadence.OnNewImage(latestPresentedUs);
                cadenceWin.OnImage();
                dirty = true;
                freshImage = true;
            }

            // Health checkpoint: luma sampling + stall / black detection with bounded recovery.
            const std::int64_t hNow = NowUs();
            m.CollectLumaSample(hNow);
            if (acquired->newImage && !m.lumaPending && hNow >= nextLumaUs && m.windowCapture->HasImage()) {
                m.QueueLumaSample(m.windowCapture->Texture(), m.windowCapture->Width(), m.windowCapture->Height());
                nextLumaUs = hNow + 1'000'000;
            }
            if (hNow >= nextHealthUs) {
                nextHealthUs = hNow + 500'000;
                const auto h = m.healthMonitor.Evaluate(hNow);
                m.health = h;
                m.lastFrameAgeUs = m.healthMonitor.LastFrameAgeUs(hNow);
                if (h != reportedHealth) {
                    const auto luma = m.healthMonitor.LastLuma();
                    const std::string detail = std::format("hwnd=0x{:X} last-frame-age={} ms luma(max={},mean={})",
                                                           reinterpret_cast<std::uintptr_t>(m.options.targetWindow),
                                                           m.lastFrameAgeUs.load() / 1000, luma.maxLuma, luma.meanLuma);
                    if (h == CaptureHealth::Healthy) ORBIT_LOG_INFO("capture-health", "{} {}", ToString(h), detail);
                    else ORBIT_LOG_WARN("capture-health", "{} {}", ToString(h), detail);
                    reportedHealth = h;
                    if (m.options.onHealthChanged) m.options.onHealthChanged(h, detail);
                }
                // Recreate the WGC session at most every 10 s when frames stop arriving from a visible
                // window, and every 30 s for sustained pure-black output (both observed after
                // fullscreen/mode transitions). Never ends the session by itself.
                const bool stalled = h == CaptureHealth::Stalled && !::IsIconic(m.options.targetWindow);
                const bool black = h == CaptureHealth::SuspectedBlack;
                if ((stalled && hNow - lastRecoveryUs > 10'000'000) || (black && hNow - lastRecoveryUs > 30'000'000)) {
                    lastRecoveryUs = hNow;
                    ORBIT_LOG_WARN("capture-health", "recreating window capture ({})", ToString(h));
                    const HWND target = m.options.targetWindow;
                    if (!attach(target, "health recovery")) {
                        m.windowCapture.reset();
                        continue;
                    }
                }
            }

            // R5.4.1: encode a new image as soon as it arrives in its slot (phase-locked cadence, at most one
            // per 1/fps slot) instead of sampling on a free-running tick. See host/FrameCadence.h.
            if (!m.windowCapture->HasImage()) continue;
            const auto decision = cadence.Decide(NowUs(), dirty || keyframeRequested_.load(), m.options.repeatStaticFrames);
            if (!decision.encode) continue;
            const bool forceKey = keyframeRequested_.exchange(false);
            const bool freshEncode = dirty;
            dirty = false;

            if (const auto kbps = requestedBitrate_.exchange(0); kbps != 0) {
                if (auto st = m.encoder->SetBitrate(kbps); !st) ORBIT_LOG_WARN("pipeline", "bitrate change failed: {}", st.error().Describe());
            }

            StopWatch convertTimer;
            const auto cw = m.windowCapture->Width(), ch = m.windowCapture->Height();
            const Rect srcRect{0, 0, static_cast<std::int32_t>(cw), static_cast<std::int32_t>(ch)};
            const Rect dstRect = FitPreservingAspect(cw, ch, m.options.video.width, m.options.video.height);
            ORBIT_TRY(m.converter->Blit(m.windowCapture->Texture(), 0, srcRect, m.encoder->InputTexture(), dstRect));
            const std::int64_t convertUs = convertTimer.ElapsedUs();
            m.convertMs.AddUs(convertUs);

            encoder::EncodedFrame frame;
            const std::int64_t captureUs = latestImageUs != 0 ? latestImageUs : NowUs();
            ORBIT_TRY(m.encoder->Encode(frameNumber++, captureUs, forceKey, frame));
            const std::int64_t encodedNow = NowUs();
            cadence.OnEncoded(encodedNow, freshEncode, latestPresentedUs);
            cadenceWin.OnEncoded(encodedNow, frame.encodeEndUs - frame.encodeStartUs, convertUs, decision.repeat);
            if (encodedNow >= nextCadenceLogUs) {
                logCadence("cadence");
                cadenceWin.Start(encodedNow, cadenceWgc, cadenceDrained, cadence.EmptySlots());
                nextCadenceLogUs = encodedNow + 10'000'000;
            }
            m.encodeMs.AddUs(frame.encodeEndUs - frame.encodeStartUs);
            if (freshImage) m.hostLatencyMs.AddUs(frame.encodeEndUs - captureUs);
            freshImage = false;
            m.encodeRate.Add();
            m.encodedBytes.Add(frame.data.size());
            ++m.framesEncoded;
            if (frame.keyframe) ++m.keyframes;
            sink(std::move(frame));
            continue;
        }

        // DesktopDiagnostic path (R1 preserved)
        if (!m.duplicator) {
            std::this_thread::sleep_for(std::chrono::milliseconds(restartBackoffMs));
            if (auto st = m.RecreateDuplicator(); !st) {
                if (st.error().code == ErrorCode::DeviceLost) return st;
                restartBackoffMs = std::min(restartBackoffMs * 2, 1000);
                ORBIT_LOG_DEBUG("pipeline", "capture restart failed: {}", st.error().Describe());
                continue;
            }
            ++m.captureRestarts;
        reportedHealth = CaptureHealth::WaitingFirstFrame;
            restartBackoffMs = 50;
            keyframeRequested_ = true;
            dirty = true;
            ORBIT_LOG_INFO("pipeline", "capture restarted");
        }

        const std::int64_t now = NowUs();
        const auto waitMs = static_cast<std::uint32_t>(std::max<std::int64_t>(0, (nextTick - now) / 1000));
        auto acquired = m.duplicator->Acquire(waitMs);
        if (!acquired) {
            const auto code = acquired.error().code;
            if (code == ErrorCode::AccessLost || code == ErrorCode::Unavailable || code == ErrorCode::NotSupported) {
                ORBIT_LOG_WARN("pipeline", "capture interrupted: {}", acquired.error().Describe());
                m.duplicator.reset();
                continue;
            }
            return std::unexpected(acquired.error());
        }
        if (acquired->sizeChanged) {
            ORBIT_TRY(m.EnsureConverter());
            keyframeRequested_ = true;
        }
        if (acquired->newImage) {
            m.captureRate.Add();
            latestImageUs = acquired->acquiredUs;
            dirty = true;
            freshImage = true;
        }
        if (acquired->pointerChanged && m.cursor) dirty = true;

        if (NowUs() < nextTick) continue;
        nextTick += intervalUs;
        if (nextTick < NowUs() - intervalUs) nextTick = NowUs() + intervalUs;

        const bool forceKey = keyframeRequested_.exchange(false);
        if (!m.duplicator->HasImage() || (!dirty && !forceKey && !m.options.repeatStaticFrames)) continue;
        dirty = false;

        if (const auto kbps = requestedBitrate_.exchange(0); kbps != 0) {
            if (auto st = m.encoder->SetBitrate(kbps); !st) ORBIT_LOG_WARN("pipeline", "bitrate change failed: {}", st.error().Describe());
            else ORBIT_LOG_INFO("pipeline", "bitrate changed to {} kbps", kbps);
        }

        StopWatch convertTimer;
        ID3D11Texture2D* source = m.duplicator->Texture();
        if (m.cursor && m.composite && m.duplicator->Pointer().visible) {
            m.d3d.context->CopyResource(m.composite.Get(), source);
            ORBIT_TRY(m.cursor->Draw(m.composite.Get(), m.duplicator->Pointer()));
            source = m.composite.Get();
        }
        const Rect srcRect{0, 0, static_cast<std::int32_t>(m.duplicator->Width()), static_cast<std::int32_t>(m.duplicator->Height())};
        const Rect dstRect = FitPreservingAspect(m.duplicator->Width(), m.duplicator->Height(), m.options.video.width,
                                                 m.options.video.height);
        ORBIT_TRY(m.converter->Blit(source, 0, srcRect, m.encoder->InputTexture(), dstRect));
        m.convertMs.AddUs(convertTimer.ElapsedUs());

        encoder::EncodedFrame frame;
        const std::int64_t captureUs = latestImageUs != 0 ? latestImageUs : NowUs();
        if (auto st = m.encoder->Encode(frameNumber++, captureUs, forceKey, frame); !st) {
            return std::unexpected(st.error());
        }
        m.encodeMs.AddUs(frame.encodeEndUs - frame.encodeStartUs);
        if (freshImage) m.hostLatencyMs.AddUs(frame.encodeEndUs - captureUs);
        freshImage = false;
        m.encodeRate.Add();
        m.encodedBytes.Add(frame.data.size());
        ++m.framesEncoded;
        if (frame.keyframe) ++m.keyframes;
        sink(std::move(frame));
    }
    return Ok();
}

PipelineStatsSnapshot CaptureEncodePipeline::Stats() {
    auto& m = *impl_;
    PipelineStatsSnapshot s;
    s.captureFps = m.captureRate.PerSecond();
    s.encodedFps = m.encodeRate.PerSecond();
    s.encodedKbps = m.encodedBytes.PerSecond() * 8.0 / 1000.0;
    s.convertMs = m.convertMs.Get();
    s.encodeMs = m.encodeMs.Get();
    s.hostLatencyMs = m.hostLatencyMs.Get();
    s.framesEncoded = m.framesEncoded;
    s.keyframes = m.keyframes;
    s.captureRestarts = m.captureRestarts;
    s.sourceWidth = m.sourceW;
    s.sourceHeight = m.sourceH;
    s.encoderName = std::string(m.encoder->Name());
    s.adapterName = m.adapterName;
    s.health = m.health.load();
    s.framesAcquired = m.framesAcquired;
    s.windowSwitches = m.windowSwitches;
    s.lastFrameAgeMs = m.lastFrameAgeUs.load() / 1000.0;
    s.lastMaxLuma = m.lastMaxLuma;
    s.lastMeanLuma = m.lastMeanLuma;
    s.targetWindow = m.targetWindowAtomic;
    return s;
}

}  // namespace orbit::host

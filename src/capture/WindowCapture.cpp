#include "capture/WindowCapture.h"

// Include COM/Win32 interop headers before C++/WinRT headers.
#include <unknwn.h>
#include <inspectable.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <atomic>
#include <format>

#include "core/Clock.h"
#include "core/Log.h"
#include "platform/Win32.h"

namespace orbit::capture {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

struct CaptureSignals {
    platform::UniqueHandle frameEvent;
    std::atomic<bool> closed{false};
    std::atomic<std::uint64_t> arrived{0};  // R5.4.3: FrameArrived events
};

struct WindowCapture::Impl {
    std::uint32_t bufferCount = 2;
    wgd3d::IDirect3DDevice rtDevice{nullptr};
    wgc::GraphicsCaptureItem item{nullptr};
    wgc::Direct3D11CaptureFramePool framePool{nullptr};
    wgc::GraphicsCaptureSession session{nullptr};
    winrt::event_token frameToken{};
    winrt::event_token closedToken{};
    std::shared_ptr<CaptureSignals> signals = std::make_shared<CaptureSignals>();
    int poolW = 0, poolH = 0;
    RECT crop{};
    LONG_PTR measuredStyle = 0;
    std::int64_t nextMeasureUs = 0;
    // R5.4.1: high-resolution timer for deadline waits (a plain WaitForSingleObject timeout is rounded up to
    // the ~15.6 ms system timer tick, which made the encode cadence miss its slot).
    platform::UniqueHandle waitTimer{::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)};

    ~Impl() {
        try {
            if (framePool && frameToken) framePool.FrameArrived(frameToken);
            if (item && closedToken) item.Closed(closedToken);
            if (session) session.Close();
            if (framePool) framePool.Close();
        } catch (...) {
        }
    }
};

WindowCapture::~WindowCapture() = default;

Status WindowCapture::EnsureTexture(std::uint32_t width, std::uint32_t height) {
    if (texture_ && width_ == width && height_ == height) return Ok();
    auto tex = platform::CreateTexture2D(device_.Get(), width, height, DXGI_FORMAT_B8G8R8A8_UNORM,
                                         D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
    if (!tex) return std::unexpected(tex.error());
    texture_ = std::move(*tex);
    width_ = width;
    height_ = height;
    hasImage_ = false;
    return Ok();
}

Result<std::unique_ptr<WindowCapture>> WindowCapture::Create(ID3D11Device* device, HWND targetWindow,
                                                              bool captureCursor, std::int64_t minUpdateIntervalUs, std::uint32_t bufferCount) {
    bufferCount = std::clamp<std::uint32_t>(bufferCount, 2, 6);
    if (!device) return MakeError(ErrorCode::InvalidArgument, "D3D11 device is null");
    if (!targetWindow || !::IsWindow(targetWindow)) {
        return MakeError(ErrorCode::Unavailable, "target game window is not valid");
    }
    if (!::IsWindowVisible(targetWindow)) {
        return MakeError(ErrorCode::Unavailable, "target game window is not visible");
    }
    if (!wgc::GraphicsCaptureSession::IsSupported()) {
        return MakeError(ErrorCode::NotSupported, "Windows.Graphics.Capture is not supported on this OS");
    }

    RECT rc{};
    if (!::GetClientRect(targetWindow, &rc) || rc.right - rc.left <= 0 || rc.bottom - rc.top <= 0) {
        ::GetWindowRect(targetWindow, &rc);
    }
    const int initW = std::max<int>(64, static_cast<int>(rc.right - rc.left));
    const int initH = std::max<int>(64, static_cast<int>(rc.bottom - rc.top));

    std::unique_ptr<WindowCapture> cap(new WindowCapture());
    cap->device_ = device;
    device->GetImmediateContext(&cap->context_);
    cap->hwnd_ = targetWindow;
    cap->impl_ = std::make_unique<Impl>();
    cap->impl_->signals->frameEvent.Reset(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!cap->impl_->signals->frameEvent) {
        return MakeError(ErrorCode::Internal, "CreateEvent failed for WindowCapture");
    }

    try {
        platform::ComPtr<IDXGIDevice> dxgiDevice;
        ORBIT_HR(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)), "QueryInterface(IDXGIDevice)");
        winrt::com_ptr<IInspectable> inspDevice;
        ORBIT_HR(::CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspDevice.put()),
                 "CreateDirect3D11DeviceFromDXGIDevice");
        cap->impl_->rtDevice = inspDevice.as<wgd3d::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        ORBIT_HR(interop->CreateForWindow(targetWindow, winrt::guid_of<wgc::GraphicsCaptureItem>(),
                                          winrt::put_abi(item)),
                 "IGraphicsCaptureItemInterop::CreateForWindow");
        if (!item) return MakeError(ErrorCode::Unavailable, "CreateForWindow returned null item");
        cap->impl_->item = item;

        const auto itemSize = item.Size();
        const int w = std::max(1, itemSize.Width > 0 ? itemSize.Width : initW);
        const int h = std::max(1, itemSize.Height > 0 ? itemSize.Height : initH);
        cap->impl_->poolW = w;
        cap->impl_->poolH = h;
        ORBIT_TRY(cap->EnsureTexture(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h)));

        cap->impl_->framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            cap->impl_->rtDevice, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, static_cast<std::int32_t>(cap->impl_->bufferCount = bufferCount),
            winrt::Windows::Graphics::SizeInt32{w, h});

        auto signals = cap->impl_->signals;
        cap->impl_->frameToken = cap->impl_->framePool.FrameArrived(
            [signals](const wgc::Direct3D11CaptureFramePool&, const winrt::Windows::Foundation::IInspectable&) {
                signals->arrived.fetch_add(1, std::memory_order_relaxed);
                if (signals->frameEvent) ::SetEvent(signals->frameEvent.Get());
            });
        cap->impl_->closedToken = cap->impl_->item.Closed(
            [signals](const wgc::GraphicsCaptureItem&, const winrt::Windows::Foundation::IInspectable&) {
                signals->closed.store(true, std::memory_order_release);
                if (signals->frameEvent) ::SetEvent(signals->frameEvent.Get());
            });

        cap->impl_->session = cap->impl_->framePool.CreateCaptureSession(cap->impl_->item);
        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
                cap->impl_->session.IsCursorCaptureEnabled(captureCursor);
            }
        } catch (...) {
        }
        // R5.4.3: lift the WGC update-rate cap (see kDefaultWgcMinUpdateIntervalUs).
        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
                if (auto s5 = cap->impl_->session.try_as<wgc::IGraphicsCaptureSession5>()) {
                    cap->defaultMinIntervalUs_ = s5.MinUpdateInterval().count() / 10;
                    if (minUpdateIntervalUs > 0) s5.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{minUpdateIntervalUs * 10});
                    cap->appliedMinIntervalUs_ = s5.MinUpdateInterval().count() / 10;
                }
            }
        } catch (const winrt::hresult_error& e) {
            ORBIT_LOG_WARN("capture", "GraphicsCaptureSession.MinUpdateInterval unavailable: 0x{:08X}", static_cast<std::uint32_t>(e.code().value));
        }
        cap->impl_->session.StartCapture();
        ORBIT_LOG_INFO("capture", "Windows.Graphics.Capture started hwnd=0x{:X} size={}x{} minUpdateInterval(default={} us, applied={} us)",
                       reinterpret_cast<std::uintptr_t>(targetWindow), w, h, cap->defaultMinIntervalUs_, cap->appliedMinIntervalUs_);
        return cap;
    } catch (const winrt::hresult_error& e) {
        return platform::HrFail(e.code(), std::format("WindowCapture::Create: {}", platform::WideToUtf8(e.message())));
    }
}

Result<WindowCaptureFrame> WindowCapture::Acquire(std::uint32_t timeoutMs) {
    return AcquireUntilUs(NowUs() + static_cast<std::int64_t>(timeoutMs) * 1000);
}

Result<WindowCaptureFrame> WindowCapture::AcquireUntilUs(std::int64_t deadlineUs) {
    WindowCaptureFrame out;
    if (impl_->signals->closed.load(std::memory_order_acquire) || !::IsWindow(hwnd_)) {
        return MakeError(ErrorCode::Closed, "target game window closed");
    }
    if (::IsIconic(hwnd_)) {
        out.paused = true;
        return out;
    }

    try {
        wgc::Direct3D11CaptureFrame latest{nullptr};
        auto drain = [&] {
            while (true) {
                auto next = impl_->framePool.TryGetNextFrame();
                if (!next) break;
                if (latest) {
                    latest.Close();
                    ++drained_;
                }
                latest = std::move(next);
            }
        };

        drain();
        const std::int64_t remainingUs = deadlineUs - NowUs();
        if (!latest && remainingUs > 0) {
            LARGE_INTEGER due{};
            due.QuadPart = -remainingUs * 10;  // relative, 100 ns units
            if (impl_->waitTimer && ::SetWaitableTimerEx(impl_->waitTimer.Get(), &due, 0, nullptr, nullptr, nullptr, 0)) {
                const HANDLE handles[2] = {impl_->signals->frameEvent.Get(), impl_->waitTimer.Get()};
                ::WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(remainingUs / 1000 + 50));
                ::CancelWaitableTimer(impl_->waitTimer.Get());
            } else {
                ::WaitForSingleObject(impl_->signals->frameEvent.Get(), static_cast<DWORD>((remainingUs + 999) / 1000));
            }
            if (impl_->signals->closed.load(std::memory_order_acquire) || !::IsWindow(hwnd_)) {
                return MakeError(ErrorCode::Closed, "target game window closed");
            }
            drain();
        }
        if (!latest) return out;

        const auto cs = latest.ContentSize();
        const int cw = cs.Width;
        const int ch = cs.Height;
        if (cw <= 0 || ch <= 0) {
            latest.Close();
            out.paused = true;
            return out;
        }
        if (cw != impl_->poolW || ch != impl_->poolH) {
            latest.Close();
            latest = nullptr;
            impl_->poolW = cw;
            impl_->poolH = ch;
            impl_->framePool.Recreate(impl_->rtDevice, wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                      static_cast<std::int32_t>(impl_->bufferCount),  // R9.0: a resize kept only 2 buffers at 90/120 fps
                                      winrt::Windows::Graphics::SizeInt32{cw, ch});
            impl_->crop = {};
            hasImage_ = false;
            return out; // the next frame owns a surface of the new size
        }

        auto access = latest.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        platform::ComPtr<ID3D11Texture2D> srcTex;
        ORBIT_HR(access->GetInterface(IID_PPV_ARGS(&srcTex)), "IDirect3DDxgiInterfaceAccess::GetInterface");

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);
        if (srcDesc.Width < static_cast<UINT>(cw) || srcDesc.Height < static_cast<UINT>(ch)) return out;
        const auto style = ::GetWindowLongPtrW(hwnd_, GWL_STYLE);
        const auto now = NowUs();
        if (!impl_->crop.right || impl_->measuredStyle != style || now >= impl_->nextMeasureUs) {
            RECT bounds{}, client{};
            POINT origin{};
            if (SUCCEEDED(::DwmGetWindowAttribute(hwnd_, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))) &&
                ::GetClientRect(hwnd_, &client) && ::ClientToScreen(hwnd_, &origin)) {
                ::OffsetRect(&client, origin.x, origin.y);
            } else {
                client = {};
            }
            impl_->nextMeasureUs = now + 1'000'000;
            impl_->crop = ClientCrop(bounds, client, cw, ch);
            impl_->measuredStyle = style;
        }
        const RECT crop = impl_->crop;
        const UINT copyW = crop.right - crop.left, copyH = crop.bottom - crop.top;
        out.sizeChanged = copyW != width_ || copyH != height_;
        ORBIT_TRY(EnsureTexture(copyW, copyH));
        if (copyW > 0 && copyH > 0) {
            const D3D11_BOX box{static_cast<UINT>(crop.left), static_cast<UINT>(crop.top), 0,
                                static_cast<UINT>(crop.right), static_cast<UINT>(crop.bottom), 1};
            context_->CopySubresourceRegion(texture_.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);
            out.newImage = true;
            out.acquiredUs = NowUs();
            out.presentedUs = out.acquiredUs;
            try {
                const std::int64_t sysUs = latest.SystemRelativeTime().count() / 10;
                if (sysUs > out.acquiredUs - 500'000 && sysUs <= out.acquiredUs + 1000) out.presentedUs = std::min(sysUs, out.acquiredUs);
            } catch (...) {
            }
            hasImage_ = true;
        }
        latest.Close();
        return out;
    } catch (const winrt::hresult_error& e) {
        return platform::HrFail(e.code(), std::format("WindowCapture::Acquire: {}", platform::WideToUtf8(e.message())));
    }
}

}  // namespace orbit::capture

namespace orbit::capture {
std::uint64_t WindowCapture::ArrivedEvents() const noexcept { return impl_ ? impl_->signals->arrived.load(std::memory_order_relaxed) : 0; }
}  // namespace orbit::capture

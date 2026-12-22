#pragma once

#include <d3d11.h>
#include <windows.h>

#include <cstdint>
#include <memory>

#include "core/Result.h"
#include "platform/D3D11.h"

namespace orbit::capture {

// WGC includes non-client chrome. Crop only if the measured screen bounds
// describe this frame exactly (during DPI transitions they can disagree).
inline RECT ClientCrop(RECT frame, RECT client, LONG width, LONG height) {
    if (frame.right - frame.left == width && frame.bottom - frame.top == height &&
        client.left >= frame.left && client.top >= frame.top && client.right <= frame.right &&
        client.bottom <= frame.bottom && client.right > client.left && client.bottom > client.top)
        return {client.left - frame.left, client.top - frame.top, client.right - frame.left, client.bottom - frame.top};
    return {0, 0, width, height};
}

struct WindowCaptureFrame {
    bool newImage = false;
    bool sizeChanged = false;
    bool paused = false;  // e.g. target window is minimized or temporarily occluded
    std::int64_t acquiredUs = 0;
    // R5.4.3: when DWM composed this frame (Direct3D11CaptureFrame::SystemRelativeTime, same QPC clock as NowUs()),
    // falling back to acquiredUs when unavailable. The consumer may only see it after an encode (~3 ms) finishes.
    std::int64_t presentedUs = 0;
};

// R5.4.3: WGC paces a capture session by GraphicsCaptureSession::MinUpdateInterval (Windows 11 24H2+). Measured on a
// 220 Hz desktop (GpuCadence tests), the Windows default delivered 55.2 frames/s (every 4th refresh, 18.18 ms) for
// windows presenting at 110-200 fps: the 55 fps ceiling. 1 ms lets every composed refresh through; the encoder
// cadence then picks one image per 1/fps slot. 0 keeps the Windows default.
inline constexpr std::int64_t kDefaultWgcMinUpdateIntervalUs = 1000;


// Captures a single authorised HWND using Windows.Graphics.Capture
// (IGraphicsCaptureItemInterop::CreateForWindow). Frames stay GPU-resident on
// the supplied ID3D11Device. Never falls back to full-desktop capture.
class WindowCapture {
public:
    static Result<std::unique_ptr<WindowCapture>> Create(ID3D11Device* device, HWND targetWindow,
                                                         bool captureCursor = true,
                                                         std::int64_t minUpdateIntervalUs = kDefaultWgcMinUpdateIntervalUs,
                                                         std::uint32_t bufferCount = 2);  // R8.1: 3 when fps > 60
    ~WindowCapture();
    WindowCapture(const WindowCapture&) = delete;
    WindowCapture& operator=(const WindowCapture&) = delete;

    // Waits up to timeoutMs for a new frame (returns Closed if window closed).
    [[nodiscard]] Result<WindowCaptureFrame> Acquire(std::uint32_t timeoutMs);
    // R5.4.1: waits until deadlineUs (high-resolution timer) or a new frame, whichever comes first.
    [[nodiscard]] Result<WindowCaptureFrame> AcquireUntilUs(std::int64_t deadlineUs);

    [[nodiscard]] ID3D11Texture2D* Texture() const noexcept { return texture_.Get(); }
    [[nodiscard]] std::uint32_t Width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t Height() const noexcept { return height_; }
    [[nodiscard]] HWND Window() const noexcept { return hwnd_; }
    [[nodiscard]] bool HasImage() const noexcept { return hasImage_; }
    // R5.4.3 cadence telemetry: WGC FrameArrived events, frames superseded while draining (never seen by the
    // encoder), and the session MinUpdateInterval Windows reported before / after OrbitStream set it (-1 = API absent).
    [[nodiscard]] std::uint64_t ArrivedEvents() const noexcept;
    [[nodiscard]] std::uint64_t DrainedFrames() const noexcept { return drained_; }
    [[nodiscard]] std::int64_t DefaultMinUpdateIntervalUs() const noexcept { return defaultMinIntervalUs_; }
    [[nodiscard]] std::int64_t AppliedMinUpdateIntervalUs() const noexcept { return appliedMinIntervalUs_; }

private:
    struct Impl;
    WindowCapture() = default;
    Status EnsureTexture(std::uint32_t width, std::uint32_t height);

    std::unique_ptr<Impl> impl_;
    platform::ComPtr<ID3D11Device> device_;
    platform::ComPtr<ID3D11DeviceContext> context_;
    platform::ComPtr<ID3D11Texture2D> texture_;
    HWND hwnd_ = nullptr;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    bool hasImage_ = false;
    std::uint64_t drained_ = 0;
    std::int64_t defaultMinIntervalUs_ = -1, appliedMinIntervalUs_ = -1;
};

}  // namespace orbit::capture

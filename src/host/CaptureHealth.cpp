#include "host/CaptureHealth.h"

#include <algorithm>

namespace orbit::host {

std::string_view ToString(CaptureHealth h) noexcept {
    switch (h) {
        case CaptureHealth::WaitingFirstFrame: return "waiting-first-frame";
        case CaptureHealth::Healthy: return "healthy";
        case CaptureHealth::Paused: return "paused";
        case CaptureHealth::Stalled: return "stalled";
        case CaptureHealth::SuspectedBlack: return "suspected-black";
    }
    return "?";
}

LumaSample ComputeLuma(std::span<const std::uint8_t> bgra) noexcept {
    LumaSample s;
    const std::size_t n = bgra.size() / 4;
    if (n == 0) return s;
    std::uint32_t maxL = 0;
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t b = bgra[i * 4 + 0], g = bgra[i * 4 + 1], r = bgra[i * 4 + 2];
        const std::uint32_t l = (r * 2126 + g * 7152 + b * 722 + 5000) / 10000;  // BT.709
        maxL = std::max(maxL, l);
        sum += l;
    }
    s.maxLuma = static_cast<std::uint8_t>(std::min<std::uint32_t>(maxL, 255));
    s.meanLuma = static_cast<std::uint8_t>(std::min<std::uint64_t>(sum / n, 255));
    return s;
}

void CaptureHealthMonitor::Start(std::int64_t nowUs) noexcept {
    startUs_ = nowUs;
    lastFrameUs_ = 0;
    blackSinceUs_ = 0;
    lastLuma_ = {};
    paused_ = false;
}

void CaptureHealthMonitor::OnNewFrame(std::int64_t nowUs) noexcept { lastFrameUs_ = nowUs; }

void CaptureHealthMonitor::OnLuma(LumaSample s, std::int64_t nowUs) noexcept {
    lastLuma_ = s;
    if (s.maxLuma <= kBlackMaxLuma) {
        if (blackSinceUs_ == 0) blackSinceUs_ = nowUs;
    } else {
        blackSinceUs_ = 0;
    }
}

CaptureHealth CaptureHealthMonitor::Evaluate(std::int64_t nowUs) const noexcept {
    if (paused_) return CaptureHealth::Paused;
    if (lastFrameUs_ == 0) {
        return nowUs - startUs_ >= kStallUs ? CaptureHealth::Stalled : CaptureHealth::WaitingFirstFrame;
    }
    if (nowUs - lastFrameUs_ >= kStallUs) return CaptureHealth::Stalled;
    if (blackSinceUs_ != 0 && nowUs - blackSinceUs_ >= kBlackUs) return CaptureHealth::SuspectedBlack;
    return CaptureHealth::Healthy;
}

}  // namespace orbit::host

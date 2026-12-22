#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace orbit::host {

enum class CaptureHealth : std::uint8_t {
    WaitingFirstFrame,  // capture started, nothing delivered yet
    Healthy,
    Paused,             // window minimized / temporarily unavailable (expected)
    Stalled,            // window visible but no new frame for kStallUs
    SuspectedBlack,     // every sampled pixel ~black for kBlackUs (diagnostic only)
};
[[nodiscard]] std::string_view ToString(CaptureHealth h) noexcept;

struct LumaSample {
    std::uint8_t maxLuma = 0;   // brightest sampled pixel (0..255, BT.709 weights)
    std::uint8_t meanLuma = 0;
};

// Computes luma statistics from BGRA8 sample pixels.
[[nodiscard]] LumaSample ComputeLuma(std::span<const std::uint8_t> bgraPixels) noexcept;

// Classifies capture health from frame arrival and sparse luma samples. Dark game
// scenes keep HUD/UI/noise pixels above the threshold; only a frame whose every
// sample is essentially pure black for a sustained period counts as suspected.
class CaptureHealthMonitor {
public:
    static constexpr std::int64_t kStallUs = 5'000'000;
    static constexpr std::int64_t kBlackUs = 10'000'000;
    static constexpr std::uint8_t kBlackMaxLuma = 6;

    void Start(std::int64_t nowUs) noexcept;
    void OnNewFrame(std::int64_t nowUs) noexcept;
    void OnLuma(LumaSample s, std::int64_t nowUs) noexcept;
    void SetPaused(bool paused) noexcept { paused_ = paused; }
    [[nodiscard]] CaptureHealth Evaluate(std::int64_t nowUs) const noexcept;
    [[nodiscard]] std::int64_t LastFrameAgeUs(std::int64_t nowUs) const noexcept {
        return lastFrameUs_ ? nowUs - lastFrameUs_ : nowUs - startUs_;
    }
    [[nodiscard]] LumaSample LastLuma() const noexcept { return lastLuma_; }

private:
    std::int64_t startUs_ = 0;
    std::int64_t lastFrameUs_ = 0;
    std::int64_t blackSinceUs_ = 0;  // 0 = last sample was not black
    LumaSample lastLuma_{};
    bool paused_ = false;
};

}  // namespace orbit::host

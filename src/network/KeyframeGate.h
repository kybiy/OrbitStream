#pragma once

#include <cstdint>

namespace orbit::net {

// H.264 P-frames reference earlier frames, so once any frame is dropped every
// following P-frame is undecodable until the next keyframe. The gate discards
// those useless frames (saving bandwidth and decoder errors) after a drop.
class KeyframeGate {
public:
    // Returns true if the frame should be forwarded.
    [[nodiscard]] bool Admit(bool keyframe) noexcept {
        if (broken_) {
            if (!keyframe) {
                ++discarded_;
                return false;
            }
            broken_ = false;
        }
        return true;
    }
    void MarkBroken() noexcept { broken_ = true; }
    [[nodiscard]] bool Broken() const noexcept { return broken_; }
    [[nodiscard]] std::uint64_t Discarded() const noexcept { return discarded_; }

private:
    bool broken_ = false;
    std::uint64_t discarded_ = 0;
};

}  // namespace orbit::net

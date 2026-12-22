#include "host/LocalInputPriority.h"

#include "input/InputInjector.h"

namespace orbit::host {

bool LocalMouseDetector::OnSample(const RawMouseSample& s, std::int64_t nowUs) noexcept {
    if (!input::IsGenuinePhysicalLocalInput(s.device, s.extraInfo)) return false;
    std::int64_t dx = s.x, dy = s.y;
    if (s.flags & MOUSE_MOVE_ABSOLUTE) {  // 0..65535 across the screen: compare with the previous position
        const bool known = absoluteDevice_ == s.device;
        dx = known ? (static_cast<std::int64_t>(s.x) - absoluteX_) * 1920 / 65536 : 0;
        dy = known ? (static_cast<std::int64_t>(s.y) - absoluteY_) * 1080 / 65536 : 0;
        // Keep the reference while the movement is too small to count, so a slow drag is not rounded away.
        if (!known || dx != 0 || dy != 0) {
            absoluteDevice_ = s.device;
            absoluteX_ = s.x;
            absoluteY_ = s.y;
        }
    }
    if (s.buttonFlags != 0) {
        sumX_ = sumY_ = 0;
        return true;
    }
    if (dx == 0 && dy == 0) return false;
    if (nowUs - windowStartUs_ > kWindowUs || nowUs < windowStartUs_) {
        windowStartUs_ = nowUs;
        sumX_ = sumY_ = 0;
    }
    // Net displacement: a vibration goes back and forth and cancels out, a hand does not.
    sumX_ += dx;
    sumY_ += dy;
    if (sumX_ * sumX_ + sumY_ * sumY_ < kDeadzone * kDeadzone) return false;
    windowStartUs_ = nowUs;
    sumX_ = sumY_ = 0;
    return true;
}

}  // namespace orbit::host

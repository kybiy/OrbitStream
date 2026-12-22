#pragma once

// R5.4.1: capture -> encode cadence for the game-window (WGC) path. Pure logic, unit-testable.
//
// R5.4 and earlier (CadenceMode::FixedTick) encoded on a fixed 1/fps clock that is independent of when the
// game's frames arrive, and skipped a tick when no new image had arrived since the previous encode. WGC
// delivers a 60 fps game on a high-refresh desktop (e.g. 220 Hz) quantised to the DWM refresh grid
// (intervals of 13.6 / 18.2 ms around 16.67 ms). Whenever the arrivals sit near the tick phase, some ticks
// find nothing new (that frame then waits a full extra tick: a 33 ms gap on the client) while another tick
// sees two arrivals (one game frame is never encoded). That aliasing is the 54-55 fps ceiling with a
// pace p95 of ~2 frame intervals.
//
// CadenceMode::PhaseLocked keeps a drift-free schedule of slots (T_k = T_0 + k * interval) and encodes at
// most one image per slot, but for sources at or below the target rate it encodes a new image as soon as it
// arrives inside the slot window [T_k - interval/2, T_k + interval/2) and slowly moves the slot phase so
// arrivals sit in the middle of their windows (far from the boundaries, so DWM quantisation jitter cannot
// push two arrivals into one slot). Sources faster than the target (arrivals < 0.75 interval apart) are
// sampled at T_k exactly, like before. The long-term encode rate can never exceed the target: one encode per
// slot, and the phase offset is bounded.

#include <algorithm>
#include <cstdint>
#include <vector>

namespace orbit::host {

enum class CadenceMode : std::uint8_t {
    FixedTick = 0,    // R5.4 behaviour (kept for comparison and as an escape hatch: capture_cadence = fixed)
    PhaseLocked = 1,  // R5.4.1 default
};

struct CadenceDecision {
    bool encode = false;
    bool repeat = false;  // encode the previous image again (static scene / repeatStaticFrames)
};

class FrameCadence {
public:
    explicit FrameCadence(std::int64_t intervalUs = 16'666, CadenceMode mode = CadenceMode::PhaseLocked)
        : intervalUs_(std::max<std::int64_t>(intervalUs, 1000)), mode_(mode), arrivalEwmaUs_(static_cast<double>(intervalUs_)) {}

    void Reset(std::int64_t nowUs) noexcept {
        nextTickUs_ = nowUs;
        baseUs_ = nowUs;
        phaseUs_ = 0;
        encodedThisSlot_ = false;
        lastArrivalUs_ = 0;
        hasArrivalEwma_ = false;
        arrivalEwmaUs_ = static_cast<double>(intervalUs_);
    }

    [[nodiscard]] CadenceMode Mode() const noexcept { return mode_; }
    [[nodiscard]] std::int64_t IntervalUs() const noexcept { return intervalUs_; }
    [[nodiscard]] std::int64_t PhaseUs() const noexcept { return phaseUs_; }
    [[nodiscard]] std::uint64_t EmptySlots() const noexcept { return emptySlots_; }
    [[nodiscard]] double ArrivalEwmaUs() const noexcept { return arrivalEwmaUs_; }
    [[nodiscard]] bool FastSource() const noexcept { return arrivalEwmaUs_ < 0.75 * static_cast<double>(intervalUs_); }

    // A new captured image became available at arrivalUs (it may or may not be encoded later).
    void OnNewImage(std::int64_t arrivalUs) noexcept {
        if (lastArrivalUs_ != 0 && arrivalUs > lastArrivalUs_) {
            const double d = static_cast<double>(arrivalUs - lastArrivalUs_);
            if (d < 4.0 * static_cast<double>(intervalUs_)) {
                if (!hasArrivalEwma_) {
                    arrivalEwmaUs_ = d;
                    hasArrivalEwma_ = true;
                } else {
                    arrivalEwmaUs_ += (d - arrivalEwmaUs_) / 8.0;
                }
            }
        }
        lastArrivalUs_ = arrivalUs;
    }

    // When the capture loop should look again if no new image arrives before then (the frame-arrival event
    // wakes it earlier). `pending` = an image newer than the last encoded one (or a forced keyframe) waits.
    [[nodiscard]] std::int64_t WakeUs(std::int64_t nowUs, bool pending, bool allowRepeat) noexcept {
        if (mode_ == CadenceMode::FixedTick) return nextTickUs_ > nowUs ? nextTickUs_ : nowUs;
        AdvanceSlots(nowUs);
        const std::int64_t t = SlotCenter();
        if (encodedThisSlot_) return t + intervalUs_ / 2;  // the next slot opens
        const std::int64_t open = Open(t);
        if (nowUs < open) return pending ? open : (allowRepeat ? t : t + intervalUs_ / 2);
        if (pending) return nowUs;
        if (allowRepeat && nowUs < t) return t;
        return t + intervalUs_ / 2;
    }

    // Whether to encode now. Call after acquiring the latest image; then OnEncoded() if it encoded.
    [[nodiscard]] CadenceDecision Decide(std::int64_t nowUs, bool pending, bool allowRepeat) noexcept {
        CadenceDecision d;
        if (mode_ == CadenceMode::FixedTick) {  // R5.4, verbatim semantics
            if (nowUs < nextTickUs_) return d;
            nextTickUs_ += intervalUs_;
            if (nextTickUs_ < nowUs - intervalUs_) nextTickUs_ = nowUs + intervalUs_;
            d.encode = pending || allowRepeat;
            d.repeat = !pending && allowRepeat;
            if (!d.encode) ++emptySlots_;
            return d;
        }
        AdvanceSlots(nowUs);
        if (encodedThisSlot_) return d;
        const std::int64_t t = SlotCenter();
        if (pending && nowUs >= Open(t)) {
            d.encode = true;
        } else if (allowRepeat && nowUs >= t) {
            d.encode = true;
            d.repeat = true;
        }
        return d;
    }

    // fresh = a newly captured image was encoded (not a repeat); arrivalUs = when that image arrived.
    void OnEncoded(std::int64_t /*nowUs*/, bool fresh, std::int64_t arrivalUs) noexcept {
        if (mode_ == CadenceMode::FixedTick) return;
        encodedThisSlot_ = true;
        if (!fresh || FastSource() || arrivalUs == 0) return;
        // Phase lock: move the slot centre a quarter of the way towards the arrival, at most interval/16 per
        // frame, and never more than half an interval away from the drift-free grid.
        const std::int64_t err = arrivalUs - SlotCenter();
        const std::int64_t step = std::clamp<std::int64_t>(err / 4, -intervalUs_ / 16, intervalUs_ / 16);
        phaseUs_ = std::clamp<std::int64_t>(phaseUs_ + step, -intervalUs_ / 2 + 1, intervalUs_ / 2 - 1);
    }

private:
    [[nodiscard]] std::int64_t SlotCenter() const noexcept { return baseUs_ + phaseUs_; }
    [[nodiscard]] std::int64_t Open(std::int64_t center) const noexcept {
        if (!FastSource()) return center - intervalUs_ / 2;
        // R5.4.2: nearest-refresh phase-accumulating window for non-multiple high refresh rates
        // (e.g. 220 Hz -> 4.545 ms ticks targeting 60 FPS naturally alternate 3/4 refreshes = 13.64/18.18 ms
        // instead of locking to ceiling 4 refreshes = 55.0 FPS).
        const auto halfStep = std::clamp<std::int64_t>(static_cast<std::int64_t>(arrivalEwmaUs_ * 0.5 + 0.5),
                                                       0, intervalUs_ / 2 - 1);
        return center - halfStep;
    }
    void AdvanceSlots(std::int64_t nowUs) noexcept {
        if (nowUs - SlotCenter() > 8 * intervalUs_) {  // long stall (paused capture, debugger): re-anchor
            baseUs_ = nowUs - phaseUs_;
            encodedThisSlot_ = false;
            return;
        }
        while (nowUs >= SlotCenter() + intervalUs_ / 2) {
            if (!encodedThisSlot_) ++emptySlots_;
            baseUs_ += intervalUs_;
            encodedThisSlot_ = false;
        }
    }

    std::int64_t intervalUs_;
    CadenceMode mode_;
    std::int64_t nextTickUs_ = 0;  // FixedTick
    std::int64_t baseUs_ = 0;      // PhaseLocked: drift-free slot grid
    std::int64_t phaseUs_ = 0;     // PhaseLocked: bounded phase offset of the grid
    bool encodedThisSlot_ = false;
    bool hasArrivalEwma_ = false;
    std::int64_t lastArrivalUs_ = 0;
    double arrivalEwmaUs_;
    std::uint64_t emptySlots_ = 0;
};

// R5.4.3: periodic Host cadence summary (host.log), so the capture -> encode rate is never a blind spot again.
// Cheap: counters plus one int per encoded frame; the summary sorts at most a few hundred values every 10 s.
class CadenceWindow {
public:
    struct Summary {
        double seconds = 0, wgcPerSec = 0, drainedPerSec = 0, imagesPerSec = 0, encodedFps = 0;
        double intervalP50Ms = 0, intervalP95Ms = 0, intervalMaxMs = 0;
        double encodeMs = 0, encodeP95Ms = 0, convertMs = 0, waitMs = 0;  // averages per encoded frame
        std::uint64_t emptySlots = 0, repeats = 0;
    };

    void Start(std::int64_t nowUs, std::uint64_t wgcArrived, std::uint64_t drained, std::uint64_t emptySlots) noexcept {
        startUs_ = nowUs;
        wgc0_ = wgcArrived;
        drained0_ = drained;
        empty0_ = emptySlots;
        images_ = encodes_ = repeats_ = 0;
        encodeUs_ = convertUs_ = waitUs_ = 0;
        intervals_.clear();
        encodeSamples_.clear();
    }
    void OnImage() noexcept { ++images_; }
    void OnWait(std::int64_t us) noexcept { waitUs_ += std::max<std::int64_t>(us, 0); }
    void OnEncoded(std::int64_t nowUs, std::int64_t encodeUs, std::int64_t convertUs, bool repeat) {
        if (lastEncodeUs_ != 0 && nowUs > lastEncodeUs_ && intervals_.size() < 4096) {
            intervals_.push_back(static_cast<std::int32_t>(std::min<std::int64_t>(nowUs - lastEncodeUs_, 10'000'000)));
        }
        lastEncodeUs_ = nowUs;
        ++encodes_;
        if (repeat) ++repeats_;
        encodeUs_ += encodeUs;
        if (encodeSamples_.size() < 4096) encodeSamples_.push_back(static_cast<std::int32_t>(std::clamp<std::int64_t>(encodeUs, 0, 10'000'000)));
        convertUs_ += convertUs;
    }
    [[nodiscard]] std::int64_t ElapsedUs(std::int64_t nowUs) const noexcept { return nowUs - startUs_; }
    [[nodiscard]] Summary Make(std::int64_t nowUs, std::uint64_t wgcArrived, std::uint64_t drained, std::uint64_t emptySlots) const {
        Summary s;
        s.seconds = std::max(1e-6, static_cast<double>(nowUs - startUs_) / 1e6);
        s.wgcPerSec = static_cast<double>(wgcArrived - std::min(wgcArrived, wgc0_)) / s.seconds;
        s.drainedPerSec = static_cast<double>(drained - std::min(drained, drained0_)) / s.seconds;
        s.imagesPerSec = static_cast<double>(images_) / s.seconds;
        s.encodedFps = static_cast<double>(encodes_) / s.seconds;
        s.emptySlots = emptySlots - std::min(emptySlots, empty0_);
        s.repeats = repeats_;
        if (encodes_) {
            s.encodeMs = static_cast<double>(encodeUs_) / static_cast<double>(encodes_) / 1000.0;
            s.convertMs = static_cast<double>(convertUs_) / static_cast<double>(encodes_) / 1000.0;
            s.waitMs = static_cast<double>(waitUs_) / static_cast<double>(encodes_) / 1000.0;
        }
        if (!encodeSamples_.empty()) {
            auto e = encodeSamples_;
            std::sort(e.begin(), e.end());
            s.encodeP95Ms = e[static_cast<std::size_t>(0.95 * static_cast<double>(e.size() - 1) + 0.5)] / 1000.0;
        }
        if (!intervals_.empty()) {
            auto v = intervals_;
            std::sort(v.begin(), v.end());
            auto at = [&](double p) { return v[std::min(v.size() - 1, static_cast<std::size_t>(p * static_cast<double>(v.size() - 1) + 0.5))] / 1000.0; };
            s.intervalP50Ms = at(0.5);
            s.intervalP95Ms = at(0.95);
            s.intervalMaxMs = v.back() / 1000.0;
        }
        return s;
    }

private:
    std::int64_t startUs_ = 0, lastEncodeUs_ = 0;
    std::uint64_t wgc0_ = 0, drained0_ = 0, empty0_ = 0;
    std::uint64_t images_ = 0, encodes_ = 0, repeats_ = 0;
    std::int64_t encodeUs_ = 0, convertUs_ = 0, waitUs_ = 0;
    std::vector<std::int32_t> intervals_, encodeSamples_;
};

}  // namespace orbit::host

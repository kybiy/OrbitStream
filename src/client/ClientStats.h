#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

#include "core/Stats.h"

namespace orbit::client {

// Client-side pipeline measurements. All latency figures are computed from
// timestamps of the *same machine clock* and are only meaningful when host and
// client run on the same computer (loopback); they exclude display scan-out.
struct ClientMeters {
    RateMeter received, decoded, rendered, receivedBytes;
    TimingMeter decodeMs, renderMs, transitMs, decodeQueueMs, captureToDecodedMs, captureToPresentMs;
    // --latency-probe only: OrbitTestPattern present -> host capture / client present.
    TimingMeter patternToCaptureMs, patternToPresentMs;
    std::atomic<std::uint64_t> probesOk{0}, probesFailed{0};
    std::atomic<std::uint64_t> droppedQueue{0}, droppedDecodeError{0}, droppedSuperseded{0}, discardedAwaitKey{0}, framesDecodedTotal{0};
    std::atomic<std::uint64_t> keyframeRequests{0}, framesRendered{0};
    std::atomic<std::int64_t> rttUs{0}, rttJitterUs{0}, transitJitterUs{0};
    std::atomic<std::size_t> queueDepth{0};

    // R5.4.2: cleanly zero all per-session counters on every new session / reconnect.
    void ResetSession() noexcept {
        probesOk = 0;
        probesFailed = 0;
        droppedQueue = 0;
        droppedDecodeError = 0;
        droppedSuperseded = 0;
        discardedAwaitKey = 0;
        framesDecodedTotal = 0;
        keyframeRequests = 0;
        framesRendered = 0;
        rttUs = 0;
        rttJitterUs = 0;
        transitJitterUs = 0;
        queueDepth = 0;
    }
};

}  // namespace orbit::client

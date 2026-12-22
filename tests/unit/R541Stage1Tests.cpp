// R5.4.1 Stage 1: 60 fps capture->encode cadence (FrameCadence), faster UDP NACK detection, and the
// reproducible synthetic before/after benchmarks (host cadence on a 220 Hz desktop; UDP presented fps).
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <queue>
#include <vector>

#include "core/Config.h"
#include "encoder/VideoEncoder.h"
#include "host/FrameCadence.h"
#include "network/UdpRecovery.h"
#include "network/UdpTransport.h"

namespace orbit {
namespace {

namespace udp = net::udp;
using host::CadenceMode;
using host::FrameCadence;

double Pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))];
}

struct Lcg {
    std::uint32_t s;
    double Uniform() {  // [0, 1)
        s = s * 1664525u + 1013904223u;
        return static_cast<double>(s >> 8) / 16777216.0;
    }
};

// ---- host cadence model ---------------------------------------------------------------------------
// The game presents every `gamePeriodUs` (+-renderJitter); the desktop compositor shows the newest present at
// the next refresh of a `refreshHz` monitor; WGC raises FrameArrived ~0.3 ms later. Two presents inside one
// refresh: only the newest reaches WGC (exactly as on the real desktop).
std::vector<std::int64_t> WgcArrivals(double gameFps, double refreshHz, double phaseUs, double renderJitterUs, std::int64_t durationUs,
                                      std::uint32_t seed) {
    Lcg rng{seed};
    const double period = 1e6 / gameFps, vblank = 1e6 / refreshHz;
    std::vector<std::int64_t> out;
    for (double t = phaseUs; t < static_cast<double>(durationUs); t += period) {
        const double present = t + (rng.Uniform() * 2.0 - 1.0) * renderJitterUs;
        const auto arrival = static_cast<std::int64_t>(std::ceil(present / vblank) * vblank + 300.0);
        if (!out.empty() && arrival <= out.back()) continue;  // same refresh: the newer present replaced it
        out.push_back(arrival);
    }
    return out;
}

struct CadenceResult {
    double fps = 0;
    double p50 = 0, p95 = 0, p99 = 0;  // encode-to-encode interval (what the client paces against), ms
    int arrived = 0, encoded = 0, neverEncoded = 0;
    double meanHoldMs = 0;  // arrival -> encode
};

// Runs the real FrameCadence the way CaptureEncodePipeline::Run drives it. coarseTimer models R5.4's
// WaitForSingleObject(ms) timeout at the default 15.625 ms Windows timer resolution.
CadenceResult RunCadence(CadenceMode mode, const std::vector<std::int64_t>& arrivals, std::int64_t durationUs, bool coarseTimer) {
    FrameCadence cad(1'000'000 / 60, mode);
    cad.Reset(0);
    CadenceResult r;
    std::vector<std::int64_t> encodes;
    std::size_t next = 0;
    bool pending = false;
    std::int64_t pendingArrival = 0, now = 0;
    double holdSum = 0;
    int pendingCount = 0;  // arrivals folded into the pending image (all but the newest are never encoded)
    while (now < durationUs) {
        // wait: frame event or wake deadline (capped at 50 ms like the loop)
        std::int64_t wake = std::min(cad.WakeUs(now, pending, false), now + 50'000);
        if (coarseTimer && wake > now) {
            const std::int64_t ms = (wake - now) / 1000;  // R5.4: truncated milliseconds
            wake = ms == 0 ? wake : static_cast<std::int64_t>(std::ceil(static_cast<double>(now + ms * 1000) / 15625.0) * 15625.0);
        }
        const std::int64_t arrival = next < arrivals.size() ? arrivals[next] : INT64_MAX;
        now = std::max(now + 20, std::min(wake, arrival));
        while (next < arrivals.size() && arrivals[next] <= now) {  // Acquire drains to the newest image
            if (pending) ++r.neverEncoded;
            pending = true;
            pendingArrival = now;  // acquiredUs = NowUs() at acquisition
            cad.OnNewImage(now);
            ++next;
            ++r.arrived;
            ++pendingCount;
        }
        const auto d = cad.Decide(now, pending, false);
        if (!d.encode) continue;
        encodes.push_back(now);
        holdSum += static_cast<double>(now - pendingArrival);
        cad.OnEncoded(now, !d.repeat, pendingArrival);
        pending = false;
        pendingCount = 0;
    }
    r.encoded = static_cast<int>(encodes.size());
    std::vector<double> iv;
    for (std::size_t i = 1; i < encodes.size(); ++i) iv.push_back(static_cast<double>(encodes[i] - encodes[i - 1]) / 1000.0);
    r.p50 = Pct(iv, 0.50);
    r.p95 = Pct(iv, 0.95);
    r.p99 = Pct(iv, 0.99);
    r.fps = static_cast<double>(r.encoded) / (static_cast<double>(durationUs) / 1e6);
    r.meanHoldMs = r.encoded ? holdSum / r.encoded / 1000.0 : 0;
    return r;
}

struct Scenario {
    const char* name;
    double gameFps, refreshHz, jitterUs;
};

TEST(R541Cadence, SyntheticHostCadenceBeforeAfter) {
    const Scenario scenarios[] = {
        {"60fps game @220Hz desktop", 60.0, 220.0, 500.0},
        {"59.94fps game @220Hz", 59.94, 220.0, 500.0},
        {"60fps game @60Hz desktop", 60.0, 60.0, 300.0},
        {"60fps game @144Hz desktop", 60.0, 144.0, 500.0},
        {"uncapped 200fps @220Hz", 200.0, 220.0, 300.0},
        {"30fps game @220Hz", 30.0, 220.0, 500.0},
    };
    constexpr std::int64_t kDur = 20'000'000;
    std::map<std::string, std::map<std::string, CadenceResult>> all;
    for (const auto& s : scenarios) {
        // 8 phases of the game clock against the host clock; results pooled (mean fps, worst p95/p99).
        struct Pool {
            double fps = 0, p50 = 0, p95 = 0, p99 = 0, hold = 0;
            int lost = 0, arrived = 0;
        };
        std::map<std::string, Pool> pools;
        double srcP95 = 0;
        for (int ph = 0; ph < 8; ++ph) {
            const auto arr = WgcArrivals(s.gameFps, s.refreshHz, ph * 16'666.0 / 8.0 + 1500.0, s.jitterUs, kDur, 1234u + ph);
            std::vector<double> srcIv;
            for (std::size_t i = 1; i < arr.size(); ++i) srcIv.push_back(static_cast<double>(arr[i] - arr[i - 1]) / 1000.0);
            srcP95 = std::max(srcP95, Pct(srcIv, 0.95));
            const std::pair<const char*, std::pair<CadenceMode, bool>> modes[] = {
                {"R5.4 fixed tick (hi-res timer)", {CadenceMode::FixedTick, false}},
                {"R5.4 fixed tick (15.6 ms timer)", {CadenceMode::FixedTick, true}},
                {"R5.4.1 phase-locked", {CadenceMode::PhaseLocked, false}},
            };
            for (const auto& [name, m] : modes) {
                const auto r = RunCadence(m.first, arr, kDur, m.second);
                auto& p = pools[name];
                p.fps += r.fps / 8.0;
                p.p50 = std::max(p.p50, r.p50);
                p.p95 = std::max(p.p95, r.p95);
                p.p99 = std::max(p.p99, r.p99);
                p.hold += r.meanHoldMs / 8.0;
                p.lost += r.neverEncoded;
                p.arrived += r.arrived;
                all[s.name][name] = r;
            }
        }
        for (const auto& [name, p] : pools) {
            std::printf("[R541-CADENCE] %-27s %-32s fps=%5.1f interval p50=%5.1f p95=%5.1f p99=%5.1f ms hold=%4.1f ms lostFrames=%d\n",
                        s.name, name.c_str(), p.fps, p.p50, p.p95, p.p99, p.hold, p.lost);
        }
        const auto& fixed = pools["R5.4 fixed tick (hi-res timer)"];
        const auto& locked = pools["R5.4.1 phase-locked"];
        std::printf("[R541-CADENCE] %-27s source (WGC arrivals) interval p95=%5.1f ms\n", s.name, srcP95);
        // The new cadence must encode (almost) every frame the source delivers when it is <= 60 fps, never
        // exceed 60 fps, never do worse than R5.4, and add no gap beyond what the source itself has.
        if (s.gameFps <= 60.5) EXPECT_LE(locked.lost, locked.arrived / 200) << s.name;  // <= 0.5 %
        EXPECT_LE(locked.fps, 60.05) << s.name;
        EXPECT_GE(locked.fps + 0.05, fixed.fps) << s.name;
        EXPECT_LE(locked.p95, std::max(srcP95, 1000.0 / 60.0) + 1.0) << s.name;
    }
}

TEST(R541Cadence, NeverExceedsTargetAndRepeatsStaticFramesOnSchedule) {
    FrameCadence cad(16'666, CadenceMode::PhaseLocked);
    cad.Reset(0);
    // A source at 1 kHz: at most one encode per slot.
    int encodes = 0;
    for (std::int64_t t = 0; t < 1'000'000; t += 1000) {
        cad.OnNewImage(t);
        if (cad.Decide(t, true, false).encode) {
            ++encodes;
            cad.OnEncoded(t, true, t);
        }
    }
    EXPECT_GE(encodes, 59);
    EXPECT_LE(encodes, 61);
    EXPECT_TRUE(cad.FastSource());
    // Static scene with repeatStaticFrames: one repeat per slot, at the slot centre.
    FrameCadence st(16'666, CadenceMode::PhaseLocked);
    st.Reset(0);
    int repeats = 0;
    for (std::int64_t t = 0; t < 1'000'000; t += 500) {
        const auto d = st.Decide(t, false, true);
        if (d.encode) {
            EXPECT_TRUE(d.repeat);
            ++repeats;
            st.OnEncoded(t, false, 0);
        }
    }
    EXPECT_GE(repeats, 59);
    EXPECT_LE(repeats, 61);
    // Without repeats and without new images nothing is encoded, and a long stall re-anchors the grid
    // instead of bursting through missed slots.
    FrameCadence idle(16'666, CadenceMode::PhaseLocked);
    idle.Reset(0);
    EXPECT_FALSE(idle.Decide(5'000'000, false, false).encode);
    idle.OnNewImage(5'000'000);
    EXPECT_TRUE(idle.Decide(5'000'000, true, false).encode);
    idle.OnEncoded(5'000'000, true, 5'000'000);
    EXPECT_FALSE(idle.Decide(5'000'100, true, false).encode);  // one per slot
    EXPECT_GE(idle.WakeUs(5'000'100, true, false), 5'000'100);
}

TEST(R541Cadence, FixedTickModeKeepsR54Semantics) {
    FrameCadence cad(16'666, CadenceMode::FixedTick);
    cad.Reset(0);
    EXPECT_TRUE(cad.Decide(0, true, false).encode);
    EXPECT_FALSE(cad.Decide(10'000, true, false).encode);   // before the next tick
    EXPECT_EQ(cad.WakeUs(10'000, true, false), 16'666);
    EXPECT_FALSE(cad.Decide(16'666, false, false).encode);  // tick without a new image: skipped (the R5.4 gap)
    EXPECT_EQ(cad.EmptySlots(), 1u);
    EXPECT_TRUE(cad.Decide(33'332, true, false).encode);
}


// ---- UDP: displayed frames under loss, R5.4 NACK timing vs R5.4.1 --------------------------------------
// Link 50 Mbit/s FIFO, 6 ms one-way (RTT 12 ms, the measured Tailscale path), 60 fps, P-frames 30 KB, IDR
// 120 KB on request (infinite GOP), 20 s. Real FragmentVideo / BuildParity / FrameReassembler / KeyframeRequest-
// Policy / RetransmitBuffer / TokenBucket; host FEC driven by the same loss EWMA as UdpMediaServer. The client
// shows, at every refresh of a 60 Hz display, the newest frame the reassembler released at least 0.5 ms before
// it: frames released together behind a NACK-held head frame are never all shown (the "48 fps" symptom).
struct UdpDisplayResult {
    int released = 0, shown = 0;
    double gapP95 = 0, gapP99 = 0;      // ms between consecutive shown-frame changes
    double latP50 = 0, latP95 = 0;      // encode -> release, ms
    std::uint64_t fec = 0, nackReq = 0, nackRec = 0, idr = 0, incomplete = 0;
};

UdpDisplayResult RunUdpDisplay(bool fastNack, std::uint32_t lossPer10k, std::uint32_t burstPer10k, std::uint32_t seed) {
    constexpr double kBytesPerUs = 50e6 / 8 / 1e6;
    constexpr std::int64_t kProp = 6'000, kRtt = 12'000, kFrameUs = 16'667, kEnd = 20'000'000;
    constexpr std::size_t kP = 30'000, kIdr = 120'000;
    Lcg rng{seed};
    std::uint32_t burstLeft = 0;
    auto drop = [&]() {
        if (burstLeft > 0) {
            --burstLeft;
            return true;
        }
        const double u = rng.Uniform() * 10000.0;
        if (u < lossPer10k) return true;
        if (burstPer10k && rng.Uniform() * 10000.0 < burstPer10k) {
            burstLeft = 1 + (rng.Uniform() < 0.5 ? 1 : 0);
            return true;
        }
        return false;
    };
    udp::ReassemblyLimits lim;
    lim.nackEnabled = true;
    lim.startAwaitingKeyframe = true;
    lim.fastNackDetect = fastNack;
    udp::FrameReassembler reasm(lim);
    reasm.SetRttUs(kRtt);
    udp::KeyframeRequestPolicy policy;
    policy.SetRttUs(kRtt);
    policy.Arm(0);
    udp::RetransmitBuffer rtx;
    udp::TokenBucket budget(1500.0, 200.0);
    udp::PaceConfig pace;
    pace.bitrateKbps = 15'000;
    double lossEwma = 0;
    std::uint64_t rxDg = 0, lostDg = 0, rxMark = 0, lostMark = 0;
    std::int64_t linkFree = 0;
    struct Ev {
        std::int64_t t;
        std::uint64_t seq;
        int kind;  // 0 data, 1 parity, 2 nack@host, 3 key@host
        std::size_t slot;
        bool operator>(const Ev& o) const { return t != o.t ? t > o.t : seq > o.seq; }
    };
    std::priority_queue<Ev, std::vector<Ev>, std::greater<>> q;
    std::vector<std::vector<std::uint8_t>> store;
    std::vector<std::vector<udp::NackEntry>> nackStore;
    std::uint64_t seq = 0;
    auto sendDg = [&](std::vector<std::uint8_t> dg, int kind, std::int64_t readyUs) {
        const std::int64_t start = std::max(linkFree, readyUs);
        linkFree = start + static_cast<std::int64_t>(static_cast<double>(dg.size() + 48) / kBytesPerUs);
        if (drop()) {
            ++lostDg;
            return;
        }
        ++rxDg;
        store.push_back(std::move(dg));
        q.push(Ev{linkFree + kProp, seq++, kind, store.size() - 1});
    };
    std::map<std::uint32_t, std::int64_t> genTime;
    std::vector<std::pair<std::int64_t, std::uint32_t>> releases;  // (time, frameId)
    UdpDisplayResult r;
    std::vector<double> lat;
    bool keyPending = true;
    std::uint32_t frameId = 1;
    int generated = 0;
    std::int64_t nextTick = 0, nextFeedback = 500'000;
    auto handleOut = [&](udp::ReassemblyOutput& out, std::int64_t t) {
        if (out.needKeyframe) policy.OnLoss();
        if (out.keyframeDelivered) policy.OnKeyframeDelivered();
        if (policy.Poll(t)) {
            ++r.idr;
            q.push(Ev{t + kProp, seq++, 3, 0});
        }
        for (const auto& f : out.frames) {
            releases.emplace_back(t, f.frameId);
            lat.push_back(static_cast<double>(t - genTime[f.frameId]) / 1000.0);
        }
        out = {};
    };
    udp::ReassemblyOutput out;
    for (std::int64_t t = 0; t < kEnd;) {
        const std::int64_t nextGen = generated * kFrameUs;
        t = std::min({nextGen, nextTick, q.empty() ? INT64_MAX : q.top().t});
        if (t >= kEnd) break;
        if (t == nextGen) {
            const bool key = keyPending;
            keyPending = false;
            genTime[frameId] = t;
            auto frags = *udp::FragmentVideo(frameId, key, std::vector<std::uint8_t>(25, 0),
                                             std::vector<std::uint8_t>(key ? kIdr : kP, static_cast<std::uint8_t>(frameId)),
                                             udp::kMaxFecFragData);
            rtx.Store(frameId, frags, t);
            auto parity = udp::BuildParity(frags, udp::ChooseParityCount(frags.size(), lossEwma, key));
            const std::size_t total = frags.size() + parity.size();
            const auto sched = udp::ComputePaceSchedule(total, 1100, key, pace);
            for (std::size_t i = 0; i < frags.size(); ++i) sendDg(std::move(frags[i]), 0, t + sched[i]);
            for (std::size_t i = 0; i < parity.size(); ++i) sendDg(std::move(parity[i]), 1, t + sched[frags.size() + i]);
            ++frameId;
            ++generated;
            continue;
        }
        if (t == nextTick) {  // client receive loop: Poll + NACK every 2 ms, feedback every 500 ms
            reasm.Poll(t, out);
            handleOut(out, t);
            auto nacks = reasm.CollectNacks(t);
            if (!nacks.empty() && !drop()) {
                nackStore.push_back(std::move(nacks));
                q.push(Ev{t + kProp, seq++, 2, nackStore.size() - 1});
            }
            if (t >= nextFeedback) {
                const double rx = static_cast<double>(rxDg - rxMark), lo = static_cast<double>(lostDg - lostMark);
                if (rx + lo >= 20) {
                    const double pct = 100.0 * lo / (rx + lo);
                    lossEwma = pct > lossEwma ? 0.6 * pct + 0.4 * lossEwma : 0.85 * lossEwma + 0.15 * pct;
                }
                rxMark = rxDg;
                lostMark = lostDg;
                nextFeedback += 500'000;
            }
            nextTick += 2'000;
            continue;
        }
        const Ev ev = q.top();
        q.pop();
        if (ev.kind == 0 || ev.kind == 1) {
            if (ev.kind == 0) reasm.Add(store[ev.slot], t, out);
            else reasm.AddParity(store[ev.slot], t, out);
            std::vector<std::uint8_t>().swap(store[ev.slot]);
            handleOut(out, t);
        } else if (ev.kind == 2) {
            std::uint64_t missing = 0;
            for (const auto& e : nackStore[ev.slot]) {
                for (auto& f : rtx.Lookup(e, t, 15'000, missing)) {
                    if (!budget.Take(t)) break;
                    sendDg(std::move(f), 0, t);
                }
            }
        } else {
            keyPending = true;
        }
    }
    // 60 Hz client display, phase 5 ms: what is on screen at each refresh.
    std::size_t ri = 0;
    std::uint32_t onScreen = 0;
    std::int64_t lastChange = -1;
    std::vector<double> gaps;
    for (std::int64_t v = 5'000; v < kEnd; v += kFrameUs) {
        std::uint32_t newest = onScreen;
        while (ri < releases.size() && releases[ri].first <= v - 500) newest = releases[ri++].second;
        if (newest != onScreen) {
            onScreen = newest;
            ++r.shown;
            if (lastChange >= 0) gaps.push_back(static_cast<double>(v - lastChange) / 1000.0);
            lastChange = v;
        }
    }
    r.released = static_cast<int>(releases.size());
    r.gapP95 = Pct(gaps, 0.95);
    r.gapP99 = Pct(gaps, 0.99);
    r.latP50 = Pct(lat, 0.50);
    r.latP95 = Pct(lat, 0.95);
    r.fec = reasm.Stats().fecRecovered;
    r.nackReq = reasm.Stats().nackRequestedFragments;
    r.nackRec = reasm.Stats().nackRecoveredFragments;
    r.incomplete = reasm.Stats().incomplete;
    return r;
}

TEST(R541Udp, SyntheticDisplayedFramesUnderLossBeforeAfter) {
    struct Case {
        const char* name;
        std::uint32_t random, burst;
    };
    const Case cases[] = {{"0%", 0, 0}, {"0.5%", 50, 0}, {"1%", 100, 0}, {"2%", 200, 0}, {"1% burst", 0, 40}, {"2% burst", 0, 80}};
    for (const auto& c : cases) {
        UdpDisplayResult res[2];
        for (int fast = 0; fast < 2; ++fast) {
            // 3 seeds pooled
            UdpDisplayResult acc;
            for (std::uint32_t s = 0; s < 3; ++s) {
                const auto r = RunUdpDisplay(fast == 1, c.random, c.burst, 77u + s * 1000u);
                acc.released += r.released;
                acc.shown += r.shown;
                acc.gapP95 = std::max(acc.gapP95, r.gapP95);
                acc.gapP99 = std::max(acc.gapP99, r.gapP99);
                acc.latP50 += r.latP50 / 3.0;
                acc.latP95 += r.latP95 / 3.0;
                acc.fec += r.fec;
                acc.nackReq += r.nackReq;
                acc.nackRec += r.nackRec;
                acc.idr += r.idr;
                acc.incomplete += r.incomplete;
            }
            res[fast] = acc;
            std::printf("[R541-UDP] loss=%-9s %-14s shownFps=%5.2f released=%5.1f/s shown-gap p95=%5.1f p99=%5.1f ms "
                        "release latency p50=%5.1f p95=%5.1f ms fec=%llu nack=%llu/%llu idr=%llu incomplete=%llu\n",
                        c.name, fast ? "R5.4.1 NACK" : "R5.4 NACK", acc.shown / 60.0, acc.released / 60.0, acc.gapP95, acc.gapP99,
                        acc.latP50, acc.latP95, static_cast<unsigned long long>(acc.fec), static_cast<unsigned long long>(acc.nackRec),
                        static_cast<unsigned long long>(acc.nackReq), static_cast<unsigned long long>(acc.idr),
                        static_cast<unsigned long long>(acc.incomplete));
        }
        EXPECT_GE(res[1].shown + 30, res[0].shown) << c.name;     // never meaningfully worse
        EXPECT_LE(res[1].latP95, res[0].latP95 + 0.5) << c.name;  // recovery is not slower
    }
}


TEST(R541Config, CadenceAndIntraRefreshKeysDefaultSafely) {
    HostConfig c;
    EXPECT_TRUE(c.video.phaseLockedCadence);   // R5.4.1 default
    EXPECT_FALSE(c.video.nvencIntraRefresh);   // experimental: off unless asked
    ASSERT_TRUE(ApplyHostSetting(c, "capture_cadence", "fixed").has_value());
    EXPECT_FALSE(c.video.phaseLockedCadence);
    ASSERT_TRUE(ApplyHostSetting(c, "capture_cadence", "adaptive").has_value());
    EXPECT_TRUE(c.video.phaseLockedCadence);
    EXPECT_FALSE(ApplyHostSetting(c, "capture_cadence", "fast").has_value());
    ASSERT_TRUE(ApplyHostSetting(c, "nvenc_intra_refresh", "true").has_value());
    EXPECT_TRUE(encoder::EncoderSettings::FromVideoConfig(c.video).intraRefresh);
    EXPECT_FALSE(encoder::EncoderSettings::FromVideoConfig(VideoConfig{}).intraRefresh);
    // The R5.4 UDP NACK timing stays selectable for comparison; the new one is the default.
    EXPECT_TRUE(udp::ReassemblyLimits{}.fastNackDetect);
}

}  // namespace
}  // namespace orbit

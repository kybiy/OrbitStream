#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "client/ClientSettings.h"
#include "core/Config.h"
#include "core/FramePacer.h"
#include "core/Geometry.h"
#include "host/DisplayManager.h"
#include "host/GameProcessModel.h"
#include "network/AdaptiveBitrate.h"
#include "network/Protocol.h"
#include "platform/HardwareInfo.h"

using namespace orbit;

namespace {

class MockDisplayBackend final : public host::IDisplayBackend {
public:
    std::vector<host::MonitorDescriptor> monitors;
    bool failNextApply = false;
    bool removeTargetOnQuery = false;
    std::vector<std::pair<std::wstring, host::DisplayMode>> appliedHistory;

    std::vector<host::MonitorDescriptor> EnumerateMonitors() override { return monitors; }

    std::optional<host::DisplayMode> GetCurrentMode(const std::wstring& deviceName) override {
        if (removeTargetOnQuery) return std::nullopt;
        for (const auto& m : monitors) {
            if (m.deviceName == deviceName) return m.current;
        }
        return std::nullopt;
    }

    Status ApplyTemporaryMode(const std::wstring& deviceName, const host::DisplayMode& mode) override {
        if (failNextApply) {
            failNextApply = false;
            return MakeError(ErrorCode::IoError, "simulated Windows display API failure");
        }
        for (auto& m : monitors) {
            if (m.deviceName == deviceName) {
                m.current = mode;
                appliedHistory.emplace_back(deviceName, mode);
                return Ok();
            }
        }
        return MakeError(ErrorCode::Unavailable, "monitor not found");
    }
};

std::shared_ptr<MockDisplayBackend> MakeDualMonitorBackend() {
    auto b = std::make_shared<MockDisplayBackend>();
    host::MonitorDescriptor m1;
    m1.deviceName = L"\\\\.\\DISPLAY1";
    m1.friendlyName = L"Primary 1440p";
    m1.primary = true;
    m1.current = {2560, 1440, 144, 32};
    m1.supportedModes = {
        {2560, 1440, 144, 32},
        {2560, 1440, 60, 32},
        {1920, 1080, 144, 32},
        {1920, 1080, 120, 32},
        {1920, 1080, 60, 32},
        {1600, 900, 60, 32},
        {1366, 768, 60, 32},
        {1280, 720, 60, 32},
    };
    host::MonitorDescriptor m2;
    m2.deviceName = L"\\\\.\\DISPLAY2";
    m2.friendlyName = L"Secondary 1080p";
    m2.primary = false;
    m2.current = {1920, 1080, 60, 32};
    m2.supportedModes = {{1920, 1080, 60, 32}, {1280, 720, 60, 32}};
    b->monitors = {m1, m2};
    return b;
}

}  // namespace

// ---- Viewport, Presentation Modes, Aspect Ratio, Fullscreen Bounds & DPI -------------------

TEST(R43Viewport, NativeFitExactMatchHasNoBlackBars) {
    const auto r = ComputePresentationRects(1920, 1080, 1920, 1080, PresentationMode::NativeFit);
    EXPECT_FALSE(r.hasLetterbox);
    EXPECT_FALSE(r.hasCrop);
    EXPECT_FALSE(r.isStretched);
    EXPECT_EQ(r.src, (Rect{0, 0, 1920, 1080}));
    EXPECT_EQ(r.dst, (Rect{0, 0, 1920, 1080}));
}

TEST(R43Viewport, NativeFit16x9On16x10ProducesSymmetricLetterbox) {
    const auto r = ComputePresentationRects(1920, 1080, 1920, 1200, PresentationMode::NativeFit);
    EXPECT_TRUE(r.hasLetterbox);
    EXPECT_FALSE(r.hasCrop);
    EXPECT_EQ(r.dst.left, 0);
    EXPECT_EQ(r.dst.right, 1920);
    EXPECT_EQ(r.dst.top, 60);
    EXPECT_EQ(r.dst.bottom, 1140);
}

TEST(R43Viewport, FillScreen16x9On4x3CropsProportionallyWithoutDistortion) {
    const auto r = ComputePresentationRects(1920, 1080, 1024, 768, PresentationMode::FillScreen);
    EXPECT_FALSE(r.hasLetterbox);
    EXPECT_TRUE(r.hasCrop);
    EXPECT_FALSE(r.isStretched);
    EXPECT_EQ(r.dst, (Rect{0, 0, 1024, 768}));
    // 1080 * (4/3) = 1440 wide cropped symmetrically out of 1920 -> left=240, right=1680.
    EXPECT_EQ(r.src.Width(), 1440);
    EXPECT_EQ(r.src.Height(), 1080);
    EXPECT_EQ(r.src.left, 240);
}

TEST(R43Viewport, StretchFillsFullDisplayAndFlagsDistortion) {
    const auto r = ComputePresentationRects(2560, 1080, 1920, 1080, PresentationMode::Stretch);
    EXPECT_FALSE(r.hasLetterbox);
    EXPECT_FALSE(r.hasCrop);
    EXPECT_TRUE(r.isStretched);
    EXPECT_EQ(r.src, (Rect{0, 0, 2560, 1080}));
    EXPECT_EQ(r.dst, (Rect{0, 0, 1920, 1080}));
}

TEST(R43Viewport, AspectLabelsAndCompatibilityHandleCommonAndUltrawide) {
    EXPECT_EQ(AspectRatioLabel(1920, 1080), "16:9");
    EXPECT_EQ(AspectRatioLabel(1366, 768), "16:9");
    EXPECT_EQ(AspectRatioLabel(1920, 1200), "16:10");
    EXPECT_EQ(AspectRatioLabel(1024, 768), "4:3");
    EXPECT_EQ(AspectRatioLabel(2560, 1080), "21:9");
    EXPECT_TRUE(AreAspectsCompatible(1366, 768, 1920, 1080));
    EXPECT_FALSE(AreAspectsCompatible(2560, 1080, 1920, 1080));
}

TEST(R43Viewport, FullscreenBoundsAndDpiConversion) {
    const MonitorBounds mon{1920, 0, 3840, 1080, 144};
    const auto fs = ComputeBorderlessFullscreenBounds(mon);
    EXPECT_EQ(fs, (Rect{1920, 0, 3840, 1080}));
    EXPECT_EQ(PhysicalPixelsFromDip(100.0f, 144), 150u);
    EXPECT_NEAR(DipFromPhysicalPixels(150u, 144), 100.0f, 0.01f);
}

// ---- Client Hardware Capability Detection (Legacy Intel i5-3570) ---------------------------

TEST(R43Hardware, LegacyIntelIntegratedGetsCappedSmoothRecommendation) {
    platform::GpuCapabilities intel{};
    intel.vendorId = 0x8086;
    intel.adapterName = "Intel(R) HD Graphics 2500";
    intel.featureLevel = D3D_FEATURE_LEVEL_11_0;
    intel.videoDevice = true;
    intel.h264DecodeProfile = true;
    intel.h264Decode1080p = true;
    intel.h264Decode2160p = false;
    intel.dedicatedVideoMemory = 64ull * 1024 * 1024;

    const auto rec = platform::RecommendProfile(intel, 1920, 1080, 4, 60);
    EXPECT_TRUE(rec.legacyIntelIntegrated);
    EXPECT_FALSE(rec.softwareDecode);
    EXPECT_EQ(rec.width, 1920u);
    EXPECT_EQ(rec.height, 1080u);
    EXPECT_EQ(rec.fps, 60u);
    EXPECT_LE(rec.bitrateKbps, 12000u);

    const auto recSmall = platform::RecommendProfile(intel, 1366, 768, 4, 60);
    EXPECT_EQ(recSmall.width, 1280u);
    EXPECT_EQ(recSmall.height, 720u);
}

// ---- Host Display Negotiation, Mocked Switching, Isolation & Restoration -------------------

TEST(R43DisplayManager, RemoteSwitchBlockedByDefaultHostPolicy) {
    auto backend = MakeDualMonitorBackend();
    host::DisplayManager mgr(backend);
    VideoConfig hostDef;
    host::DisplayPolicy pol;  // allowRemoteDisplaySwitch == false by default
    host::ClientStreamRequest req{1920, 1080, 60, 15000, VideoCodec::H264, true, false};

    const auto plan = mgr.Negotiate(hostDef, pol, req);
    EXPECT_FALSE(plan.willSwitchHostDisplay);
    EXPECT_EQ(plan.encodeWidth, 1920u);
    EXPECT_EQ(plan.encodeHeight, 1080u);
    EXPECT_TRUE(backend->appliedHistory.empty());
}

TEST(R43DisplayManager, AuthorizedMatchSwitchesOnlyTargetMonitorAndRestores) {
    auto backend = MakeDualMonitorBackend();
    const auto recPath = std::filesystem::temp_directory_path() / "orbit_r43_display_rec_test.conf";
    std::error_code ec;
    std::filesystem::remove(recPath, ec);

    host::DisplayManager mgr(backend, recPath);
    VideoConfig hostDef;
    host::DisplayPolicy pol;
    pol.allowRemoteDisplaySwitch = true;
    pol.mode = host::DisplayMatchMode::MatchClient;
    pol.targetDisplayIndex = 0;

    host::ClientStreamRequest req{1920, 1080, 60, 15000, VideoCodec::H264, true, false};
    const auto plan = mgr.Negotiate(hostDef, pol, req);
    ASSERT_TRUE(plan.willSwitchHostDisplay);
    EXPECT_EQ(plan.targetDisplayMode.width, 1920u);
    EXPECT_EQ(plan.targetDisplayMode.height, 1080u);
    EXPECT_EQ(plan.targetDisplayMode.refreshHz, 60u);

    ASSERT_TRUE(mgr.ApplySessionPlan(plan, pol).has_value());
    EXPECT_TRUE(std::filesystem::exists(recPath));
    // Target monitor switched, secondary monitor completely untouched.
    EXPECT_EQ(backend->monitors[0].current.width, 1920u);
    EXPECT_EQ(backend->monitors[0].current.height, 1080u);
    EXPECT_EQ(backend->monitors[1].current.width, 1920u);
    EXPECT_EQ(backend->monitors[1].current.refreshHz, 60u);
    ASSERT_EQ(backend->appliedHistory.size(), 1u);
    EXPECT_EQ(backend->appliedHistory[0].first, L"\\\\.\\DISPLAY1");

    // Restore brings DISPLAY1 back to 2560x1440@144Hz and deletes recovery record.
    EXPECT_EQ(mgr.Restore(false), host::RestoreOutcome::Restored);
    EXPECT_EQ(backend->monitors[0].current.width, 2560u);
    EXPECT_EQ(backend->monitors[0].current.height, 1440u);
    EXPECT_EQ(backend->monitors[0].current.refreshHz, 144u);
    EXPECT_FALSE(std::filesystem::exists(recPath));
}

TEST(R43DisplayManager, UnsupportedResolutionIsRejectedSafelyWithoutSwitching) {
    auto backend = MakeDualMonitorBackend();
    host::DisplayManager mgr(backend);
    VideoConfig hostDef;
    host::DisplayPolicy pol;
    pol.allowRemoteDisplaySwitch = true;
    pol.mode = host::DisplayMatchMode::MatchClient;

    host::ClientStreamRequest req{2560, 1080, 60, 20000, VideoCodec::HEVC, true, false};
    const auto plan = mgr.Negotiate(hostDef, pol, req, /*hevc=*/false, /*av1=*/false);
    EXPECT_FALSE(plan.willSwitchHostDisplay);
    EXPECT_EQ(plan.codec, VideoCodec::H264);  // fell back cleanly when encoder lacks HEVC
    EXPECT_EQ(plan.hostDisplayWidth, 2560u);
    EXPECT_EQ(plan.hostDisplayHeight, 1440u);
}

TEST(R43DisplayManager, ManualUserChangeNotOverwrittenUnlessForced) {
    auto backend = MakeDualMonitorBackend();
    host::DisplayManager mgr(backend);
    VideoConfig hostDef;
    host::DisplayPolicy pol;
    pol.allowRemoteDisplaySwitch = true;
    pol.mode = host::DisplayMatchMode::MatchClient;
    host::ClientStreamRequest req{1920, 1080, 60, 15000, VideoCodec::H264, true, false};

    const auto plan = mgr.Negotiate(hostDef, pol, req);
    ASSERT_TRUE(mgr.ApplySessionPlan(plan, pol).has_value());

    // Simulate user manually switching monitor to 1600x900 during streaming.
    backend->monitors[0].current = {1600, 900, 60, 32};
    EXPECT_EQ(mgr.Restore(false), host::RestoreOutcome::SkippedManualChange);
    EXPECT_EQ(backend->monitors[0].current.width, 1600u);
}

TEST(R43DisplayManager, ReconnectGracePeriodAvoidsThrashingAndRestoresOnExpiry) {
    auto backend = MakeDualMonitorBackend();
    host::DisplayManager mgr(backend);
    VideoConfig hostDef;
    host::DisplayPolicy pol;
    pol.allowRemoteDisplaySwitch = true;
    pol.mode = host::DisplayMatchMode::MatchClient;
    host::ClientStreamRequest req{1920, 1080, 60, 15000, VideoCodec::H264, true, false};

    const auto plan = mgr.Negotiate(hostDef, pol, req);
    ASSERT_TRUE(mgr.ApplySessionPlan(plan, pol).has_value());

    mgr.BeginReconnectGrace(1'000'000, 20);
    EXPECT_EQ(mgr.Tick(10'000'000), host::RestoreOutcome::NotNeeded);
    EXPECT_EQ(backend->monitors[0].current.width, 1920u);

    // Grace expires at 21s -> auto-restores.
    EXPECT_EQ(mgr.Tick(22'000'000), host::RestoreOutcome::Restored);
    EXPECT_EQ(backend->monitors[0].current.width, 2560u);
}

TEST(R43DisplayManager, SimulatedApiFailureAndCrashRecoveryRecord) {
    auto backend = MakeDualMonitorBackend();
    const auto recPath = std::filesystem::temp_directory_path() / "orbit_r43_crash_rec_test.conf";
    std::error_code ec;
    std::filesystem::remove(recPath, ec);

    // 1. Simulated failure cleans up recovery file and does not mark switched.
    {
        host::DisplayManager mgr(backend, recPath);
        VideoConfig hostDef;
        host::DisplayPolicy pol;
        pol.allowRemoteDisplaySwitch = true;
        pol.mode = host::DisplayMatchMode::MatchClient;
        const auto plan = mgr.Negotiate(hostDef, pol, {1920, 1080, 60, 15000, VideoCodec::H264, true, false});
        backend->failNextApply = true;
        EXPECT_FALSE(mgr.ApplySessionPlan(plan, pol).has_value());
        EXPECT_FALSE(std::filesystem::exists(recPath));
        EXPECT_FALSE(mgr.StatusSnapshot().switched);
    }

    // 2. Crash recovery record written on disk is detected and restored by a fresh DisplayManager.
    host::DisplayRecoveryRecord rec;
    rec.deviceName = L"\\\\.\\DISPLAY1";
    rec.originalMode = {2560, 1440, 144, 32};
    rec.appliedMode = {1920, 1080, 60, 32};
    rec.switchedAtUnix = 1700000000;
    rec.hostPid = 4242;
    const auto parsed = host::ParseRecoveryRecord(host::SerializeRecoveryRecord(rec));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->originalMode, rec.originalMode);
    EXPECT_EQ(parsed->appliedMode, rec.appliedMode);

    // Simulate Host crashed while DISPLAY1 was still at 1920x1080@60.
    backend->monitors[0].current = {1920, 1080, 60, 32};
    {
        std::ofstream out(recPath, std::ios::binary | std::ios::trunc);
        out << host::SerializeRecoveryRecord(rec);
    }
    host::DisplayManager fresh(backend, recPath);
    ASSERT_TRUE(fresh.LoadUnresolvedRecovery().has_value());
    EXPECT_EQ(fresh.RecoverFromCrashRecord(false), host::RestoreOutcome::Restored);
    EXPECT_EQ(backend->monitors[0].current.width, 2560u);
    EXPECT_FALSE(std::filesystem::exists(recPath));
}

// ---- Adaptive Bitrate Hysteresis, Recovery & Contention Diagnostics ------------------------

TEST(R43AdaptiveBitrate, ConservativeStartupCongestionStepDownAndGradualRecovery) {
    net::AbrConfig cfg;
    cfg.enabled = true;
    cfg.minBitrateKbps = 3000;
    cfg.maxBitrateKbps = 15000;
    cfg.startupFraction = 0.80;
    cfg.downgradeConfirmTicks = 2;
    cfg.recoveryHoldTicks = 4;

    net::AdaptiveBitrateController abr(cfg);
    EXPECT_EQ(abr.CurrentBitrateKbps(), 12000u);
    EXPECT_EQ(abr.LastReason(), net::AbrReason::ConservativeStartup);

    // One congested tick does not oscillate immediately when there are no drops.
    net::AbrSample congested{};
    congested.rttMs = 80.0;
    congested.jitterMs = 30.0;
    auto d1 = abr.Tick(congested);
    EXPECT_FALSE(d1.changed);

    // Second consecutive congested tick steps down by ~20%.
    auto d2 = abr.Tick(congested);
    EXPECT_TRUE(d2.changed);
    EXPECT_LT(d2.currentBitrateKbps, 12000u);
    EXPECT_GE(d2.currentBitrateKbps, 3000u);

    // Gradual recovery after 4 clean ticks.
    net::AbrSample clean{};
    clean.rttMs = 14.0;
    clean.jitterMs = 1.5;
    const auto lowered = d2.currentBitrateKbps;
    for (int i = 0; i < 3; ++i) EXPECT_FALSE(abr.Tick(clean).changed);
    auto rec = abr.Tick(clean);
    EXPECT_TRUE(rec.changed);
    EXPECT_GT(rec.currentBitrateKbps, lowered);
    EXPECT_LE(rec.currentBitrateKbps, 15000u);
}

TEST(R43AdaptiveBitrate, ManualLockAndContentionHypothesis) {
    net::AbrConfig cfg;
    cfg.enabled = true;
    cfg.manualLock = true;
    cfg.maxBitrateKbps = 20000;
    net::AdaptiveBitrateController abr(cfg);
    net::AbrSample bad{};
    bad.droppedQueueFullDelta = 5;
    bad.encodeLatencyMs = 15.0;
    bad.gpuUtilPercent = 95.0;
    bad.sendLatencyMs = 28.0;

    const auto d = abr.Tick(bad);
    EXPECT_EQ(d.currentBitrateKbps, 20000u);
    EXPECT_EQ(d.reason, net::AbrReason::ManualLock);
    EXPECT_EQ(net::AnalyzeContention(bad, 60), net::ContentionHypothesis::PossibleExternalStreamingContention);
}

// ---- Frame Pacer & Percentiles -------------------------------------------------------------

TEST(R43FramePacer, PercentilesAndStaleDecodedSkip) {
    LatencyWindow w(32);
    for (int i = 1; i <= 100; ++i) w.Add(static_cast<double>(i));
    const auto p = w.Compute();
    EXPECT_EQ(p.samples, 32u);
    EXPECT_GE(p.p95Ms, p.p50Ms);
    EXPECT_GE(p.p99Ms, p.p95Ms);
    EXPECT_EQ(p.maxMs, 100.0);

    FramePacer pacer(60, FramePacingMode::Balanced);
    pacer.OnPresented(1'000'000);
    const auto skip = pacer.Evaluate(1'005'000, /*decodedQueueDepth=*/2);
    EXPECT_TRUE(skip.skipStaleDecoded);
    const auto wait = pacer.Evaluate(1'005'000, /*decodedQueueDepth=*/1);
    EXPECT_FALSE(wait.presentNow);
    EXPECT_GT(wait.waitUs, 0);
    const auto ready = pacer.Evaluate(1'016'000, /*decodedQueueDepth=*/1);
    EXPECT_TRUE(ready.presentNow);
}

// ---- Bodycam Crash-Reporter Exclusion & Protocol R4.3 Backward Compatibility ---------------

TEST(R43GameProcess, CrashReporterChildIsNeverAdoptedAsGameProcess) {
    EXPECT_TRUE(host::IsCrashReporterExecutable(L"crashreportclient.exe"));
    EXPECT_TRUE(host::IsCrashReporterExecutable(L"bugsplat64.exe"));
    EXPECT_TRUE(host::IsCrashReporterExecutable(L"werfault.exe"));
    EXPECT_FALSE(host::IsCrashReporterExecutable(L"bodycam-win64-shipping.exe"));

    host::ProcessModelOptions opts;
    opts.gameImagePaths = {L"D:\\Steam\\steamapps\\common\\Bodycam\\Bodycam\\Binaries\\Win64\\Bodycam-Win64-Shipping.exe"};
    opts.launchTime = 1000;
    host::ProcessTreeModel model(opts);

    std::vector<host::ProcessSnapshotEntry> snap1 = {
        {368, 400, L"Bodycam-Win64-Shipping.exe"},
        {9408, 368, L"CrashReportClient.exe"},
    };
    auto resolver = [](std::uint32_t pid) -> std::optional<host::ProcessDetails> {
        if (pid == 368) {
            return host::ProcessDetails{2000, L"D:\\Steam\\steamapps\\common\\Bodycam\\Bodycam\\Binaries\\Win64\\Bodycam-Win64-Shipping.exe"};
        }
        if (pid == 9408) {
            return host::ProcessDetails{3000, L"D:\\Steam\\steamapps\\common\\Bodycam\\Engine\\Binaries\\Win64\\CrashReportClient.exe"};
        }
        return std::nullopt;
    };
    (void)model.Update(snap1, resolver);
    EXPECT_TRUE(model.Pids().contains(368));
    EXPECT_FALSE(model.Pids().contains(9408));
}

TEST(R43ProtocolAndSettings, BackwardCompatibleClientPreferencesStreamConfigAndSettings) {
    // R4.3 extended ClientPreferencesMsg round-trip.
    net::ClientPreferencesMsg cp;
    cp.maxWidth = 1920;
    cp.maxHeight = 1080;
    cp.maxFps = 60;
    cp.maxBitrateKbps = 15000;
    cp.requestedWidth = 1366;
    cp.requestedHeight = 768;
    cp.requestedFps = 60;
    cp.requestedBitrateKbps = 10000;
    cp.preferredCodec = 1;
    cp.flags = net::kPrefFlagMatchHostDisplay | net::kPrefFlagAdaptiveBitrate;

    const auto decodedCp = net::DecodeClientPreferences(net::Encode(cp));
    ASSERT_TRUE(decodedCp.has_value());
    EXPECT_EQ(decodedCp->requestedWidth, 1366u);
    EXPECT_EQ(decodedCp->requestedHeight, 768u);
    EXPECT_EQ(decodedCp->flags, cp.flags);

    // R4.3 extended StreamConfigMsg round-trip.
    net::StreamConfigMsg sc;
    sc.codec = 1;
    sc.width = 1920;
    sc.height = 1080;
    sc.fps = 60;
    sc.bitrateKbps = 12000;
    sc.sourceWidth = 1920;
    sc.sourceHeight = 1080;
    sc.hostDisplayWidth = 1920;
    sc.hostDisplayHeight = 1080;
    sc.hostDisplayRefreshHz = 60;
    sc.targetBitrateKbps = 15000;
    sc.currentBitrateKbps = 12000;
    sc.flags = net::kStreamFlagHostDisplayMatched | net::kStreamFlagAdaptiveBitrateActive;

    const auto decodedSc = net::DecodeStreamConfig(net::Encode(sc));
    ASSERT_TRUE(decodedSc.has_value());
    EXPECT_EQ(decodedSc->hostDisplayWidth, 1920u);
    EXPECT_EQ(decodedSc->currentBitrateKbps, 12000u);
    EXPECT_EQ(decodedSc->flags, sc.flags);

    // Privilege SessionError round-trip.
    net::SessionStatusMsg st{net::GameSessionState::GameSelection, "bodycam-05b6", "UAC required",
                             net::SessionError::WaitingForElevation};
    const auto decodedSt = net::DecodeSessionStatus(net::Encode(st));
    ASSERT_TRUE(decodedSt.has_value());
    EXPECT_EQ(decodedSt->error, net::SessionError::WaitingForElevation);

    // ClientSettings R4.3 round-trip.
    client::ClientSettings cs;
    cs.profile = client::ProfileChoice::Competitive;
    cs.presentationMode = PresentationMode::FillScreen;
    cs.useClientDisplayResolution = false;
    cs.requestHostDisplayMatch = true;
    cs.adaptiveBitrate = true;
    cs.lowLatencyPacing = true;
    cs.advancedStatsOverlay = true;
    const auto cs2 = client::ParseSettings(client::SerializeSettings(cs));
    EXPECT_EQ(cs, cs2);

    // HostConfig R4.3 settings parsing.
    HostConfig hc;
    EXPECT_TRUE(ApplyHostSetting(hc, "allow_display_switch", "true").has_value());
    EXPECT_TRUE(ApplyHostSetting(hc, "display_match_mode", "automatic").has_value());
    EXPECT_TRUE(ApplyHostSetting(hc, "max_client_fps", "144").has_value());
    EXPECT_TRUE(hc.allowRemoteDisplaySwitch);
    EXPECT_EQ(hc.displayMatchMode, 2u);
    EXPECT_EQ(hc.maxClientFps, 144u);
}

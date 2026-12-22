#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "client/ClientShell.h"
#include "input/InputInjector.h"
#include "platform/WindowTheme.h"
#include "network/AdaptiveBitrate.h"
#include "capture/WindowCapture.h"

TEST(R433, CaptureRemovesNativeCaptionFromGameFrame) {
    auto crop = orbit::capture::ClientCrop({-1920, 0, 0, 1080}, {-1919, 31, -1, 1079}, 1920, 1080);
    EXPECT_EQ(crop.left, 1);
    EXPECT_EQ(crop.top, 31);
    EXPECT_EQ(crop.right, 1919);
}

TEST(R433, CaptureKeepsFullFrameDuringSizeTransition) {
    auto crop = orbit::capture::ClientCrop({0, 0, 1280, 720}, {0, 30, 1280, 720}, 1920, 1080);
    EXPECT_EQ(crop.top, 0);
    EXPECT_EQ(crop.right, 1920);
    EXPECT_EQ(crop.bottom, 1080);
}

using namespace orbit;
using input::Decision;

namespace {
struct InputHarness {
    input::InputInjector injector;
    std::atomic<unsigned> sent{0};
    bool foreground = true;
    net::InputEventMsg key{1, 'W', 0, 0, 1}, button{3, 1, 0, 0, 1};
    InputHarness() {
        injector.SetSinkForTesting([this](const INPUT&) { ++sent; return 1u; }, true);
        injector.SetActiveTarget(reinterpret_cast<HWND>(1), [this](HWND) { return foreground; });
        injector.EnableByLocalUser();
    }
    void refresh(net::InputEventMsg& e, std::int64_t now = 1) {
        ASSERT_EQ(injector.CurrentState(true, false, now, &e.generation), net::InputState::Active);
    }
};
}

TEST(R432, LockReleasesHeldKeyAndButtonAndInvalidatesQueuedPackets) {
    InputHarness h;
    EXPECT_EQ(h.injector.Deliver(h.key, 1), Decision::Accept);
    EXPECT_EQ(h.injector.Deliver(h.button, 2), Decision::Accept);
    h.injector.SetHostLocked(true);
    EXPECT_EQ(h.sent, 4u);
    EXPECT_EQ(h.injector.PressedCount(), 0u);
    EXPECT_EQ(h.injector.Deliver(h.key, 3), Decision::RejectHostLocked);
    h.injector.SetHostLocked(false);
    EXPECT_EQ(h.injector.Deliver(h.key, 4), Decision::RejectHostLocked);
    h.foreground = false;
    EXPECT_EQ(h.injector.CurrentState(true, false), net::InputState::WaitingForFocus);
    h.foreground = true;
    h.refresh(h.key);
    EXPECT_EQ(h.injector.Deliver(h.key, 5), Decision::Accept);
    EXPECT_EQ(h.sent, 5u);
}

TEST(R432, CleanupPreservesKeysAndButtonsAlsoHeldLocally) {
    InputHarness h;
    EXPECT_EQ(h.injector.Deliver(h.key, 1), Decision::Accept);
    EXPECT_EQ(h.injector.Deliver(h.button, 2), Decision::Accept);
    h.injector.ObserveLocalButton('W', true);
    h.injector.ObserveLocalButton(VK_LBUTTON, true);
    h.injector.SetHostLocked(true);
    EXPECT_EQ(h.sent, 2u);
    EXPECT_EQ(h.injector.PressedCount(), 0u);
}

TEST(R432, LockSerializesDeliveryAndSurvivesReconnectAndEmergencyStop) {
    InputHarness h;
    std::atomic<bool> started{false};
    std::jthread producer([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            (void)h.injector.Deliver(h.key, 1);
            started = true;
        }
    });
    while (!started) std::this_thread::yield();
    h.injector.SetHostLocked(true);
    const auto afterLock = h.sent.load();
    for (int i = 0; i < 100; ++i) EXPECT_EQ(h.injector.Deliver(h.button, i), Decision::RejectHostLocked);
    producer.request_stop();
    producer.join();
    EXPECT_EQ(h.sent, afterLock);
    h.injector.DisableAndRelease();
    h.injector.EnableByLocalUser();
    EXPECT_EQ(h.injector.Deliver(h.button, 102), Decision::RejectHostLocked);
    h.injector.EmergencyStop();
    h.injector.SetHostLocked(false);
    EXPECT_EQ(h.injector.Deliver(h.button, 103), Decision::RejectEmergencyStop);
}

TEST(R432, LocalPriorityExpiresRequiresFreshInputAndManualLockWins) {
    InputHarness h;
    EXPECT_FALSE(h.injector.NotifyLocalPhysicalActivity(1));
    h.injector.SetLocalPriorityMode(input::LocalInputPriorityMode::TemporarySuspendOnLocal, 250000);
    EXPECT_TRUE(h.injector.NotifyLocalPhysicalActivity(100));
    EXPECT_FALSE(h.injector.NotifyLocalPhysicalActivity(200));
    EXPECT_EQ(h.injector.Deliver(h.key, 250100), Decision::RejectLocalPriority);
    EXPECT_EQ(h.injector.Deliver(h.key, 250201), Decision::RejectHostLocked);
    h.refresh(h.key, 250201);
    EXPECT_EQ(h.injector.Deliver(h.key, 250202), Decision::Accept);
    h.injector.SetLocalPriorityMode(input::LocalInputPriorityMode::RequireManualUnlockOnLocal);
    EXPECT_TRUE(h.injector.NotifyLocalPhysicalActivity(300000));
    h.injector.SetLocalPriorityMode(input::LocalInputPriorityMode::ManualLockOnly);
    EXPECT_EQ(h.injector.Deliver(h.key, 9000000), Decision::RejectHostLocked);
}

TEST(R432, CleanupRetriesRefusedReleaseWhileLocked) {
    InputHarness h;
    unsigned calls = 0;
    h.injector.SetSinkForTesting([&](const INPUT&) { return ++calls == 2 ? 0u : 1u; }, true);
    ASSERT_EQ(h.injector.Deliver(h.key, 1), Decision::Accept);
    h.injector.SetHostLocked(true);
    EXPECT_EQ(h.injector.Counters().injectFailures, 1u);
    EXPECT_FALSE(h.injector.CheckFocusAndCleanup());
    EXPECT_EQ(calls, 3u);
    EXPECT_EQ(h.injector.Deliver(h.key, 3), Decision::RejectHostLocked);
}

TEST(R432, RateLimitStillPermitsReleaseOfHeldKey) {
    input::InputPolicy policy;
    policy.EnableByLocalUser();
    net::InputEventMsg key{1, 'W', 0, 0, 1};
    ASSERT_EQ(policy.Decide(key, 1), Decision::Accept);
    net::InputEventMsg move{2, 0, 1, 1, 0};
    for (unsigned i = 1; i < input::InputPolicy::kMaxEventsPerSecond; ++i)
        ASSERT_EQ(policy.Decide(move, 1), Decision::Accept);
    EXPECT_EQ(policy.Decide(move, 1), Decision::RejectRateLimited);
    key.pressed = 0;
    EXPECT_EQ(policy.Decide(key, 1), Decision::Accept);
    EXPECT_EQ(policy.PressedCount(), 0u);
}

TEST(R432, FreshInputGenerationRoundTripsOnlyWithActiveDiagnostics) {
    InputHarness h;
    h.injector.SetHostLocked(true);
    net::InputDiagnosticsMsg diag;
    diag.state = h.injector.CurrentState(true, false, 1, &diag.generation);
    EXPECT_EQ(diag.generation, 0u);
    h.injector.SetHostLocked(false);
    diag.state = h.injector.CurrentState(true, false, 2, &diag.generation);
    auto decoded = net::DecodeInputDiagnostics(net::Encode(diag));
    ASSERT_TRUE(decoded);
    ASSERT_GT(decoded->generation, 0u);
    h.key.generation = decoded->generation;
    auto key = net::DecodeInputEvent(net::Encode(h.key));
    ASSERT_TRUE(key);
    EXPECT_EQ(h.injector.Deliver(*key, 3), Decision::Accept);
}

TEST(R432, DistinguishesEncoderDecoderAndNetworkPressure) {
    net::PipelineBottleneckSample sample;
    sample.encodeMs = 30;
    EXPECT_EQ(net::ClassifyPipelineBottleneck(sample), net::PipelineBottleneck::Encoding);
    sample.encodeMs = 0;
    sample.decodeErrorsDelta = 1;
    EXPECT_EQ(net::ClassifyPipelineBottleneck(sample), net::PipelineBottleneck::Decoding);
    sample.oldestQueuedFrameAgeMs = 150;
    EXPECT_EQ(net::ClassifyPipelineBottleneck(sample), net::PipelineBottleneck::Network);
}

TEST(R432, OnlyDeviceBackedUntaggedInputIsPhysical) {  // the shortcut itself: R91EmergencyLock
    HANDLE device = reinterpret_cast<HANDLE>(1);
    EXPECT_FALSE(input::IsGenuinePhysicalLocalInput(nullptr, 0));
    EXPECT_FALSE(input::IsGenuinePhysicalLocalInput(device, static_cast<ULONG>(input::kOrbitInjectedExtraInfo)));
    ASSERT_TRUE(input::IsGenuinePhysicalLocalInput(device, 0));
}

TEST(R432, FullscreenUnwrapsEncodedPaddingAndKeepsNativeTheme) {
    EXPECT_TRUE(platform::IsCleanBorderlessPopupStyle(platform::ComputeBorderlessFullscreenStyles(
        {WS_OVERLAPPEDWINDOW | WS_MAXIMIZE, WS_EX_CLIENTEDGE})));
    EXPECT_NE(platform::MakeNativeWindowThemeSpec(true).captionColor, platform::MakeNativeWindowThemeSpec(false).captionColor);
    auto r = ComputeUnwrappedPresentationRects(1024, 768, 1920, 1080, 1024, 768, PresentationMode::NativeFit);
    EXPECT_FALSE(r.hasLetterbox);
    EXPECT_EQ(r.src.left, 240);
    EXPECT_EQ(r.src.right, 1680);
}

TEST(R432, DiagnosticExportOmitsTargetAddressAndSessionText) {
    client::ShellModel m;
    m.hostAddress = "private-host";
    m.conn.address = "private-host";
    m.decoderNote = L"private-path";
    m.inputDiag.emplace();
    m.inputDiag->targetExe = "private-game.exe";
    m.statusDetail = L"private-session-detail";
    m.conn.tlsVersion = "TLS 1.3";
    auto report = client::ClientShell::BuildDiagnosticsText(m);
    EXPECT_EQ(report.find(L"private-"), std::wstring::npos);
    EXPECT_NE(report.find(L"TLS 1.3"), std::wstring::npos);
}

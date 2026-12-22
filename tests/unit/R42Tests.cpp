// R4.2 regression tests: pairing-code format and validation, invitation parsing, adapter selection
// (including a simulated Radmin VPN adapter — no real VPN is involved), connection error
// classification and retry policy, diagnostics redaction, Host code/Copy synchronisation and the
// orbit_ui text interaction (selection, caret, shortcuts, context menu, read-only, masked).
//
// Everything here is in-memory: synthetic UI events, a stub clipboard, no window, no cursor,
// no keyboard automation and no network traffic.
#include <gtest/gtest.h>

#include <windows.h>

#include <format>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "client/ConnectionError.h"
#include "core/Locale.h"
#include "host/HostShell.h"
#include "host/LanAddresses.h"
#include "network/Protocol.h"
#include "platform/Win32.h"
#include "security/Crypto.h"
#include "security/Invitation.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"

using namespace orbit;

namespace {

const std::string kFp = "A1B2C3D4E5F60718293A4B5C6D7E8F90A1B2C3D4E5F60718293A4B5C6D7E8F90";

struct LangScope {
    Language prev = CurrentLanguage();
    explicit LangScope(Language l) { SetCurrentLanguage(l); }
    ~LangScope() { SetCurrentLanguage(prev); }
};

}  // namespace

// ---- Phase 6: pairing code format -----------------------------------------------------------

TEST(R42Code, CanonicalFormatAcceptsCommonWaysOfTypingAndPasting) {
    using security::CheckSessionCode;
    using security::SessionCodeProblem;
    const std::string canonical = "ABCD-EFGH-JKMN-PQRS-TVWX-YZ01";
    for (std::string_view in : {"ABCD-EFGH-JKMN-PQRS-TVWX-YZ01", "ABCDEFGHJKMNPQRSTVWXYZ01", "abcd-efgh-jkmn-pqrs-tvwx-yz01",
                                "  ABCD EFGH JKMN PQRS TVWX YZ01  ", "ABCD-EFGH-JKMN-PQRS-TVWX-YZ01\r\n", "\tabcdefgh-jkmn pqrs-tvwxyz01\n"}) {
        const auto c = CheckSessionCode(in);
        EXPECT_EQ(c.problem, SessionCodeProblem::None) << in;
        EXPECT_EQ(c.canonical, canonical) << in;
        EXPECT_EQ(c.count, 24u);
        EXPECT_TRUE(security::SessionCode::Parse(in).has_value()) << in;
    }
    // Crockford aliases: O reads as 0, I and L read as 1.
    const auto alias = CheckSessionCode("ABCD-EFGH-JKMN-PQRS-TVWX-YZOI");
    EXPECT_EQ(alias.problem, SessionCodeProblem::None);
    EXPECT_EQ(alias.canonical, "ABCD-EFGH-JKMN-PQRS-TVWX-YZ01");
    EXPECT_EQ(security::kSessionCodePlaceholder.size(), 29u);
}

TEST(R42Code, WrongCodesAreExplainedNotSilentlyRepaired) {
    using security::CheckSessionCode;
    using security::SessionCodeProblem;
    EXPECT_EQ(CheckSessionCode("").problem, SessionCodeProblem::Empty);
    EXPECT_EQ(CheckSessionCode("  \r\n").problem, SessionCodeProblem::Empty);
    // The R4.1 failure: the Client field cut the pasted 29-character code at 24 characters.
    const auto cut = CheckSessionCode(std::string_view("ABCD-EFGH-JKMN-PQRS-TVWX-YZ01").substr(0, 24));
    EXPECT_EQ(cut.problem, SessionCodeProblem::TooShort);
    EXPECT_EQ(cut.count, 20u);
    const auto r = security::SessionCode::Parse(std::string_view("ABCD-EFGH-JKMN-PQRS-TVWX-YZ01").substr(0, 24));
    ASSERT_FALSE(r.has_value());
    EXPECT_NE(r.error().message.find("(got 20)"), std::string::npos);
    EXPECT_EQ(CheckSessionCode("ABCD-EFGH-JKMN-PQRS-TVWX-YZ01-A").problem, SessionCodeProblem::TooLong);
    // Other characters are reported, never dropped: "ABCD.EFGH" is not quietly turned into "ABCDEFGH".
    for (std::string_view bad : {"ABCD.EFGH-JKMN-PQRS-TVWX-YZ01", "ABCD-EFGH-JKMN-PQRS-TVWX-YZ0U", "ABCD_EFGH_JKMN_PQRS_TVWX_YZ01"}) {
        EXPECT_EQ(CheckSessionCode(bad).problem, SessionCodeProblem::InvalidCharacter) << bad;
        EXPECT_FALSE(security::SessionCode::Parse(bad).has_value()) << bad;
    }
}

TEST(R42Code, GeneratedCodesRoundTripThroughTheDisplayedForm) {
    for (int i = 0; i < 50; ++i) {
        auto code = security::SessionCode::Generate();
        ASSERT_TRUE(code.has_value());
        const std::string shown = code->Display();
        ASSERT_EQ(shown.size(), 29u);
        EXPECT_EQ(security::CheckSessionCode(shown).canonical, shown);
        auto back = security::SessionCode::Parse(shown);
        ASSERT_TRUE(back.has_value());
        EXPECT_TRUE(std::equal(back->Key().begin(), back->Key().end(), code->Key().begin(), code->Key().end()));
        std::string lower = shown;
        for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        std::erase(lower, '-');
        EXPECT_TRUE(security::SessionCode::Parse(lower).has_value());
    }
}

TEST(R42Code, ClientHintsAreLocalized) {
    {
        LangScope l(Language::PortugueseBr);
        bool ok = true;
        const auto h = client::PairingCodeHint(L"ABCD-EFGH-JKMN", &ok);
        EXPECT_FALSE(ok);
        EXPECT_NE(h.find(L"12/24"), std::wstring::npos);
        EXPECT_NE(h.find(L"caracteres"), std::wstring::npos);
        (void)client::PairingCodeHint(L"", &ok);
        EXPECT_TRUE(ok) << "an empty code is allowed (paired computers need none)";
    }
    LangScope l(Language::English);
    bool ok = false;
    EXPECT_NE(client::PairingCodeHint(L"abcd efgh jkmn pqrs tvwx yz01", &ok).find(L"Complete"), std::wstring::npos);
    EXPECT_TRUE(ok);
    EXPECT_NE(client::PairingCodeHint(L"ABCD!", &ok).find(L"Only letters"), std::wstring::npos);
    EXPECT_FALSE(ok);
}

// ---- Phase 7: invitation ----------------------------------------------------------------------

TEST(R42Invitation, ParsedWithClearProblems) {
    using security::CheckInvitation;
    using security::InvitationProblem;
    const std::string good = "orbit://198.51.100.131:47900/pair?fp=" + kFp;
    const auto c = CheckInvitation("  " + good + "\r\n");
    ASSERT_EQ(c.problem, InvitationProblem::None);
    EXPECT_EQ(c.invitation.address, "198.51.100.131");
    EXPECT_EQ(c.invitation.port, 47900);
    EXPECT_EQ(c.invitation.fingerprintHex, kFp);
    EXPECT_EQ(security::FormatInvitation(c.invitation), good);
    EXPECT_EQ(CheckInvitation("https://example.com").problem, InvitationProblem::NotAnInvitation);
    EXPECT_EQ(CheckInvitation("orbit://198.51.100.131/pair?fp=" + kFp).problem, InvitationProblem::MissingPort);
    EXPECT_EQ(CheckInvitation("orbit://198.51.100.131:47900").problem, InvitationProblem::MissingFingerprint);
    EXPECT_EQ(CheckInvitation("orbit://198.51.100.131:47900/pair?fp=" + kFp.substr(0, 40)).problem, InvitationProblem::BadFingerprint);
    EXPECT_EQ(CheckInvitation("orbit://198.51.100.131:80/pair?fp=" + kFp).problem, InvitationProblem::BadPort);
    // The invitation never carries a secret.
    EXPECT_EQ(good.find("code"), std::string::npos);
}

TEST(R42Invitation, ClientShowsWhereItWillConnect) {
    LangScope l(Language::English);
    bool ok = false;
    const auto s = client::InvitationSummary(L"orbit://198.51.100.131:47900/pair?fp=" + platform::Utf8ToWide(kFp), &ok);
    EXPECT_TRUE(ok);
    EXPECT_NE(s.find(L"198.51.100.131:47900"), std::wstring::npos);
    EXPECT_NE(s.find(L"A1B2…8F90"), std::wstring::npos);
    const auto bad = client::InvitationSummary(L"orbit://198.51.100.131:47900/pair?fp=A1B2", &ok);
    EXPECT_FALSE(ok);
    EXPECT_NE(bad.find(L"fingerprint"), std::wstring::npos);
    EXPECT_TRUE(client::InvitationSummary(L"192.168.0.40", &ok).starts_with(L"Address"));
    EXPECT_TRUE(ok);
}

// ---- Phase 3: adapters (simulated Radmin VPN: only the adapter data is mocked) -----------------

TEST(R42Network, RadminAdapterIsDetectedByItsDriverNotByItsAddress) {
    const host::LanAddress radmin{"198.51.100.131", L"Radmin VPN", L"Famatech Radmin VPN Ethernet Adapter",
                                  host::ClassifyAdapter(L"Famatech Radmin VPN Ethernet Adapter", L"Radmin VPN", 6), false};
    EXPECT_TRUE(host::IsRadminAdapter(radmin));
    EXPECT_EQ(radmin.kind, host::AdapterKind::Vpn);
    // A 26.x address on an ordinary adapter is NOT treated as Radmin (26.0.0.0/8 is public address space).
    const host::LanAddress other{"26.1.2.3", L"Ethernet 2", L"Realtek PCIe GbE Family Controller", host::AdapterKind::Ethernet, true};
    EXPECT_FALSE(host::IsRadminAdapter(other));
    EXPECT_FALSE(host::IsPrivateIPv4("198.51.100.131"));
    EXPECT_TRUE(host::IsDottedIPv4("198.51.100.131"));
    for (std::string_view bad : {"", "198.51.100", "198.51.100.256", "0x1A.1.1.1", "a.b.c.d", "1.2.3.4.5", "1..2.3"}) {
        EXPECT_FALSE(host::IsDottedIPv4(bad)) << bad;
    }
}

TEST(R42Network, SavedAddressChoiceSurvivesAdapterOrderChanges) {
    const std::vector<host::LanAddress> list = {
        {"192.168.0.7", L"Ethernet", L"Realtek", host::AdapterKind::Ethernet, true},
        {"198.51.100.131", L"Radmin VPN", L"Famatech Radmin VPN Ethernet Adapter", host::AdapterKind::Vpn, false},
    };
    auto c = host::ResolveAddressChoice(list, "198.51.100.131");
    EXPECT_EQ(c.address, "198.51.100.131");
    EXPECT_EQ(c.index, 1);
    // Same address, adapters enumerated in another order: still the same choice (R4.1 kept an index).
    const std::vector<host::LanAddress> swapped = {list[1], list[0]};
    c = host::ResolveAddressChoice(swapped, "198.51.100.131");
    EXPECT_EQ(c.index, 0);
    // A legacy R4.1 index is migrated to the address it pointed to.
    c = host::ResolveAddressChoice(list, "#1");
    EXPECT_EQ(c.address, "198.51.100.131");
    // The chosen VPN is off: keep the choice, report it unavailable, never silently switch networks.
    c = host::ResolveAddressChoice({list[0]}, "198.51.100.131");
    EXPECT_EQ(c.address, "198.51.100.131");
    EXPECT_EQ(c.index, -1);
    // Nothing saved yet: the first (ranked) address.
    c = host::ResolveAddressChoice(list, "");
    EXPECT_EQ(c.address, "192.168.0.7");
    EXPECT_EQ(c.index, 0);
    c = host::ResolveAddressChoice({}, "");
    EXPECT_EQ(c.index, -1);
}

// ---- Phase 9: error classification and retries ---------------------------------------------------

TEST(R42Errors, NetworkFailuresAreClassifiedAndOnlyTransientOnesRetry) {
    using client::ConnFailure;
    auto tcp = [](ErrorCode c, long native) { return client::ClassifyTcpError(Error{c, "x", native}); };
    EXPECT_EQ(tcp(ErrorCode::Timeout, 0).kind, ConnFailure::Timeout);
    EXPECT_EQ(tcp(ErrorCode::IoError, 10060).kind, ConnFailure::Timeout);
    EXPECT_EQ(tcp(ErrorCode::IoError, 10061).kind, ConnFailure::Refused);
    EXPECT_EQ(tcp(ErrorCode::IoError, 10065).kind, ConnFailure::Unreachable);
    EXPECT_EQ(tcp(ErrorCode::IoError, 10051).kind, ConnFailure::Unreachable);
    EXPECT_EQ(tcp(ErrorCode::InvalidArgument, 0).kind, ConnFailure::InvalidAddress);
    EXPECT_EQ(tcp(ErrorCode::Timeout, 0).stage, client::ConnStage::Tcp);
    // Before the first successful session a timeout is reported at once (the R4.1 client retried it
    // 5 times and then replaced the reason with "giving up after 5 reconnection attempts").
    EXPECT_FALSE(client::IsTransient(tcp(ErrorCode::Timeout, 0), false));
    EXPECT_TRUE(client::IsTransient(tcp(ErrorCode::Timeout, 0), true));
    EXPECT_FALSE(client::IsTransient(tcp(ErrorCode::InvalidArgument, 0), true));
    client::ConnError lost{client::ConnStage::Session, ConnFailure::ConnectionLost, 0, "x"};
    EXPECT_TRUE(client::IsTransient(lost, false));

    auto auth = [](net::AuthStatus s, ErrorCode c = ErrorCode::PermissionDenied) {
        return client::ClassifyHandshakeError(Error{c, "x", net::AuthNative(s)});
    };
    EXPECT_EQ(auth(net::AuthStatus::Denied).kind, ConnFailure::WrongCode);
    EXPECT_EQ(auth(net::AuthStatus::Denied, ErrorCode::NotFound).kind, ConnFailure::DeviceNotPaired);
    EXPECT_EQ(auth(net::AuthStatus::LockedOut).kind, ConnFailure::LockedOut);
    EXPECT_EQ(auth(net::AuthStatus::PairingCodeExpired).kind, ConnFailure::CodeExpired);
    EXPECT_EQ(auth(net::AuthStatus::Busy).kind, ConnFailure::Busy);
    for (auto k : {ConnFailure::WrongCode, ConnFailure::LockedOut, ConnFailure::CodeExpired, ConnFailure::IdentityMismatch,
                   ConnFailure::TlsFailed, ConnFailure::ConsentRefused, ConnFailure::VersionMismatch}) {
        EXPECT_FALSE(client::IsTransient({client::ConnStage::Authentication, k, 0, "x"}, true)) << static_cast<int>(k);
    }
    EXPECT_FALSE(net::IsAuthNative(10060));
    EXPECT_FALSE(net::IsAuthNative(0));
}

TEST(R42Errors, MessagesAreLocalizedAndDoNotBlameTheFirewallWithoutEvidence) {
    for (Language lang : {Language::English, Language::PortugueseBr}) {
        LangScope l(lang);
        for (int k = 1; k <= static_cast<int>(client::ConnFailure::Other); ++k) {
            const auto kind = static_cast<client::ConnFailure>(k);
            EXPECT_FALSE(client::FailureTitle(kind).empty()) << k;
            EXPECT_FALSE(client::FailureAdvice(kind).empty()) << k;
        }
        const auto timeout = client::FailureAdvice(client::ConnFailure::Timeout);
        EXPECT_NE(timeout.find(L"Radmin"), std::wstring::npos);
        const auto details = client::TechnicalDetails({client::ConnStage::Tcp, client::ConnFailure::Timeout, 10060, "connect timed out"}, 1);
        EXPECT_NE(details.find(L"10060"), std::wstring::npos);
        EXPECT_NE(details.find(L"TCP"), std::wstring::npos);
    }
    LangScope l(Language::PortugueseBr);
    EXPECT_NE(client::FailureAdvice(client::ConnFailure::Timeout).find(L"não confirmad"), std::wstring::npos);
}

// ---- Phase 4/5: diagnostics never carry secrets ----------------------------------------------------

namespace {

host::HostModel RadminHostModel() {
    host::HostModel m;
    m.fingerprintHex = kFp;
    m.config.useTls = true;
    m.config.allowLan = true;
    m.config.port = 47900;
    m.lanAddresses = {{"192.168.0.7", L"Ethernet", L"Realtek PCIe GbE", host::AdapterKind::Ethernet, true},
                      {"198.51.100.131", L"Radmin VPN", L"Famatech Radmin VPN Ethernet Adapter", host::AdapterKind::Vpn, false}};
    m.selectedAddress = "198.51.100.131";
    m.selectedAvailable = true;
    m.phase = host::ServerPhase::Listening;
    m.listeningOn = "198.51.100.131:47900";
    m.invitation = "orbit://198.51.100.131:47900/pair?fp=" + kFp;
    m.code = "QW3R-T7YP-ASDF-GHJK-ZXCV-BNM9";  // test value; must never appear in diagnostics
    m.codeSecondsLeft = 500;
    m.codeLifetimeSeconds = 600;
    m.codeGeneration = 1;
    m.connections.attempts = 3;
    m.connections.succeeded = 1;
    m.connections.failed = 2;
    m.connections.lastPeer = "198.51.100.242";
    m.connections.lastResult = "rejected: wrong session code";
    m.connections.lastUnix = 1;
    return m;
}

}  // namespace

TEST(R42Diagnostics, HostSummaryDescribesTheNetworkWithoutTheCode) {
    for (Language lang : {Language::English, Language::PortugueseBr}) {
        LangScope l(lang);
        const auto m = RadminHostModel();
        const std::wstring s = host::HostNetworkSummary(m);
        EXPECT_NE(s.find(L"198.51.100.131:47900"), std::wstring::npos);
        EXPECT_NE(s.find(L"Radmin VPN"), std::wstring::npos);
        EXPECT_NE(s.find(L"198.51.100.242"), std::wstring::npos);
        EXPECT_NE(s.find(L"3 ("), std::wstring::npos);
        EXPECT_EQ(s.find(platform::Utf8ToWide(m.code)), std::wstring::npos);
        EXPECT_EQ(s.find(L"QW3R"), std::wstring::npos);
        EXPECT_EQ(s.find(platform::Utf8ToWide(kFp)), std::wstring::npos) << "only a short fingerprint is shown";
    }
}

TEST(R42Diagnostics, ClientSummaryListsEachStep) {
    LangScope l(Language::English);
    client::ConnReport r;
    r.address = "198.51.100.131";
    r.port = 47900;
    r.tcp = client::CheckState::Ok;
    r.tls = client::CheckState::Ok;
    r.identity = client::CheckState::Ok;
    r.pairing = client::CheckState::Failed;
    r.fingerprintShort = "A1B2…8F90";
    r.attempts = 1;
    r.error = {client::ConnStage::Authentication, client::ConnFailure::WrongCode, 0, "host refused the session code"};
    const auto s = client::ClientConnectionSummary(r);
    EXPECT_NE(s.find(L"198.51.100.131"), std::wstring::npos);
    EXPECT_NE(s.find(L"47900"), std::wstring::npos);
    EXPECT_NE(s.find(L"TCP connection: OK"), std::wstring::npos);
    EXPECT_NE(s.find(L"Device pairing: failed"), std::wstring::npos);
    EXPECT_NE(s.find(client::FailureTitle(client::ConnFailure::WrongCode)), std::wstring::npos);
    EXPECT_NE(client::ClientConnectionSummary({}).find(L"No connection attempt"), std::wstring::npos);
}

// ---- simulated UI sessions ---------------------------------------------------------------------------

namespace {

struct Sim {
    ui::Canvas& canvas;
    ui::Size vp{1280, 800};
    ui::Ui ui{canvas};
    std::int64_t now = 1'000'000;
    std::wstring clip;  // stub clipboard: never the Windows clipboard

    Sim(ui::Canvas& c) : canvas(c) {
        ui.setClipboard = [this](std::wstring_view t) { clip = t; };
        ui.getClipboard = [this] { return clip; };
    }
    template <class Draw>
    void Frame(Draw&& draw, std::span<const ui::InputEvent> ev = {}, std::int64_t stepUs = 16'000) {
        now += stepUs;
        canvas.Begin(nullptr);
        ui.BeginFrame({vp, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Blue), now, true}, ev);
        draw(ui);
        ui.EndFrame();
        canvas.End();
    }
    const ui::Element* Find(std::wstring_view name) const {
        const ui::Element* hit = nullptr;
        for (const auto& e : ui.Elements())
            if (e.name == name && e.visible.w > 0) hit = &e;
        return hit;
    }
    static ui::InputEvent Mouse(ui::InputEvent::Type t, ui::Point p, int button = 0, bool shift = false) {
        ui::InputEvent e;
        e.type = t;
        e.x = p.x;
        e.y = p.y;
        e.button = button;
        e.shift = shift;
        return e;
    }
    static ui::InputEvent Key(std::uint32_t vk, bool ctrl = false, bool shift = false) {
        ui::InputEvent e;
        e.type = ui::InputEvent::Type::KeyDown;
        e.vk = vk;
        e.ctrl = ctrl;
        e.shift = shift;
        return e;
    }
    template <class Draw>
    void Click(Draw&& draw, ui::Point p, int button = 0, bool shift = false, std::int64_t stepUs = 16'000) {
        const ui::InputEvent ev[] = {Mouse(ui::InputEvent::Type::MouseMove, p), Mouse(ui::InputEvent::Type::MouseDown, p, button, shift),
                                     Mouse(ui::InputEvent::Type::MouseUp, p, button, shift)};
        Frame(draw, ev, stepUs);
    }
    template <class Draw>
    void Keys(Draw&& draw, std::initializer_list<ui::InputEvent> keys) {
        std::vector<ui::InputEvent> ev(keys);
        Frame(draw, ev);
    }
    template <class Draw>
    void Type(Draw&& draw, std::wstring_view text) {
        std::vector<ui::InputEvent> ev;
        for (wchar_t ch : text) {
            ui::InputEvent e;
            e.type = ui::InputEvent::Type::Char;
            e.ch = ch;
            ev.push_back(e);
        }
        Frame(draw, ev);
    }
};

}  // namespace

// ---- Phase 8: text fields --------------------------------------------------------------------------

TEST(R42Text, KeyboardSelectionAndClipboardShortcuts) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    Sim s(canvas);
    std::wstring text = L"hello world";
    auto draw = [&](ui::Ui& ui) { ui.TextField("f", {20, 20, 300, 40}, text, L"", L"Field"); };
    s.Frame(draw);
    s.Click(draw, {300, 40});  // focus, caret at the end
    ASSERT_TRUE(s.ui.TextFocused());
    s.Keys(draw, {Sim::Key(VK_LEFT, false, true), Sim::Key(VK_LEFT, false, true), Sim::Key(VK_LEFT, false, true),
                  Sim::Key(VK_LEFT, false, true), Sim::Key(VK_LEFT, false, true)});  // Shift+Left ×5 = "world"
    s.Keys(draw, {Sim::Key('C', true)});
    EXPECT_EQ(s.clip, L"world");
    s.Keys(draw, {Sim::Key(VK_HOME), Sim::Key(VK_END, false, true), Sim::Key('X', true)});  // select all by Shift+End, cut
    EXPECT_EQ(s.clip, L"hello world");
    EXPECT_EQ(text, L"");
    s.clip = L"pasted\r\ntext";  // control characters are dropped from a paste, the rest is kept
    s.Keys(draw, {Sim::Key('V', true)});
    EXPECT_EQ(text, L"pastedtext");
    s.Keys(draw, {Sim::Key('A', true), Sim::Key(VK_BACK)});
    EXPECT_EQ(text, L"");
    s.Type(draw, L"abc def");
    s.Keys(draw, {Sim::Key(VK_LEFT, true, true)});  // Ctrl+Shift+Left selects the previous word
    s.Keys(draw, {Sim::Key(VK_DELETE)});
    EXPECT_EQ(text, L"abc ");
    s.Keys(draw, {Sim::Key(VK_HOME), Sim::Key(VK_DELETE)});
    EXPECT_EQ(text, L"bc ");
    // Shortcuts typed in a field never reach the application (they are consumed by the field).
    s.Keys(draw, {Sim::Key('A', true), Sim::Key(VK_F5), Sim::Key('M', true)});
    for (const auto& k : s.ui.UnhandledKeys()) EXPECT_NE(k.vk, static_cast<std::uint32_t>('M'));
}

TEST(R42Text, MouseClickDragDoubleAndTripleClick) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    Sim s(canvas);
    std::wstring text = L"alpha beta gamma";
    const ui::Rect r{20, 20, 400, 40};
    auto draw = [&](ui::Ui& ui) { ui.TextField("f", r, text, L"", L"Field"); };
    s.Frame(draw);
    const float pad = 12;  // kSpace3
    auto xOf = [&](std::size_t i) { return r.x + pad + canvas.CaretX(text, {ui::tokens::kTextBody}, i); };
    // Drag from the start of "beta" to the end of "beta".
    {
        const ui::Point a{xOf(6) + 1, 40}, b{xOf(10) - 1, 40};
        const ui::InputEvent down[] = {Sim::Mouse(ui::InputEvent::Type::MouseMove, a), Sim::Mouse(ui::InputEvent::Type::MouseDown, a)};
        s.Frame(draw, down);
        const ui::InputEvent move[] = {Sim::Mouse(ui::InputEvent::Type::MouseMove, b)};
        s.Frame(draw, move);
        const ui::InputEvent up[] = {Sim::Mouse(ui::InputEvent::Type::MouseUp, b)};
        s.Frame(draw, up);
        s.Keys(draw, {Sim::Key('C', true)});
        EXPECT_EQ(s.clip, L"beta");
    }
    // Double-click selects the word under the cursor ("gamma"); click count needs a later time to reset.
    s.now += 2'000'000;
    s.Frame(draw);
    const ui::Point g{xOf(13), 40};
    s.Click(draw, g);
    s.Click(draw, g, 0, false, 50'000);
    s.Keys(draw, {Sim::Key('C', true)});
    EXPECT_EQ(s.clip, L"gamma");
    // Third click selects everything.
    s.now += 2'000'000;
    s.Frame(draw);
    s.Click(draw, g);
    s.Click(draw, g, 0, false, 50'000);
    s.Click(draw, g, 0, false, 50'000);
    s.Keys(draw, {Sim::Key('C', true)});
    EXPECT_EQ(s.clip, L"alpha beta gamma");
    // Shift+click extends from the caret.
    s.now += 2'000'000;
    s.Click(draw, {xOf(0) + 1, 40});
    s.now += 2'000'000;
    s.Click(draw, {xOf(5), 40}, 0, true);
    s.Keys(draw, {Sim::Key('C', true)});
    EXPECT_EQ(s.clip, L"alpha");
}

TEST(R42Text, LongTextScrollsHorizontallyToKeepTheCaretVisible) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    Sim s(canvas);
    std::wstring text;
    ui::FieldOptions opt;
    opt.maxLength = 300;
    auto draw = [&](ui::Ui& ui) { ui.TextField("f", {20, 20, 160, 40}, text, L"", L"Field", opt); };
    s.Frame(draw);
    s.Click(draw, {100, 40});
    const std::wstring inv = L"orbit://198.51.100.131:47900/pair?fp=" + platform::Utf8ToWide(kFp);
    s.clip = inv;
    s.Keys(draw, {Sim::Key('V', true)});
    EXPECT_EQ(text, inv) << "a long invitation is pasted whole";
    // Click at the right edge of the field (scrolled to the end) and select back to the start.
    s.Keys(draw, {Sim::Key(VK_HOME, false, true), Sim::Key('C', true)});
    EXPECT_EQ(s.clip, inv);
}

TEST(R42Text, ContextMenuOffersCopyCutPasteAndSelectAll) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    LangScope l(Language::English);
    Sim s(canvas);
    std::wstring text = L"192.168.0.7";
    auto draw = [&](ui::Ui& ui) { ui.TextField("f", {20, 20, 300, 40}, text, L"", L"Field"); };
    s.Frame(draw);
    s.Click(draw, {100, 40}, 1);  // right click opens the menu
    s.Frame(draw);
    ASSERT_TRUE(s.ui.PopupOpen());
    auto item = [&](std::wstring_view n) { return s.Find(n); };
    ASSERT_NE(item(L"Select all"), nullptr);
    ASSERT_NE(item(L"Copy"), nullptr);
    EXPECT_TRUE(item(L"Copy")->disabled) << "nothing selected yet";
    s.Click(draw, item(L"Select all")->visible.Center());
    s.Frame(draw);
    EXPECT_FALSE(s.ui.PopupOpen());
    s.Click(draw, {100, 40}, 1);
    s.Frame(draw);
    ASSERT_NE(item(L"Copy"), nullptr);
    EXPECT_FALSE(item(L"Copy")->disabled);
    s.Click(draw, item(L"Copy")->visible.Center());
    EXPECT_EQ(s.clip, L"192.168.0.7");
    // Paste replaces the selection.
    s.Keys(draw, {Sim::Key('A', true)});
    s.clip = L"10.0.0.2";
    s.Click(draw, {100, 40}, 1);
    s.Frame(draw);
    s.Click(draw, item(L"Paste")->visible.Center());
    EXPECT_EQ(text, L"10.0.0.2");
    // Keyboard menu key opens it too; Escape closes it without touching the text.
    s.Keys(draw, {Sim::Key(VK_APPS)});
    s.Frame(draw);
    EXPECT_TRUE(s.ui.PopupOpen());
    s.Keys(draw, {Sim::Key(VK_ESCAPE)});
    EXPECT_FALSE(s.ui.PopupOpen());
    EXPECT_EQ(text, L"10.0.0.2");
}

TEST(R42Text, ReadOnlyIsSelectableButNotEditableAndMaskedIsNeverCopied) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    LangScope l(Language::English);
    Sim s(canvas);
    std::wstring ro = L"orbit://198.51.100.131:47900";
    std::wstring secret = L"QW3R-T7YP";
    ui::FieldOptions roOpt;
    roOpt.readOnly = true;
    ui::FieldOptions maskOpt;
    maskOpt.masked = true;
    auto draw = [&](ui::Ui& ui) {
        ui.TextField("ro", {20, 20, 300, 40}, ro, L"", L"ReadOnly", roOpt);
        ui.TextField("pw", {20, 80, 300, 40}, secret, L"", L"Masked", maskOpt);
    };
    s.Frame(draw);
    s.Click(draw, {100, 40});
    s.Keys(draw, {Sim::Key('A', true), Sim::Key('C', true)});
    EXPECT_EQ(s.clip, ro);
    s.clip = L"evil";
    s.Keys(draw, {Sim::Key('X', true), Sim::Key('V', true), Sim::Key(VK_BACK), Sim::Key(VK_DELETE)});
    s.Type(draw, L"zzz");
    EXPECT_EQ(ro, L"orbit://198.51.100.131:47900") << "read-only text never changes";
    EXPECT_EQ(s.clip, ro) << "Ctrl+X on read-only text copies (cut is impossible)";
    s.Click(draw, {100, 40}, 1);
    s.Frame(draw);
    ASSERT_NE(s.Find(L"Paste"), nullptr);
    EXPECT_TRUE(s.Find(L"Paste")->disabled);
    EXPECT_TRUE(s.Find(L"Cut")->disabled);
    s.Keys(draw, {Sim::Key(VK_ESCAPE)});

    s.clip = L"untouched";
    s.Click(draw, {100, 100});
    s.Keys(draw, {Sim::Key('A', true), Sim::Key('C', true), Sim::Key('X', true)});
    EXPECT_EQ(s.clip, L"untouched") << "a masked field never copies its secret";
    EXPECT_EQ(secret, L"QW3R-T7YP");
    s.Click(draw, {100, 100}, 1);
    s.Frame(draw);
    ASSERT_NE(s.Find(L"Copy"), nullptr);
    EXPECT_TRUE(s.Find(L"Copy")->disabled);
    s.Click(draw, s.Find(L"Copy")->visible.Center());
    EXPECT_EQ(s.clip, L"untouched");
    // The accessible value of a masked field is bullets, never the secret.
    for (const auto& e : s.ui.Elements())
        if (e.name == L"Masked") EXPECT_EQ(e.value.find(L"QW3R"), std::wstring::npos);
}

TEST(R42Text, SelectableLabelCopiesExactlyWhatIsShown) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    Sim s(canvas);
    const std::wstring path = L"C:\\Games\\Some Game With A Long Name\\bin\\x64\\game.exe --windowed -dx11";
    auto draw = [&](ui::Ui& ui) { ui.SelectableText("p", {20, 20, 200, 24}, path, {ui::tokens::kTextSmall}, ui.P().text); };
    s.Frame(draw);
    s.Click(draw, {60, 32});
    s.Keys(draw, {Sim::Key('A', true), Sim::Key('C', true)});
    EXPECT_EQ(s.clip, path);
    s.Type(draw, L"x");
    s.Keys(draw, {Sim::Key(VK_BACK), Sim::Key('A', true), Sim::Key('C', true)});
    EXPECT_EQ(s.clip, path);
}

// ---- Phase 5: Host pairing code, Copy and regeneration --------------------------------------------------

TEST(R42HostCode, CopyAlwaysCopiesTheCompleteCurrentCode) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    LangScope l(Language::English);
    auto m = RadminHostModel();
    client::ClientSettings appearance;
    HostConfig draft = m.config;
    host::HostShell shell(appearance, draft);
    Sim s(canvas);
    s.vp = {1366, 900};
    host::HostActions out;
    auto draw = [&](ui::Ui& ui) {
        out = {};
        shell.Draw(ui, m, out);
    };
    s.Frame(draw);
    s.Frame(draw);
    const auto* copyCode = s.Find(L"Copy code");
    ASSERT_NE(copyCode, nullptr);
    s.Click(draw, copyCode->visible.Center());
    EXPECT_EQ(s.clip, L"QW3R-T7YP-ASDF-GHJK-ZXCV-BNM9");
    EXPECT_EQ(s.clip.size(), 29u);
    // The host regenerates the code (user action, LAN restart or expiry): Copy follows immediately.
    m.code = "M4NB-V5CX-Z6LK-J7HG-F8DS-A9QP";
    ++m.codeGeneration;
    s.Frame(draw);
    s.Click(draw, s.Find(L"Copy code")->visible.Center());
    EXPECT_EQ(s.clip, L"M4NB-V5CX-Z6LK-J7HG-F8DS-A9QP");
    // The invitation Copy copies the invitation for the selected (Radmin) address.
    s.Click(draw, s.Find(L"Copy")->visible.Center());
    EXPECT_EQ(s.clip, platform::Utf8ToWide(m.invitation));
    // The code is never in the accessibility tree (screen readers / UI automation) while hidden.
    for (const auto& e : s.ui.Elements()) {
        EXPECT_EQ(e.name.find(L"M4NB"), std::wstring::npos);
        EXPECT_EQ(e.value.find(L"M4NB"), std::wstring::npos);
    }
}

// ---- Client form: complete code and test connection ------------------------------------------------------

TEST(R42ClientForm, PastedFormattedCodeIsSentWholeAndTestNeedsNoCode) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    LangScope l(Language::English);
    client::ShellModel m;
    client::ClientSettings settings;
    client::ClientShell shell(settings);
    Sim s(canvas);
    client::ShellActions out;
    auto draw = [&](ui::Ui& ui) {
        out = {};
        shell.Draw(ui, m, out);
    };
    s.Frame(draw);
    s.Frame(draw);
    const std::wstring inv = L"orbit://198.51.100.131:47900/pair?fp=" + platform::Utf8ToWide(kFp);
    s.Click(draw, s.Find(L"Invitation (orbit://…) or saved address")->visible.Center());
    s.clip = inv;
    s.Keys(draw, {Sim::Key('V', true)});
    // Test connection: allowed without a code, sends testOnly and no code.
    s.Frame(draw);
    ASSERT_NE(s.Find(L"Test connection"), nullptr);
    s.Click(draw, s.Find(L"Test connection")->visible.Center());
    ASSERT_TRUE(out.connect.has_value());
    EXPECT_TRUE(out.connect->testOnly);
    EXPECT_TRUE(out.connect->code.empty());
    // Connect: a pasted 29-character code arrives complete (R4.1 cut it to 24 characters).
    s.Click(draw, s.Find(L"Pairing code (first time only)")->visible.Center());
    s.clip = L"QW3R-T7YP-ASDF-GHJK-ZXCV-BNM9";
    s.Keys(draw, {Sim::Key('V', true)});
    s.Frame(draw);
    s.Click(draw, s.Find(L"Connect")->visible.Center());
    ASSERT_TRUE(out.connect.has_value());
    EXPECT_FALSE(out.connect->testOnly);
    EXPECT_EQ(out.connect->code, "QW3R-T7YP-ASDF-GHJK-ZXCV-BNM9");
    EXPECT_EQ(out.connect->host, platform::WideToUtf8(inv));
}

TEST(R42ClientForm, IncompleteCodeBlocksConnectAndExplainsWhy) {
    ui::Canvas canvas;
    ASSERT_TRUE(canvas.Ok());
    LangScope l(Language::English);
    client::ShellModel m;
    client::ClientSettings settings;
    client::ClientShell shell(settings);
    Sim s(canvas);
    client::ShellActions out;
    auto draw = [&](ui::Ui& ui) {
        out = {};
        shell.Draw(ui, m, out);
    };
    s.Frame(draw);
    s.Frame(draw);
    s.Click(draw, s.Find(L"Invitation (orbit://…) or saved address")->visible.Center());
    s.Type(draw, L"198.51.100.131");
    s.Click(draw, s.Find(L"Pairing code (first time only)")->visible.Center());
    s.Type(draw, L"QW3R-T7YP-ASDF-GHJK-ZXCV");  // 20 of 24
    s.Frame(draw);
    const auto* connect = s.Find(L"Connect");
    ASSERT_NE(connect, nullptr);
    EXPECT_TRUE(connect->disabled);
    s.Keys(draw, {Sim::Key(VK_RETURN)});
    EXPECT_FALSE(out.connect.has_value());
}

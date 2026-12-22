#include "host/HostShell.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <format>

#include "client/ClientShell.h"  // client::L
#include "core/Clock.h"
#include "core/Locale.h"
#include "orbit/Version.h"
#include "core/Version.h"
#include "platform/Win32.h"

namespace orbit::host {

using client::L;
using ui::Color;
using ui::Font;
using ui::HAlign;
using ui::Icon;
using ui::Rect;
using ui::TextOptions;
using ui::TextStyle;
using ui::VAlign;
using ui::Weight;
namespace tk = ui::tokens;

namespace {

TextStyle T(float size, Weight w = Weight::Regular, Font f = Font::Text) { return {size, w, f}; }
std::wstring W(std::string_view s) { return platform::Utf8ToWide(s); }
bool PT() { return CurrentLanguage() == Language::PortugueseBr; }

bool InGame(net::GameSessionState s) {
    return s == net::GameSessionState::LaunchingGame || s == net::GameSessionState::WaitingForGameWindow ||
           s == net::GameSessionState::Playing || s == net::GameSessionState::Paused;
}

std::wstring Duration(std::int64_t s) {
    if (s < 0) s = 0;
    if (s >= 3600) return std::format(L"{}:{:02}:{:02}", s / 3600, (s / 60) % 60, s % 60);
    return std::format(L"{}:{:02}", s / 60, s % 60);
}

std::wstring DateText(std::int64_t unix) {
    if (unix <= 0) return L(L"Never", L"Nunca");
    const std::int64_t days = (static_cast<std::int64_t>(::time(nullptr)) - unix) / 86400;
    if (days <= 0) return L(L"Today", L"Hoje");
    if (days == 1) return L(L"Yesterday", L"Ontem");
    return std::format(L"{} {}", days, L(L"days ago", L"dias atrás"));
}

float PairingBlockHeight(const HostModel& m) { return 22 + (m.config.allowLan ? 36.0f + 6 + 24 : 0) + 36 + 18 + 26 + 64 + 28; }

std::wstring GroupFingerprint(std::string_view hex) {
    std::wstring out;
    for (std::size_t i = 0; i < hex.size(); ++i) {
        if (i && i % 4 == 0) out += (i % 32 == 0) ? L'\n' : L' ';
        out.push_back(static_cast<wchar_t>(hex[i]));
    }
    return out;
}

std::wstring StateTitle(const HostModel& m) {
    switch (m.phase) {
        case ServerPhase::Stopped: return L(L"Hosting is off", L"Transmissão desligada");
        case ServerPhase::Listening: return L(L"Waiting for a client", L"Aguardando um cliente");
        case ServerPhase::Handshaking: return L(L"A client is connecting…", L"Um cliente está conectando…");
        default: break;
    }
    if (m.gameState == net::GameSessionState::Playing) return std::format(L"{} · {}", L(L"Streaming", L"Transmitindo"), m.gameTitle);
    if (InGame(m.gameState)) return std::format(L"{} {}", L(L"Starting", L"Iniciando"), m.gameTitle);
    return std::format(L"{} {}", m.clientName, L(L"is choosing a game", L"está escolhendo um jogo"));
}

struct InputText {
    std::wstring title, detail;
    bool ok = false;
};

InputText DescribeInput(const HostModel& m) {
    InputText t;
    using S = net::InputState;
    if (!m.inputAllowed) {
        t.title = L(L"Off", L"Desligado");
        t.detail = L(L"The client can watch and listen only. Turn this on to let it control the game.",
                     L"O cliente só assiste e ouve. Ative para permitir que ele controle o jogo.");
        return t;
    }
    const S s = m.inputDiag ? m.inputDiag->state : S::WaitingForGame;
    switch (s) {
        case S::Active:
            t.title = L(L"Active", L"Ativo");
            t.detail = L(L"Keyboard and mouse go to the game window only.", L"Teclado e mouse vão somente para a janela do jogo.");
            t.ok = true;
            break;
        case S::WaitingForGame:
            t.title = L(L"Waiting for a game", L"Aguardando um jogo");
            t.detail = L(L"Input starts when the client plays an authorized game.", L"A entrada começa quando o cliente jogar um jogo autorizado.");
            break;
        case S::WaitingForFocus:
            t.title = L(L"Waiting for the game window", L"Aguardando a janela do jogo");
            t.detail = L(L"Another window is in front on this PC. Click the game window here to resume.",
                         L"Outra janela está na frente neste PC. Clique na janela do jogo aqui para retomar.");
            break;
        case S::ClientForeground:
            t.title = L(L"The client window is in front", L"A janela do cliente está na frente");
            t.detail = L(L"Testing on this same PC? The Client window has focus, so input is held back by design. Put the game "
                         L"window in front, or use a second computer.",
                         L"Testando no mesmo PC? A janela do Client tem o foco, então a entrada é retida de propósito. Coloque a "
                         L"janela do jogo na frente ou use um segundo computador.");
            break;
        case S::BlockedByWindows:
            t.title = L(L"Blocked by Windows", L"Bloqueado pelo Windows");
            t.detail = L(L"The game runs as administrator (or Windows refused the input). OrbitStream does not bypass this; run "
                         L"the game without administrator rights.",
                         L"O jogo roda como administrador (ou o Windows recusou a entrada). O OrbitStream não contorna isso; "
                         L"execute o jogo sem direitos de administrador.");
            break;
        case S::SecureDesktop:
            t.title = L(L"Secure desktop", L"Área de trabalho segura");
            t.detail = L(L"The PC is locked or showing a UAC prompt; input is paused.",
                         L"O PC está bloqueado ou exibindo um aviso do UAC; a entrada está pausada.");
            break;
        case S::EmergencyStop:
            t.title = L(L"Stopped (emergency)", L"Parado (emergência)");
            t.detail = L(L"Turn input on again to resume.", L"Ative a entrada novamente para retomar.");
            break;
        case S::LockedByHost:
            t.title = L(L"Locked by Host", L"Bloqueado pelo Host");
            t.detail = L(L"Remote input is temporarily locked while video and audio continue. Unlock when ready.",
                         L"O controle remoto está temporariamente bloqueado enquanto vídeo e áudio continuam. Libere quando quiser.");
            break;
        case S::SuspendedLocalActivity:
            if (m.localMouseActive) {
                t.title = L(L"Local mouse has priority", L"Mouse local com prioridade");
                t.detail = L(L"Remote mouse and keyboard come back by themselves a few seconds after you stop using this mouse. Controllers keep working.",
                             L"Mouse e teclado remotos voltam sozinhos poucos segundos depois que você parar de usar este mouse. Controles continuam funcionando.");
                break;
            }
            t.title = L(L"Paused (local input priority)", L"Pausado (prioridade de controle local)");
            t.detail = L(L"Local keyboard or mouse activity on this PC temporarily suspended remote input.",
                         L"Atividade física local de teclado ou mouse neste PC suspendeu temporariamente a entrada remota.");
            break;
        default:
            t.title = L(L"Off", L"Desligado");
            break;
    }
    return t;
}

}  // namespace

std::vector<std::pair<std::wstring, std::wstring>> HostNetworkRows(const HostModel& m) {
    std::vector<std::pair<std::wstring, std::wstring>> rows;
    const bool running = m.phase != ServerPhase::Stopped;
    rows.emplace_back(L(L"Server", L"Servidor"), running ? L(L"Running", L"Em execução") : L(L"Stopped", L"Parado"));
    rows.emplace_back(L(L"Listening on", L"Escutando em"),
                      running && !m.listeningOn.empty() ? W(m.listeningOn) : std::format(L"— ({}:{})", L(L"not hosting", L"sem transmissão"), m.config.port));
    std::wstring selected = L"—";
    if (!m.config.allowLan) {
        selected = std::format(L"127.0.0.1 · {}", L(L"this PC only", L"somente este PC"));
    } else if (!m.selectedAddress.empty()) {
        selected = W(m.selectedAddress);
        for (const auto& a : m.lanAddresses) {
            if (a.address == m.selectedAddress) {
                selected += std::format(L" · {} ({})", a.adapterName,
                                        IsRadminAdapter(a) ? std::wstring(L"Radmin VPN") : std::wstring(AdapterKindName(a.kind, PT())));
            }
        }
        if (!m.selectedAvailable) selected += std::format(L" · {}", L(L"NOT ACTIVE", L"NÃO ATIVO"));
    }
    rows.emplace_back(L(L"Selected adapter", L"Adaptador escolhido"), selected);
    std::wstring all;
    std::wstring radmin = L(L"not detected", L"não detectado");
    for (const auto& a : m.lanAddresses) {
        if (!all.empty()) all += L"; ";
        all += std::format(L"{} {}", a.adapterName, W(a.address));
        if (IsRadminAdapter(a)) radmin = std::format(L"{} ({})", W(a.address), L(L"adapter up", L"adaptador ativo"));
    }
    rows.emplace_back(L(L"Adapters (IPv4, up)", L"Adaptadores (IPv4, ativos)"), all.empty() ? L"—" : all);
    rows.emplace_back(L"Radmin VPN", radmin);
    rows.emplace_back(L(L"Network access (LAN/VPN)", L"Acesso pela rede (LAN/VPN)"),
                      m.config.allowLan ? L(L"On", L"Ligado") : L(L"Off — this PC only", L"Desligado — só este PC"));
    rows.emplace_back(L"TLS", m.config.useTls && !m.fingerprintHex.empty()
                                  ? std::format(L"{} · {}…{}", L(L"On", L"Ativo"), W(m.fingerprintHex.substr(0, 4)),
                                                W(m.fingerprintHex.substr(m.fingerprintHex.size() - 4)))
                                  : std::wstring(L(L"Off", L"Desligado")));
    const auto& c = m.connections;
    rows.emplace_back(L(L"Connection attempts", L"Tentativas de conexão"),
                      std::format(L"{} ({} {}, {} {})", c.attempts, c.succeeded, L(L"ok", L"ok"), c.failed, L(L"failed", L"falharam")));
    rows.emplace_back(L(L"Last connection", L"Última conexão"),
                      c.lastUnix == 0 ? std::wstring(L(L"none since hosting started", L"nenhuma desde o início da transmissão"))
                                      : std::format(L"{} — {}", W(c.lastPeer), W(c.lastResult)));
    if (!m.tlsProtocolVersion.empty()) {
        rows.emplace_back(L(L"Negotiated TLS version", L"Versão TLS negociada"), W(m.tlsProtocolVersion));
    }
    if (m.directP2p) {  // R8.0
        rows.emplace_back(L(L"Direct P2P", L"Conexão Direta P2P"),
                          std::format(L"Direct-P2P UDP-GCM · {} {} B · NAT {}", L(L"MTU budget", L"orçamento MTU"), m.udpPayloadBudget, W(m.natType)));
    }
    if (m.phase == ServerPhase::Streaming) {
        rows.emplace_back(L(L"Apparent bottleneck", L"Gargalo aparente"), W(m.bottleneck));
        rows.emplace_back(L(L"TCP send / queue age", L"Envio TCP / idade na fila"),
                          std::format(L"{:.1f} ms · {:.1f} ms ({} slow)", m.lastSendMs, m.oldestQueuedAgeMs, m.slowSendCount));
    }
    const auto& dd = m.displayDiag;
    if (dd.requestedWidth > 0) {
        rows.emplace_back(
            L(L"Display matching", L"Adaptação de monitor"),
            std::format(L"req {}×{}@{} | orig {}×{}@{}Hz | auth={} sup={} tried={} readback={} -> {}×{}@{}Hz | restore={}",
                        dd.requestedWidth, dd.requestedHeight, dd.requestedFps,
                        dd.hostOriginalMode.width, dd.hostOriginalMode.height, dd.hostOriginalMode.refreshHz,
                        dd.localAuthorizationEnabled ? L"yes" : L"no", dd.modeSupported ? L"yes" : L"no",
                        dd.physicalSwitchAttempted ? L"yes" : L"no", dd.readbackVerified ? L"verified" : L"no",
                        dd.actualHostModeAfter.width, dd.actualHostModeAfter.height, dd.actualHostModeAfter.refreshHz,
                        W(dd.restorationStatus)));
    }
    rows.emplace_back(L(L"Virtual controller (Xbox 360)", L"Controle virtual (Xbox 360)"), HostGamepadStatusText(m, true));
    // R9.0
    const bool playing = m.gameState == net::GameSessionState::Playing;
    rows.emplace_back(L(L"Session mode", L"Modo da sessão"), playing ? L(L"Game", L"Jogo") : L"—");
    using MS = audio::HostMuteState;
    const std::wstring mute = m.hostMute == MS::Muted ? L(L"this PC is muted", L"este PC está mudo")
                              : m.hostMute == MS::AlreadyMuted ? L(L"already muted by the user", L"já estava mudo")
                              : m.hostMute == MS::Failed ? L(L"could not mute", L"não foi possível mutar")
                                                         : L(L"this PC is audible", L"este PC está audível");
    rows.emplace_back(L(L"Session audio", L"Áudio da sessão"), !playing ? std::wstring(L"—") : std::format(L"{} · {}", L(L"game only", L"só o jogo"), mute));
    // R9.1
    rows.emplace_back(L(L"Local mouse priority", L"Prioridade do mouse local"),
                      !m.config.localMousePriority ? std::wstring(L(L"Off", L"Desligada"))
                      : std::format(L"{} · {}", m.localMouseActive ? L(L"active now", L"ativa agora") : L(L"On", L"Ligada"),
                                    std::format(L"{} {}", m.localMousePauses, m.localMousePauses == 1 ? L(L"pause", L"pausa") : L(L"pauses", L"pausas"))));
    return rows;
}

std::wstring HostNetworkSummary(const HostModel& m) {
    std::wstring s = std::format(L"OrbitStream Host {} — ", W(kBuildLabel));  // R6.0: + build label
    s += L(L"network diagnostics", L"diagnóstico de rede");
    s += L"\r\n";
    auto sanitized = m;
    sanitized.connections.lastResult = m.connections.lastOk ? "ok" : "closed or refused";
    for (const auto& [k, v] : HostNetworkRows(sanitized)) s += std::format(L"{}: {}\r\n", k, v);
    // R9.1: fixed names, the same in both languages
    s += std::format(L"LocalMousePriority: {} active={} pauses={}\r\n", m.config.localMousePriority ? L"ON" : L"OFF", m.localMouseActive, m.localMousePauses);
    s += std::format(L"EmergencyLock: {} shortcut={}\r\n", m.inputLockedByHost ? L"ON" : L"OFF", m.hotkeyConflict ? L"in-use-by-another-app" : L"Ctrl+Shift+F12");
    return s;
}

void HostShell::ShowToast(std::wstring text, bool error, std::int64_t nowUs) {
    toast_ = std::move(text);
    toastError_ = error;
    toastUntilUs_ = nowUs + 6'000'000;
}

float HostShell::PageHeader(ui::Ui& ui, const Rect& r, std::wstring_view title, std::wstring_view subtitle) {
    ui.Heading({r.x, r.y, r.w, 36}, title, tk::kTextHeadline);
    float y = r.y + 38;
    if (!subtitle.empty()) {
        ui.Label({r.x, y, r.w, 22}, subtitle, T(tk::kTextBody), ui.P().textMuted);
        y += 24;
    }
    return y + tk::kSpace5;
}

void HostShell::Draw(ui::Ui& ui, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const ui::Size vp = ui.Viewport();
    const std::int64_t now = ui.NowUs();
    if (!m.lastError.empty()) ShowToast(m.lastError, true, now);

    c.FillRoundVertical({0, 0, vp.w, std::min(vp.h, 360.0f)}, 0, p.bgGradientTop, p.bg);
    const bool collapsed = vp.w < tk::kSidebarAutoCollapseBelow || appearance_.sidebarCollapsed;
    const float sw = collapsed ? tk::kSidebarCollapsed : tk::kSidebarExpanded;
    DrawSidebar(ui, {0, 0, sw, vp.h}, m, collapsed);
    const float pad = vp.w - sw < tk::kCompactBelow ? tk::kPagePaddingCompact : tk::kPagePadding;
    const float cw = std::min(vp.w - sw - 2 * pad, tk::kMaxContentWidth);
    const Rect content{sw + pad, 0, std::max(200.0f, cw), vp.h};
    switch (page_) {
        case HostPage::Dashboard: DrawDashboard(ui, content, m, out); break;
        case HostPage::Library: DrawLibrary(ui, content, m, out); break;
        case HostPage::Devices: DrawDevices(ui, content, m, out); break;
        case HostPage::Settings: DrawSettings(ui, content, m, out); break;
    }
    if (editor_) DrawEditor(ui, m, out);
    else if (steamOpen_) DrawSteamImport(ui, m, out);
    else if (confirm_) DrawConfirm(ui, out);

    if (!toast_.empty() && now < toastUntilUs_) {
        const float w = std::min(vp.w - 32, 440.0f);
        const float h = c.Measure(toast_, T(tk::kTextSmall), w - 80, true).h + 28;
        const Rect r{vp.w - w - 16, vp.h - h - 16, w, h};
        c.FillRound(r.Offset(0, 2), tk::kRadiusMd, Color{0, 0, 0, 0.25f});
        c.FillRound(r, tk::kRadiusMd, p.surfaceRaised);
        c.StrokeRound(r, tk::kRadiusMd, toastError_ ? p.danger.WithAlpha(0.6f) : p.borderStrong);
        c.DrawIcon(toastError_ ? Icon::Alert : Icon::Check, {r.x + 14, r.y + 14, 18, 18}, toastError_ ? p.danger : p.success);
        ui.Label({r.x + 42, r.y + 12, r.w - 80, r.h - 24}, toast_, T(tk::kTextSmall), p.text, {HAlign::Left, VAlign::Top, true, false});
        if (ui.IconButton("toast-close", {r.Right() - 34, r.y + 8, 26, 26}, Icon::Close, L(L"Dismiss", L"Dispensar"))) toastUntilUs_ = 0;
        ui.RequestRedrawIn(static_cast<int>(std::min<std::int64_t>((toastUntilUs_ - now) / 1000 + 1, 6000)));
    }
    if (copiedUntilUs_ > now) ui.RequestRedrawIn(static_cast<int>((copiedUntilUs_ - now) / 1000 + 1));
}

void HostShell::DrawSidebar(ui::Ui& ui, const Rect& r, const HostModel& m, bool collapsed) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    c.FillRect(r, p.sidebar);
    c.FillRect({r.Right() - 1, r.y, 1, r.h}, p.border);
    float y = 18;
    c.DrawLogo({collapsed ? r.x + 18 : r.x + 20, y, 32, 32}, p.accent, p.text);
    if (!collapsed) {
        ui.Label({r.x + 62, y - 1, r.w - 70, 20}, L"OrbitStream", T(tk::kTextSubtitle, Weight::Semibold, Font::Display), p.text);
        ui.Label({r.x + 62, y + 18, r.w - 70, 16}, L"Host", T(tk::kTextCaption), p.textMuted);
    }
    y += 56;
    struct Nav {
        HostPage page;
        Icon icon;
        const wchar_t* en;
        const wchar_t* pt;
    };
    static constexpr Nav kNav[] = {
        {HostPage::Dashboard, Icon::Activity, L"Dashboard", L"Painel"},
        {HostPage::Library, Icon::Library, L"Library", L"Biblioteca"},
        {HostPage::Devices, Icon::Shield, L"Devices & pairing", L"Dispositivos"},
        {HostPage::Settings, Icon::Settings, L"Settings", L"Configurações"},
    };
    for (const auto& n : kNav) {
        ui.PushId(static_cast<std::uint64_t>(n.page) + 1);
        if (ui.NavItem("nav", {r.x + 10, y, r.w - 20, 40}, n.icon, L(n.en, n.pt), page_ == n.page, collapsed)) page_ = n.page;
        ui.PopId();
        y += 44;
    }
    float by = r.Bottom() - (collapsed ? 112 : 132);
    ui.Divider(r.x + 12, r.Right() - 12, by);
    by += 14;
    Color dot = p.textFaint;
    std::wstring status = L(L"Stopped", L"Parado");
    switch (m.phase) {
        case ServerPhase::Listening: dot = p.success; status = L(L"Ready", L"Pronto"); break;
        case ServerPhase::Handshaking: dot = p.warning; status = L(L"Client connecting", L"Cliente conectando"); break;
        case ServerPhase::Streaming:
            dot = p.accent;
            status = m.gameState == net::GameSessionState::Playing ? L(L"Streaming", L"Transmitindo") : L(L"Client connected", L"Cliente conectado");
            break;
        default: break;
    }
    if (collapsed) {
        ui.StatusDot({r.x + r.w * 0.5f, by + 8}, dot);
    } else {
        ui.StatusDot({r.x + 24, by + 9}, dot);
        ui.Label({r.x + 38, by, r.w - 46, 18}, status, T(tk::kTextSmall, Weight::Semibold), p.text);
        if (m.phase != ServerPhase::Stopped) {
            ui.Label({r.x + 38, by + 18, r.w - 46, 18}, std::format(L"{}:{}", W(m.config.allowLan ? "LAN" : "127.0.0.1"), m.config.port),
                     T(tk::kTextCaption), p.textMuted);
        }
        ui.Label({r.x + 20, r.Bottom() - 64, r.w - 28, 16}, std::format(L"v{}", W(kVersionString)), T(tk::kTextCaption), p.textFaint);
    }
    const Rect toggle{collapsed ? r.x + 16 : r.Right() - 46, r.Bottom() - 44, 36, 32};
    if (ui.Viewport().w >= tk::kSidebarAutoCollapseBelow &&
        ui.IconButton("sidebar-toggle", toggle, collapsed ? Icon::ChevronRight : Icon::ChevronLeft,
                      collapsed ? L(L"Expand sidebar", L"Expandir menu lateral") : L(L"Collapse sidebar", L"Recolher menu lateral"))) {
        appearance_.sidebarCollapsed = !appearance_.sidebarCollapsed;
    }
}

// ---- dashboard -----------------------------------------------------------------------------

std::wstring HotkeyConflictText(const HostModel& m) {
    if (!m.hotkeyConflict) return {};
    return L(L"Ctrl+Shift+F12 is in use by another app — use the button below", L"Atalho Ctrl+Shift+F12 em uso por outro app — use o botão abaixo");
}

float HostShell::DrawInputCard(ui::Ui& ui, const Rect& r, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    InputText it = DescribeInput(m);
    if (m.inputLockedByHost) {
        it.ok = false;
        it.title = L(L"Locked by Host", L"Bloqueado pelo Host");
        it.detail = std::format(L"{} (Ctrl+Shift+F12)",
                                L(L"Remote keyboard, mouse and controllers are blocked while video and audio continue.",
                                  L"Teclado, mouse e controles remotos estão bloqueados enquanto vídeo e áudio continuam."));
    }
    const float detailH = ui.Draw().Measure(it.detail, T(tk::kTextSmall), r.w - 40, true).h;
    const bool counters = m.inputDiag && (m.inputDiag->received > 0 || m.inputDiag->rejectedLocked > 0);
    const TextStyle countersStyle = T(tk::kTextCaption, Weight::Regular, Font::Mono);
    std::wstring countersText;
    if (counters) {
        const auto& d = *m.inputDiag;
        countersText = std::format(L"{} {} · {} {} · {} {} · {} {} · {} {}",
                                   L(L"accepted", L"aceitos"), d.accepted,
                                   L(L"blocked (lock)", L"bloqueados (trava)"), d.rejectedLocked,
                                   L(L"paused (local mouse)", L"pausados (mouse local)"), d.rejectedLocalPriority,
                                   L(L"held (focus)", L"retidos (foco)"), d.rejectedFocus,
                                   L(L"refused (OS)", L"recusados (SO)"), d.injectFailures);
    }
    const float countersH = counters ? ui.Draw().Measure(countersText, countersStyle, r.w - 40, true).h : 0;
    const bool showFocusBtn = !m.inputLockedByHost && m.inputAllowed && m.inputDiag &&
                              m.inputDiag->state == net::InputState::WaitingForFocus;
    const std::wstring conflict = HotkeyConflictText(m);
    const std::wstring pads = std::format(L"{}: {}", L(L"Virtual controller", L"Controle virtual"), HostGamepadStatusText(m, false));
    const float padsH = ui.Draw().Measure(pads, T(tk::kTextCaption), r.w - 40, true).h;
    const float conflictH = conflict.empty() ? 0 : ui.Draw().Measure(conflict, T(tk::kTextCaption), r.w - 40, true).h + 8;
    const Rect box{r.x, r.y, r.w, 136 + padsH + conflictH + detailH + (counters ? countersH + 10 : 0.0f) + (showFocusBtn ? 40.0f : 0.0f) + 38.0f};  // R6.0: +controller line
    ui.Panel(box);
    ui.Draw().DrawIcon(Icon::Keyboard, {box.x + 20, box.y + 18, 20, 20}, p.accent);
    ui.Label({box.x + 50, box.y + 16, box.w - 130, 24}, L(L"Keyboard and mouse", L"Teclado e mouse"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    bool allow = m.inputAllowed;
    if (ui.Toggle("input-allow", {box.Right() - 64, box.y + 12, 44, tk::kControlH},
                  L(L"Allow keyboard and mouse for this session", L"Permitir teclado e mouse nesta sessão"), allow)) {
        out.allowInput = allow;
    }
    const Color sc = m.inputLockedByHost ? p.danger : (!m.inputAllowed ? p.textMuted : it.ok ? p.success : p.warning);
    ui.StatusDot({box.x + 26, box.y + 58}, sc);
    ui.Label({box.x + 40, box.y + 48, box.w - 60, 20}, it.title, T(tk::kTextBody, Weight::Semibold), p.text);
    ui.Label({box.x + 20, box.y + 72, box.w - 40, detailH + 4}, it.detail, T(tk::kTextSmall), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    float y = box.y + 80 + detailH;
    if (counters) {
        ui.Label({box.x + 20, y, box.w - 40, countersH + 2}, countersText, countersStyle, p.textMuted, {HAlign::Left, VAlign::Top, true, false});
        y += countersH + 10;
    }
    // R6.0: virtual controller backend (ViGEmBus).
    ui.Label({box.x + 20, y, box.w - 40, padsH + 2}, pads, T(tk::kTextCaption), m.gamepadBackendReady ? p.textMuted : p.textFaint,
             {HAlign::Left, VAlign::Top, true, false});
    y += padsH + 8;
    if (!conflict.empty()) {  // R9.1
        ui.Label({box.x + 20, y, box.w - 40, conflictH - 4}, conflict, T(tk::kTextCaption), p.warning, {HAlign::Left, VAlign::Top, true, false});
        y += conflictH;
    }
    // Prominent Host-controlled remote input lock button (always accessible, persists across reconnects).
    const std::wstring lockLabel = m.inputLockedByHost
                                       ? L(L"Unlock remote input", L"Liberar controle remoto")
                                       : L(L"Lock remote input", L"Bloquear controle remoto");
    if (ui.Button("input-lock", {box.x + 20, y, std::min(box.w - 40, 280.0f), tk::kControlSmallH}, lockLabel,
                  m.inputLockedByHost ? ui::ButtonKind::Primary : ui::ButtonKind::Secondary, Icon::Lock)) {
        out.lockInput = !m.inputLockedByHost;
    }
    y += tk::kControlSmallH + 8;
    if (showFocusBtn) {
        if (ui.Button("input-focus-game", {box.x + 20, y, std::min(box.w - 40, 280.0f), tk::kControlSmallH},
                      L(L"Bring game to front", L"Trazer jogo para frente"), ui::ButtonKind::Ghost, Icon::Monitor)) {
            out.focusGameWindow = true;
        }
        y += tk::kControlSmallH + 8;
    }
    if (ui.Button("input-emergency", {box.x + 20, y, std::min(box.w - 40, 280.0f), tk::kControlSmallH},
                  L(L"Emergency stop input", L"Parar entrada (emergência)"), ui::ButtonKind::Danger, Icon::Stop, m.inputAllowed)) {
        out.emergencyStop = true;
    }
    return box.Bottom();
}

float HostShell::DrawPairingBlock(ui::Ui& ui, float x, float y, float w, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const std::int64_t now = ui.NowUs();
    const bool running = m.phase != ServerPhase::Stopped;
    // A new code (button, network change) invalidates whatever was copied before.
    if (m.codeGeneration != seenCodeGeneration_) {
        if (seenCodeGeneration_ != 0) codeNoticeUntilUs_ = now + 8'000'000;
        seenCodeGeneration_ = m.codeGeneration;
        if (copiedWhat_ == "code") copiedUntilUs_ = 0;
    }
    auto copied = [&](std::string_view what) { return copiedWhat_ == what && copiedUntilUs_ > now; };
    auto copy = [&](std::string_view what, std::wstring_view text) {
        if (ui.setClipboard) ui.setClipboard(text);
        copiedWhat_ = what;
        copiedUntilUs_ = now + 1'500'000;
    };
    float py = y;
    ui.Label({x, py, w, 20}, L(L"1. Invitation (paste it in the Client)", L"1. Convite (cole no Cliente)"), T(tk::kTextSmall, Weight::Semibold), p.text);
    py += 22;
    if (m.config.allowLan) {
        // Which network the other computer uses: the invitation AND the listening socket use this address.
        static std::vector<std::wstring> addrs;
        addrs.clear();
        for (const auto& a : m.lanAddresses) {
            addrs.push_back(std::format(L"{} · {} ({})", W(a.address), a.adapterName,
                                        IsRadminAdapter(a) ? std::wstring(L"Radmin VPN") : std::wstring(AdapterKindName(a.kind, PT()))));
        }
        int sel = m.lanAddresses.empty() ? -1 : std::clamp(selectedAddress_, -1, static_cast<int>(addrs.size()) - 1);
        if (ui.Select("addr", {x, py, w - 46, tk::kControlH}, addrs, sel, L(L"Network address used by the other computer", L"Endereço de rede usado pelo outro computador"))) {
            selectedAddress_ = sel;
            out.settingsChanged = true;
        }
        if (ui.IconButton("addr-refresh", {x + w - 40, py + 2, 36, 36}, Icon::Refresh, L(L"Refresh network addresses", L"Atualizar endereços de rede"),
                          ui::ButtonKind::Ghost)) {
            out.refreshAddresses = true;
        }
        py += tk::kControlH + 6;
        if (!m.selectedAvailable && !m.selectedAddress.empty()) {
            ui.Label({x, py, w, 18},
                     std::format(L"{} {} {}", L(L"The saved address", L"O endereço salvo"), W(m.selectedAddress),
                                 L(L"is not active now (VPN off?). Choose one above.", L"não está ativo agora (VPN desligada?). Escolha um acima.")),
                     T(tk::kTextCaption), p.warning);
        } else if (m.lanAddresses.empty()) {
            ui.Label({x, py, w, 18}, L(L"No network address found. Connect to a network or VPN, then refresh.",
                                       L"Nenhum endereço de rede encontrado. Conecte-se a uma rede ou VPN e atualize."),
                     T(tk::kTextCaption), p.warning);
        } else {
            ui.Label({x, py, w, 18},
                     L(L"Different networks? Install a private VPN such as Radmin VPN on both PCs and choose its address here.",
                       L"Redes diferentes? Use uma VPN privada como o Radmin VPN nos dois PCs e escolha o endereço dela aqui."),
                     T(tk::kTextCaption), p.textMuted);
        }
        py += 24;
    }
    std::wstring inv = W(m.invitation);
    ui::FieldOptions ro;
    ro.readOnly = true;
    ro.mono = true;
    ui.TextField("inv", {x, py, w - 130, tk::kControlH}, inv, running ? L"orbit://…" : L(L"Start hosting first", L"Inicie a transmissão primeiro"),
                 L(L"Invitation", L"Convite"), ro);
    if (ui.Button("inv-copy", {x + w - 120, py, 120, tk::kControlH}, copied("inv") ? L(L"Copied", L"Copiado") : L(L"Copy", L"Copiar"),
                  ui::ButtonKind::Secondary, copied("inv") ? Icon::Check : Icon::Copy, !inv.empty() && running)) {
        copy("inv", inv);
    }
    py += tk::kControlH + 18;
    ui.Label({x, py, w, 20}, L(L"2. Pairing code (first connection only)", L"2. Código de pareamento (só na primeira conexão)"),
             T(tk::kTextSmall, Weight::Semibold), p.text);
    py += 26;
    // The code stays hidden until "Show" so it never appears in screenshots or screen shares by accident.
    // When shown it is drawn in full (24 characters in six groups): the font shrinks to fit, it is never cut with "…".
    const std::wstring code = !running ? std::wstring(L"—") : revealCode_ ? W(m.code) : std::wstring(L"•••• – •••• – •••• – •••• – •••• – ••••");
    c.FillRound({x, py, w, 56}, tk::kRadiusMd, p.field);
    const float codeW = w - 32 - 130;
    float size = tk::kTextTitle;
    for (float s : {tk::kTextTitle, tk::kTextSubtitle, tk::kTextBody, tk::kTextSmall, tk::kTextCaption}) {
        size = s;
        if (c.Measure(code, T(s, Weight::Semibold, Font::Mono)).w <= codeW) break;
    }
    ui.Label({x + 16, py, codeW, 56}, code, T(size, Weight::Semibold, Font::Mono), running ? p.text : p.textFaint,
             {HAlign::Left, VAlign::Center, false, false});
    if (ui.IconButton("code-reveal", {x + w - 122, py + 10, 36, 36}, revealCode_ ? Icon::Lock : Icon::Eye,
                      revealCode_ ? L(L"Hide code", L"Ocultar código") : L(L"Show code", L"Mostrar código"), ui::ButtonKind::Ghost, running)) {
        revealCode_ = !revealCode_;
    }
    if (ui.IconButton("code-copy", {x + w - 82, py + 10, 36, 36}, copied("code") ? Icon::Check : Icon::Copy, L(L"Copy code", L"Copiar código"),
                      ui::ButtonKind::Ghost, running)) {
        copy("code", W(m.code));  // the complete current code, read from the model this frame
    }
    if (ui.IconButton("code-new", {x + w - 42, py + 10, 36, 36}, Icon::Refresh, L(L"New code", L"Novo código"), ui::ButtonKind::Ghost, running)) {
        out.newCode = true;
    }
    py += 64;
    if (running && codeNoticeUntilUs_ > now) {
        ui.Label({x, py, w, 18},
                 L(L"New code created — the previous one no longer works. Copy it again.",
                   L"Novo código gerado — o anterior deixou de valer. Copie de novo."),
                 T(tk::kTextCaption, Weight::Semibold), p.warning);
    } else if (running && m.codeSecondsLeft >= 0) {
        const float t = m.codeLifetimeSeconds > 0 ? std::clamp(static_cast<float>(m.codeSecondsLeft) / m.codeLifetimeSeconds, 0.0f, 1.0f) : 1.0f;
        ui.ProgressBar({x, py, w, 4}, t, m.codeSecondsLeft < 60 ? p.warning : p.accent);
        ui.Label({x, py + 8, w, 18},
                 m.codeSecondsLeft == 0 ? L(L"Expired — create a new code.", L"Expirado — gere um novo código.")
                                        : std::format(L"{} {} · {}", L(L"Expires in", L"Expira em"), Duration(m.codeSecondsLeft),
                                                      L(L"24 characters, e.g. XXXX-XXXX-XXXX-XXXX-XXXX-XXXX", L"24 caracteres, ex.: XXXX-XXXX-XXXX-XXXX-XXXX-XXXX")),
                 T(tk::kTextCaption), m.codeSecondsLeft < 60 ? p.warning : p.textMuted);
    } else {
        ui.Label({x, py + 4, w, 18},
                 running ? L(L"Valid while hosting runs.", L"Válido enquanto a transmissão estiver ativa.")
                         : L(L"Start hosting to get a code.", L"Inicie a transmissão para obter um código."),
                 T(tk::kTextCaption), p.textMuted);
    }
    return py + 28;
}

float HostShell::DrawConnectionCard(ui::Ui& ui, const Rect& r, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const bool running = m.phase != ServerPhase::Stopped;
    const bool streaming = m.phase == ServerPhase::Streaming;
    const float infoH = 4 * 34.0f;
    const Rect box{r.x, r.y, r.w, 24 + 32 + 16 + tk::kControlLargeH + 20 + infoH + 16 + PairingBlockHeight(m) + 12 + 30 + 16};
    c.FillRoundVertical(box, tk::kRadiusXl, p.accent.WithAlpha(running ? 0.16f : 0.06f).Mix(p.surface, 0.5f), p.surface);
    c.StrokeRound(box, tk::kRadiusXl, p.border);
    const float x = box.x + 24, w = box.w - 48;
    float y = box.y + 22;

    // Title + status.
    c.DrawIcon(Icon::Link, {x, y + 4, 20, 20}, p.accent);
    ui.Label({x + 30, y, w - 200, 28}, L(L"Connect another computer", L"Conectar outro computador"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    const Color sc = streaming ? p.success : running ? p.accent : p.textMuted;
    const std::wstring st = streaming ? L(L"Streaming", L"Transmitindo") : running ? L(L"Waiting for a device", L"Aguardando dispositivo") : L(L"Stopped", L"Parado");
    const float bw = ui.BadgeWidth(st);
    ui.Badge(box.Right() - 24 - bw, y + 2, st, sc, sc.WithAlpha(0.14f));
    y += 32 + 16;

    // Start / stop (+ disconnect while a client is connected).
    if (!running) {
        if (ui.Button("start", {x, y, std::min(w, 220.0f), tk::kControlLargeH}, L(L"Start hosting", L"Iniciar transmissão"), ui::ButtonKind::Primary, Icon::Power)) {
            out.start = true;
        }
    } else {
        if (ui.Button("stop", {x, y, std::min(w, 220.0f), tk::kControlLargeH}, L(L"Stop hosting", L"Parar transmissão"), ui::ButtonKind::Secondary, Icon::Power)) {
            out.stop = true;
        }
        if (streaming && w >= 460 &&
            ui.Button("disconnect", {x + 232, y, std::min(w - 232, 220.0f), tk::kControlLargeH}, L(L"Disconnect client", L"Desconectar cliente"),
                      ui::ButtonKind::Ghost, Icon::Disconnect)) {
            out.disconnect = true;
        }
    }
    y += tk::kControlLargeH + 20;

    // Address, port, network access and security, one row each.
    const float kw = std::min(150.0f, w * 0.34f), vx = x + kw, vw = w - kw;
    auto key = [&](float ry, std::wstring_view k) { ui.Label({x, ry, kw - 8, tk::kControlH}, k, T(tk::kTextSmall), p.textMuted); };
    // The address actually bound while hosting; otherwise the one that will be used.
    std::string addr = m.config.allowLan ? m.selectedAddress : std::string("127.0.0.1");
    if (!m.listeningOn.empty()) addr = m.listeningOn.substr(0, m.listeningOn.rfind(':'));
    std::wstring adapter;
    for (const auto& a : m.lanAddresses) {
        if (a.address == addr) adapter = IsRadminAdapter(a) ? std::wstring(L"Radmin VPN") : a.adapterName;
    }
    key(y, L(L"Address", L"Endereço"));
    ui.Label({vx, y, vw, tk::kControlH},
             m.config.allowLan ? (addr.empty() ? std::wstring(L"—") : adapter.empty() ? W(addr) : std::format(L"{} · {}", W(addr), adapter)) : std::format(L"127.0.0.1 · {}", L(L"this PC only", L"somente este PC")),
             T(tk::kTextBody, Weight::Semibold, Font::Mono), p.text);
    y += 34;
    key(y, L(L"Port", L"Porta"));
    ui.Label({vx, y, vw, tk::kControlH}, std::to_wstring(m.config.port), T(tk::kTextBody, Weight::Semibold, Font::Mono), p.text);
    y += 34;
    key(y, L(L"Network", L"Rede"));
    {
        bool lan = draft_.allowLan;
        const bool canChange = !streaming;
        if (ui.Toggle("dash-lan", {vx, y, std::min(vw, 340.0f), tk::kControlH},
                      L(L"Allow devices on my network", L"Permitir dispositivos da minha rede"), lan, canChange)) {
            draft_.allowLan = lan;
            if (lan) draft_.useTls = true;
            out.settingsChanged = true;
            out.restartHosting = running;  // the listening socket must be re-bound
        }
    }
    y += 34;
    key(y, L(L"Security", L"Segurança"));
    {
        const bool tls = m.config.useTls;
        c.DrawIcon(Icon::Lock, {vx, y + 9, 16, 16}, tls ? p.success : p.warning);
        const std::wstring fp = m.fingerprintHex.size() >= 8
                                    ? std::format(L"{}…{}", W(m.fingerprintHex.substr(0, 4)), W(m.fingerprintHex.substr(m.fingerprintHex.size() - 4)))
                                    : std::wstring(L"—");
        ui.Label({vx + 24, y, vw - 24, tk::kControlH},
                 tls ? std::format(L"{} · {} {}", L(L"TLS encryption on", L"Criptografia TLS ativa"), L(L"identity", L"identidade"), fp)
                     : L(L"Unencrypted (this PC only)", L"Sem criptografia (somente este PC)"),
                 T(tk::kTextSmall, Weight::Semibold), tls ? p.text : p.warning);
    }
    y += 34 + 16;

    y = DrawPairingBlock(ui, x, y, w, m, out) + 12;

    // Connected device.
    ui.StatusDot({x + 5, y + 10}, streaming ? p.success : p.textFaint);
    ui.Label({x + 18, y, w - 18, 22},
             streaming ? std::format(L"{}: {} ({})", L(L"Connected", L"Conectado"), m.clientName, m.clientPeer)
                       : std::format(L"{} · {} {}", L(L"No device connected", L"Nenhum dispositivo conectado"), m.devices.size(),
                                     L(L"paired", L"pareado(s)")),
             T(tk::kTextSmall), streaming ? p.text : p.textMuted);
    return box.Bottom();
}

void HostShell::DrawDashboard(ui::Ui& ui, const Rect& r, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("dash", view);
    float y = tk::kSpace8 - off;
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Dashboard", L"Painel"),
                   L(L"Only the selected game is streamed — never the desktop or other windows.",
                     L"Somente o jogo selecionado é transmitido — nunca a área de trabalho ou outras janelas."));

    // Connection first: everything needed to connect another computer, with keyboard/mouse
    // authorisation right next to it (stacked when the window is narrow).
    const float gap = tk::kSpace4;
    const bool side = r.w >= 900;
    const float connW = side ? (r.w - gap) * 0.58f : r.w;
    const float connBottom = DrawConnectionCard(ui, {r.x, y, connW, 0}, m, out);
    const float inputBottom = DrawInputCard(ui, {side ? r.x + connW + gap : r.x, side ? y : connBottom + gap, side ? r.w - connW - gap : r.w, 0}, m, out);
    y = std::max(connBottom, inputBottom) + tk::kSpace6;
    if (m.phase == ServerPhase::Streaming && InGame(m.gameState)) {
        if (ui.Button("stopgame", {r.x, y, 180, tk::kControlH}, L(L"Stop game", L"Parar jogo"), ui::ButtonKind::Ghost, Icon::Stop)) {
            out.stopGame = true;
        }
        const std::wstring sLockLabel = m.inputLockedByHost
                                            ? L(L"Unlock remote input", L"Liberar controle remoto")
                                            : L(L"Lock remote input", L"Bloquear controle remoto");
        if (ui.Button("session-lock-input", {r.x + 192, y, std::min(250.0f, r.w - 192), tk::kControlH}, sLockLabel,
                      m.inputLockedByHost ? ui::ButtonKind::Primary : ui::ButtonKind::Secondary, Icon::Lock)) {
            out.lockInput = !m.inputLockedByHost;
        }
        y += tk::kControlH + tk::kSpace4;
    }

    // Live statistics tiles.
    struct Tile {
        Icon icon;
        std::wstring label, value, sub;
    };
    const bool live = m.phase == ServerPhase::Streaming && m.gameState == net::GameSessionState::Playing;
    auto dash = [&](bool ok, std::wstring v) { return ok ? v : std::wstring(L"—"); };
    std::vector<Tile> tiles = {
        {Icon::Monitor, L(L"Resolution", L"Resolução"), dash(live && m.streamW, std::format(L"{}×{}", m.streamW, m.streamH)),
         m.sourceW ? std::format(L"{} {}×{}", L(L"window", L"janela"), m.sourceW, m.sourceH) : L(L"stream", L"transmissão")},
        {Icon::Activity, L(L"Frame rate", L"Quadros/s"), dash(live, std::format(L"{:.0f} FPS", m.encodedFps)),
         std::format(L"{} {} FPS", L(L"target", L"alvo"), m.streamFps ? m.streamFps : m.config.video.fps)},
        {Icon::Wifi, L(L"Bitrate", L"Taxa de bits"), dash(live, std::format(L"{:.1f} Mbps", m.sentKbps / 1000.0)),
         std::format(L"{} {} Mbps", L(L"max", L"máx."), m.config.video.bitrateKbps / 1000)},
        {Icon::Clock, L(L"Latency", L"Latência"), dash(live, std::format(L"{:.1f} ms", m.hostLatencyMs)),
         live ? std::format(L"RTT {:.1f} ms", m.rttMs) : L(L"capture → encoded", L"captura → codificado")},
        {Icon::Cpu, L(L"Host CPU", L"CPU do host"), std::format(L"{:.1f}%", m.cpuPercent), std::format(L"{:.0f} MiB", m.workingSetMiB)},
        {Icon::Gamepad, L(L"GPU encoder", L"Codificador GPU"),
         m.gpuCountersAvailable ? std::format(L"{:.0f}%", m.gpuEncodePercent) : std::wstring(L"—"),
         m.gpuCountersAvailable ? std::format(L"3D {:.0f}%", m.gpu3dPercent) : L(L"counters unavailable", L"contadores indisponíveis")},
        {Icon::Eye, L(L"Client", L"Cliente"), dash(live && m.clientFps > 0, std::format(L"{:.0f} FPS", m.clientFps)),
         live ? std::format(L"{} {:.1f} ms", L(L"decode", L"decodificação"), m.clientDecodeMs) : L(L"not streaming", L"sem transmissão")},
        {Icon::Alert, L(L"Dropped frames", L"Quadros perdidos"), dash(live, std::to_wstring(m.framesDropped + m.clientDropped)),
         std::format(L"{} {}", m.framesSent, L(L"sent", L"enviados"))},
    };
    const int cols = r.w >= 900 ? 4 : r.w >= 520 ? 2 : 1;
    const float tw = (r.w - gap * (cols - 1)) / cols, th = 96;
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        const Rect t{r.x + (i % cols) * (tw + gap), y + (i / cols) * (th + gap), tw, th};
        ui.Panel(t);
        c.DrawIcon(tiles[i].icon, {t.x + 18, t.y + 18, 16, 16}, p.textMuted);
        ui.Label({t.x + 42, t.y + 15, t.w - 54, 20}, tiles[i].label, T(tk::kTextSmall), p.textMuted);
        ui.Label({t.x + 18, t.y + 40, t.w - 30, 30}, tiles[i].value, T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
        ui.Label({t.x + 18, t.y + 70, t.w - 30, 18}, tiles[i].sub, T(tk::kTextCaption), p.textFaint);
    }
    y += ((tiles.size() + cols - 1) / cols) * (th + gap) + tk::kSpace3;

    // System summary.
    const Rect sys{r.x, y, std::min(r.w, 640.0f), 232};
    ui.Panel(sys);
    c.DrawIcon(Icon::Cpu, {sys.x + 20, sys.y + 18, 20, 20}, p.accent);
    ui.Label({sys.x + 50, sys.y + 16, sys.w - 70, 24}, L(L"This host", L"Este host"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    const std::pair<std::wstring, std::wstring> rows[] = {
        {L(L"Graphics", L"Placa de vídeo"), m.gpuName.empty() ? L"—" : m.gpuName},
        {L(L"Encoder", L"Codificador"), m.encoderName},
        {L(L"Display", L"Monitor"), m.displays.empty() ? L"—"
                                                       : std::format(L"{}×{}", m.displays[std::min<std::size_t>(m.config.displayIndex, m.displays.size() - 1)].width,
                                                                     m.displays[std::min<std::size_t>(m.config.displayIndex, m.displays.size() - 1)].height)},
        {L(L"Games", L"Jogos"), std::format(L"{} ({} {})", m.games.size(),
                                            std::count_if(m.games.begin(), m.games.end(), [](const auto& g) { return g.enabled; }),
                                            L(L"available", L"disponíveis"))},
        {L(L"Paired devices", L"Dispositivos pareados"), std::to_wstring(m.devices.size())},
        {L(L"Failed sign-ins", L"Falhas de autenticação"), std::to_wstring(m.authFailures)},
    };
    float ry = sys.y + 52;
    for (const auto& [k, v] : rows) {
        ui.Label({sys.x + 20, ry, sys.w * 0.42f, 20}, k, T(tk::kTextSmall), p.textMuted);
        ui.Label({sys.x + 20 + sys.w * 0.42f, ry, sys.w * 0.58f - 40, 20}, v, T(tk::kTextSmall, Weight::Semibold), p.text);
        ry += 28;
    }
    const float bottom = sys.Bottom();
    ui.EndScroll(bottom + tk::kSpace8 + off);
    // Live numbers refresh with the host's 1 Hz model updates; nothing animates here.
}

// ---- library -------------------------------------------------------------------------------

void HostShell::DrawLibrary(ui::Ui& ui, const Rect& r, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("lib", view);
    float y = tk::kSpace8 - off;
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Library", L"Biblioteca"),
                   L(L"Games your devices may start. Paths and launch options stay on this PC.",
                     L"Jogos que seus dispositivos podem iniciar. Caminhos e opções de inicialização ficam neste PC."));
    const float searchW = std::min(320.0f, r.w - 380);
    float x = r.x;
    if (searchW >= 160) {
        ui::FieldOptions fo;
        fo.leadingIcon = Icon::Search;
        ui.TextField("lib-search", {x, y, searchW, tk::kControlH}, libraryFilter_, L(L"Search", L"Buscar"), L(L"Search games", L"Buscar jogos"), fo);
        x += searchW + tk::kSpace3;
    }
    if (ui.Button("add-game", {x, y, 150, tk::kControlH}, L(L"Add game", L"Adicionar jogo"), ui::ButtonKind::Primary, Icon::Plus)) {
        out.browse = BrowseTarget::NewGame;
    }
    x += 162;
    if (ui.Button("steam-import", {x, y, 190, tk::kControlH}, L(L"Import from Steam", L"Importar da Steam"), ui::ButtonKind::Secondary,
                  Icon::Download)) {
        steamOpen_ = true;
        out.scanSteam = true;
    }
    y += tk::kControlH + tk::kSpace5;

    auto matches = [&](const HostGameView& g) {
        if (libraryFilter_.empty()) return true;
        std::wstring a = g.title, b = libraryFilter_;
        for (auto& ch : a) ch = static_cast<wchar_t>(std::towlower(ch));
        for (auto& ch : b) ch = static_cast<wchar_t>(std::towlower(ch));
        return a.find(b) != std::wstring::npos;
    };
    std::vector<const HostGameView*> list;
    for (const auto& g : m.games) {
        if (matches(g)) list.push_back(&g);
    }
    if (m.games.empty()) {
        const Rect box{r.x, y + 20, r.w, 160};
        c.FillCircle({box.Center().x, box.y + 30}, 28, p.accentSoft);
        c.DrawIcon(Icon::Library, {box.Center().x - 14, box.y + 16, 28, 28}, p.accent);
        ui.Label({box.x, box.y + 70, box.w, 26}, L(L"No games yet", L"Nenhum jogo ainda"), T(tk::kTextSubtitle, Weight::Semibold), p.text, {HAlign::Center});
        ui.Label({box.x, box.y + 98, box.w, 40},
                 L(L"Add a game executable or import one of your installed Steam games.",
                   L"Adicione o executável de um jogo ou importe um dos seus jogos Steam instalados."),
                 T(tk::kTextSmall), p.textMuted, {HAlign::Center, VAlign::Top, true, false});
        y = box.Bottom();
    }
    const float rowH = 84, thumbW = std::floor((rowH - 20) * tk::kCoverAspect);
    for (const auto* g : list) {
        const Rect row{r.x, y, r.w, rowH};
        if (row.Bottom() >= 0 && row.y <= ui.Viewport().h) {
            ui.PushId(g->id);
            ui.Panel(row, tk::kRadiusLg);
            const Rect thumb{row.x + 10, row.y + 10, thumbW, rowH - 20};
            if (g->cover) c.Image(g->cover, thumb, tk::kRadiusMd);
            else ui.Placeholder(thumb, g->title, tk::kRadiusMd);
            if (!g->enabled) c.FillRound(thumb, tk::kRadiusMd, p.bg.WithAlpha(0.55f));
            const float tx = thumb.Right() + 16;
            const float actionsW = r.w >= 760 ? 400.0f : 180.0f;
            ui.Label({tx, row.y + 16, row.w - (tx - row.x) - actionsW, 22}, g->title, T(tk::kTextBody, Weight::Semibold), g->enabled ? p.text : p.textMuted);
            float bxx = tx;
            const float by2 = row.y + 46;
            if (!g->enabled) bxx += ui.Badge(bxx, by2, L(L"Hidden from clients", L"Oculto dos clientes"), p.textMuted, p.surfaceHover, Icon::Eye) + 6;
            if (g->steamAppId) bxx += ui.Badge(bxx, by2, std::format(L"Steam {}", g->steamAppId), p.info, p.info.WithAlpha(0.14f)) + 6;
            if (g->exeMissing) bxx += ui.Badge(bxx, by2, L(L"Executable not found", L"Executável não encontrado"), p.danger, p.danger.WithAlpha(0.14f), Icon::Alert) + 6;
            else if (r.w >= 900) ui.Label({bxx, by2, 220, 24}, g->exeName, T(tk::kTextCaption), p.textFaint);
            float ax = row.Right() - 16;
            auto act = [&](std::string_view id, Icon icon, std::wstring_view name, ui::ButtonKind kind = ui::ButtonKind::Ghost) {
                ax -= 40;
                return ui.IconButton(id, {ax, row.y + (rowH - 36) * 0.5f, 36, 36}, icon, std::format(L"{} — {}", name, g->title), kind);
            };
            if (act("remove", Icon::Trash, L(L"Remove", L"Remover"))) confirm_ = Confirm{Confirm::Kind::RemoveGame, g->id, g->title};
            if (act("cover", Icon::Folder, L(L"Choose cover", L"Escolher capa"))) {
                out.browse = BrowseTarget::Cover;
                out.coverFor = g->id;
            }
            if (act("edit", Icon::Edit, L(L"Edit", L"Editar"))) out.editGame = g->id;  // the window fills and opens the editor
            ax -= 8;
            bool en = g->enabled;
            const float tw2 = r.w >= 760 ? 220.0f : 44.0f;
            ax -= tw2;
            if (ui.Toggle("enabled", {ax, row.y + (rowH - tk::kControlH) * 0.5f, tw2, tk::kControlH},
                          r.w >= 760 ? L(L"Available to clients", L"Disponível p/ clientes") : L(L"Available", L"Disponível"), en)) {
                out.toggleGame = g->id;
            }
            ui.PopId();
        }
        y += rowH + tk::kSpace3;
    }
    if (!m.games.empty() && list.empty()) {
        ui.Label({r.x, y, r.w, 24}, L(L"No game matches the search.", L"Nenhum jogo corresponde à busca."), T(tk::kTextBody), p.textMuted);
        y += 30;
    }
    ui.EndScroll(y + off + tk::kSpace8);
}

void HostShell::DrawEditor(ui::Ui& ui, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    const ui::Size vp = ui.Viewport();
    GameDraft& d = *editor_;
    ui.BeginModal("editor");
    const float w = std::min(vp.w - 32, 640.0f);
    const float h = std::min(vp.h - 32, 640.0f);
    const Rect box{(vp.w - w) * 0.5f, (vp.h - h) * 0.5f, w, h};
    ui.Panel(box, tk::kRadiusXl, true);
    ui.Label({box.x + 24, box.y + 20, box.w - 80, 28}, d.id.empty() ? L(L"Add game", L"Adicionar jogo") : L(L"Edit game", L"Editar jogo"),
             T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
    bool cancel = ui.IconButton("ed-close", {box.Right() - 48, box.y + 16, 32, 32}, Icon::Close, L(L"Close", L"Fechar"));
    const Rect body{box.x, box.y + 60, box.w, box.h - 60 - 72};
    const float off = ui.BeginScroll("ed-scroll", body);
    float y = body.y + 4 - off;
    const float fx = box.x + 24, fw = box.w - 48;
    if (!d.hint.empty()) {
        ui.Badge(fx, y, d.hint, p.info, p.info.WithAlpha(0.14f), Icon::Info);
        y += 34;
    }
    auto field = [&](std::string_view id, std::wstring_view label, std::wstring& value, std::wstring_view placeholder,
                     std::optional<BrowseTarget> browse = std::nullopt, bool mono = false, std::wstring_view hint = {}) {
        ui.Label({fx, y, fw, 20}, label, T(tk::kTextSmall, Weight::Semibold), p.text);
        y += 22;
        ui::FieldOptions fo;
        fo.mono = mono;
        fo.maxLength = 1024;
        const float bw = browse ? 110.0f : 0.0f;
        ui.TextField(id, {fx, y, fw - (browse ? bw + 8 : 0), tk::kControlH}, value, placeholder, label, fo);
        if (browse && ui.Button(std::string(id) + "-browse", {fx + fw - bw, y, bw, tk::kControlH}, L(L"Browse…", L"Procurar…"),
                                ui::ButtonKind::Secondary, Icon::Folder)) {
            out.browse = *browse;
        }
        y += tk::kControlH + 4;
        if (!hint.empty()) {
            ui.Label({fx, y, fw, 18}, hint, T(tk::kTextCaption), p.textMuted);
            y += 20;
        }
        y += 10;
    };
    field("ed-title", L(L"Title shown to clients", L"Título exibido aos clientes"), d.title, L(L"Game name", L"Nome do jogo"));
    field("ed-exe", L(L"Executable", L"Executável"), d.exe, L"C:\\Games\\Game\\Game.exe", BrowseTarget::EditorExe, true);
    field("ed-args", L(L"Launch arguments (optional)", L"Argumentos de inicialização (opcional)"), d.args, L"-windowed", std::nullopt, true,
          L(L"Set here only — clients can never send arguments.", L"Definidos só aqui — clientes nunca enviam argumentos."));
    field("ed-workdir", L(L"Working folder (optional)", L"Pasta de trabalho (opcional)"), d.workDir,
          L(L"Executable's folder", L"Pasta do executável"), BrowseTarget::EditorWorkDir, true);
    field("ed-steam", L(L"Steam AppID (optional)", L"AppID da Steam (opcional)"), d.steamAppId, L"0", std::nullopt, true,
          L(L"Launches through your Steam client; must belong to this executable's install folder.",
            L"Inicia pelo seu cliente Steam; precisa pertencer à pasta de instalação deste executável."));
    field("ed-gameexe", L(L"Game process when a launcher is used (optional)", L"Processo do jogo quando há um launcher (opcional)"), d.gameExe,
          L(L"Same as the executable", L"Igual ao executável"), BrowseTarget::EditorGameExe, true);
    field("ed-timeout", L(L"Seconds to wait for the game window", L"Segundos para aguardar a janela do jogo"), d.timeoutSec, L"90", std::nullopt, true);
    ui.Toggle("ed-attach", {fx, y, fw, tk::kControlH}, L(L"Use the game if it is already running", L"Usar o jogo se já estiver aberto"), d.attachIfRunning);
    y += tk::kControlH + 8;
    ui.Toggle("ed-enabled", {fx, y, fw, tk::kControlH}, L(L"Available to clients", L"Disponível para clientes"), d.enabled);
    y += tk::kControlH + 12;
    ui.EndScroll(y + off - body.y);
    if (!d.error.empty()) {
        ui.Label({box.x + 24, box.Bottom() - 66, box.w - 330, 56}, d.error, T(tk::kTextSmall), p.danger, {HAlign::Left, VAlign::Center, true, false});
    }
    const float bw = 130;
    if (ui.Button("ed-cancel", {box.Right() - 2 * bw - 36, box.Bottom() - 56, bw, tk::kControlH}, L(L"Cancel", L"Cancelar"))) cancel = true;
    if (ui.Button("ed-save", {box.Right() - bw - 24, box.Bottom() - 56, bw, tk::kControlH}, L(L"Save", L"Salvar"), ui::ButtonKind::Primary, Icon::Check)) {
        out.saveGame = d;
        out.saveGame->error.clear();
    }
    if (ui.EscapePressed()) {
        ui.ConsumeEscape();
        cancel = true;
    }
    ui.EndModal();
    (void)m;
    if (cancel) editor_.reset();
}

void HostShell::DrawSteamImport(ui::Ui& ui, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    const ui::Size vp = ui.Viewport();
    ui.BeginModal("steam");
    const float w = std::min(vp.w - 32, 560.0f), h = std::min(vp.h - 32, 600.0f);
    const Rect box{(vp.w - w) * 0.5f, (vp.h - h) * 0.5f, w, h};
    ui.Panel(box, tk::kRadiusXl, true);
    ui.Label({box.x + 24, box.y + 20, box.w - 80, 28}, L(L"Import from Steam", L"Importar da Steam"), T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
    bool close = ui.IconButton("st-close", {box.Right() - 48, box.y + 16, 32, 32}, Icon::Close, L(L"Close", L"Fechar"));
    ui.Label({box.x + 24, box.y + 52, box.w - 48, 36},
             L(L"Installed games found in your Steam libraries. Nothing is launched or changed.",
               L"Jogos instalados encontrados nas suas bibliotecas Steam. Nada é iniciado nem alterado."),
             T(tk::kTextSmall), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    ui::FieldOptions fo;
    fo.leadingIcon = Icon::Search;
    ui.TextField("st-search", {box.x + 24, box.y + 92, box.w - 48, tk::kControlH}, steamFilter_, L(L"Search", L"Buscar"),
                 L(L"Search Steam games", L"Buscar jogos Steam"), fo);
    const Rect list{box.x + 12, box.y + 140, box.w - 24, box.h - 152};
    if (!m.steamScanned) {
        ui.Spinner({list.Center().x, list.y + 40}, 12, p.accent);
    } else if (!m.steamFound || m.steamApps.empty()) {
        ui.Label({list.x + 12, list.y + 20, list.w - 24, 60},
                 m.steamFound ? L(L"No installed Steam games were found.", L"Nenhum jogo Steam instalado foi encontrado.")
                              : L(L"Steam does not seem to be installed for this Windows user.", L"A Steam não parece estar instalada para este usuário do Windows."),
                 T(tk::kTextBody), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    } else {
        const float off = ui.BeginScroll("st-list", list);
        float y = list.y - off;
        std::wstring f = steamFilter_;
        for (auto& ch : f) ch = static_cast<wchar_t>(std::towlower(ch));
        for (const auto& a : m.steamApps) {
            std::wstring n = a.name;
            for (auto& ch : n) ch = static_cast<wchar_t>(std::towlower(ch));
            if (!f.empty() && n.find(f) == std::wstring::npos) continue;
            const Rect row{list.x + 12, y, list.w - 24, 52};
            ui.PushId(static_cast<std::uint64_t>(a.appId));
            ui.Label({row.x + 4, row.y + 6, row.w - 150, 22}, a.name, T(tk::kTextBody, Weight::Semibold), p.text);
            ui.Label({row.x + 4, row.y + 28, row.w - 150, 18}, std::format(L"AppID {}", a.appId), T(tk::kTextCaption), p.textFaint);
            if (a.alreadyAdded) {
                ui.Badge(row.Right() - 120, row.y + 14, L(L"In library", L"Na biblioteca"), p.success, p.success.WithAlpha(0.14f), Icon::Check);
            } else if (ui.Button("add", {row.Right() - 110, row.y + 9, 110, tk::kControlSmallH + 4}, L(L"Add", L"Adicionar"), ui::ButtonKind::Secondary, Icon::Plus)) {
                out.importSteamApp = a.appId;
                steamOpen_ = false;
            }
            ui.PopId();
            y += 56;
        }
        ui.EndScroll(y + off - list.y + 8);
    }
    if (ui.EscapePressed()) {
        ui.ConsumeEscape();
        close = true;
    }
    ui.EndModal();
    if (close) steamOpen_ = false;
}

void HostShell::DrawConfirm(ui::Ui& ui, HostActions& out) {
    const auto& p = ui.P();
    const ui::Size vp = ui.Viewport();
    ui.BeginModal("confirm");
    const float w = std::min(vp.w - 32, 440.0f);
    const Rect box{(vp.w - w) * 0.5f, (vp.h - 210) * 0.5f, w, 210};
    ui.Panel(box, tk::kRadiusXl, true);
    const bool game = confirm_->kind == Confirm::Kind::RemoveGame;
    ui.Label({box.x + 24, box.y + 22, box.w - 48, 26}, game ? L(L"Remove this game?", L"Remover este jogo?") : L(L"Remove this device?", L"Remover este dispositivo?"),
             T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
    ui.Label({box.x + 24, box.y + 58, box.w - 48, 70},
             std::format(L"{}\n{}", confirm_->name,
                         game ? L(L"It disappears from every client's library. The game itself is not touched.",
                                  L"Ele some da biblioteca de todos os clientes. O jogo em si não é alterado.")
                              : L(L"It will need a new pairing code to connect again.", L"Ele precisará de um novo código de pareamento para conectar de novo.")),
             T(tk::kTextSmall), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    const float bw = 130;
    if (ui.Button("cf-cancel", {box.Right() - 2 * bw - 32, box.Bottom() - 60, bw, tk::kControlH}, L(L"Cancel", L"Cancelar")) || ui.EscapePressed()) {
        ui.ConsumeEscape();
        confirm_.reset();
    } else if (ui.Button("cf-ok", {box.Right() - bw - 24, box.Bottom() - 60, bw, tk::kControlH}, L(L"Remove", L"Remover"), ui::ButtonKind::Danger, Icon::Trash)) {
        if (game) out.removeGame = confirm_->id;
        else out.removeDevice = confirm_->id;
        confirm_.reset();
    }
    ui.EndModal();
}

// ---- devices & pairing --------------------------------------------------------------------

void HostShell::DrawDevices(ui::Ui& ui, const Rect& r, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const std::int64_t now = ui.NowUs();
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("dev", view);
    float y = tk::kSpace8 - off;
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Devices & pairing", L"Dispositivos e pareamento"),
                   L(L"Pair a new device with the invitation and code. Paired devices connect without a code.",
                     L"Pareie um novo dispositivo com o convite e o código. Dispositivos pareados conectam sem código."));
    const float gap = tk::kSpace4;
    const bool two = r.w >= 900;
    const float colW = two ? (r.w - gap) * 0.5f : r.w;

    // Pairing card.
    const Rect pair{r.x, y, colW, 74.0f + PairingBlockHeight(m)};
    ui.Panel(pair);
    c.DrawIcon(Icon::Link, {pair.x + 20, pair.y + 18, 20, 20}, p.accent);
    ui.Label({pair.x + 50, pair.y + 16, pair.w - 70, 24}, L(L"Pair a new device", L"Parear um novo dispositivo"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    DrawPairingBlock(ui, pair.x + 20, pair.y + 54, pair.w - 40, m, out);
    auto copied = [&](std::string_view what) { return copiedWhat_ == what && copiedUntilUs_ > now; };
    auto copy = [&](std::string_view what, std::wstring_view text) {
        if (ui.setClipboard) ui.setClipboard(text);
        copiedWhat_ = what;
        copiedUntilUs_ = now + 1'500'000;
    };

    // Identity + network help.
    const float ix = two ? r.x + colW + gap : r.x;
    float iy = two ? y : pair.Bottom() + gap;
    const Rect idc{ix, iy, colW, 200};
    ui.Panel(idc);
    c.DrawIcon(Icon::Lock, {idc.x + 20, idc.y + 18, 20, 20}, p.accent);
    ui.Label({idc.x + 50, idc.y + 16, idc.w - 70, 24}, L(L"Host identity", L"Identidade do host"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    ui.Label({idc.x + 20, idc.y + 48, idc.w - 40, 18},
             L(L"Clients verify this TLS certificate fingerprint (SHA-256).", L"Os clientes verificam esta impressão digital do certificado TLS (SHA-256)."),
             T(tk::kTextCaption), p.textMuted);
    ui.Label({idc.x + 20, idc.y + 72, idc.w - 140, 52}, m.fingerprintHex.empty() ? L"—" : GroupFingerprint(m.fingerprintHex),
             T(tk::kTextSmall, Weight::Regular, Font::Mono), p.text, {HAlign::Left, VAlign::Top, true, false});
    if (ui.Button("fp-copy", {idc.Right() - 116, idc.y + 72, 96, tk::kControlSmallH}, copied("fp") ? L(L"Copied", L"Copiado") : L(L"Copy", L"Copiar"),
                  ui::ButtonKind::Secondary, copied("fp") ? Icon::Check : Icon::Copy, !m.fingerprintHex.empty())) {
        copy("fp", W(m.fingerprintHex));
    }
    ui.Label({idc.x + 20, idc.y + 150, idc.w - 40, 40},
             L(L"If a client warns that this identity changed, do not accept unless you reset it here.",
               L"Se um cliente avisar que esta identidade mudou, não aceite a menos que você a tenha redefinido aqui."),
             T(tk::kTextCaption), p.textFaint, {HAlign::Left, VAlign::Top, true, false});
    iy = idc.Bottom() + gap;
    // R4.2: network diagnostics (what is actually bound, adapters, attempts, last result). No secrets.
    const auto rows = HostNetworkRows(m);
    const Rect net{ix, iy, colW, 54.0f + rows.size() * 24.0f + 12 + tk::kControlSmallH + 20};
    ui.Panel(net);
    c.DrawIcon(m.config.allowLan ? Icon::Wifi : Icon::WifiOff, {net.x + 20, net.y + 18, 20, 20}, p.accent);
    ui.Label({net.x + 50, net.y + 16, net.w - 70, 24}, L(L"Network diagnostics", L"Diagnóstico de rede"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    float ny = net.y + 52;
    const float kw = std::min(190.0f, net.w * 0.42f);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& [k, v] = rows[i];
        ui.Label({net.x + 20, ny, kw - 8, 22}, k, T(tk::kTextSmall), p.textMuted);
        ui.PushId(static_cast<std::uint64_t>(i));
        ui.SelectableText("v", {net.x + 20 + kw, ny, net.w - 40 - kw, 22}, v, T(tk::kTextSmall, Weight::Semibold), p.text);
        ui.PopId();
        ny += 24;
    }
    if (ui.Button("net-copy", {net.x + 20, ny + 10, 200, tk::kControlSmallH}, copied("net") ? L(L"Copied", L"Copiado") : L(L"Copy summary", L"Copiar resumo"),
                  ui::ButtonKind::Secondary, copied("net") ? Icon::Check : Icon::Copy)) {
        copy("net", HostNetworkSummary(m));
    }
    ui.Label({net.x + 230, ny + 10, net.w - 250, tk::kControlSmallH}, L(L"No codes or secrets are included.", L"Sem códigos nem segredos."),
             T(tk::kTextCaption), p.textFaint);
    y = std::max(pair.Bottom(), net.Bottom()) + tk::kSpace6;

    // Paired devices.
    ui.Label({r.x, y, r.w, 26}, L(L"Paired devices", L"Dispositivos pareados"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    y += 34;
    if (m.devices.empty()) {
        ui.Label({r.x, y, r.w, 22}, L(L"No device has been paired yet.", L"Nenhum dispositivo foi pareado ainda."), T(tk::kTextBody), p.textMuted);
        y += 30;
    }
    for (const auto& d : m.devices) {
        const Rect row{r.x, y, r.w, 68};
        ui.PushId(d.id);
        ui.Panel(row, tk::kRadiusLg);
        c.FillRound({row.x + 14, row.y + 14, 40, 40}, tk::kRadiusMd, p.accentSoft);
        c.DrawIcon(Icon::Monitor, {row.x + 24, row.y + 24, 20, 20}, d.revoked ? p.textMuted : p.accent);
        const float tx = row.x + 68;
        const float buttonsW = r.w >= 640 ? 260.0f : 96.0f;
        ui.Label({tx, row.y + 12, row.w - (tx - row.x) - buttonsW - 140, 22}, d.label, T(tk::kTextBody, Weight::Semibold), d.revoked ? p.textMuted : p.text);
        ui.Label({tx, row.y + 36, row.w - (tx - row.x) - buttonsW, 18},
                 std::format(L"{} {} · {} {}", L(L"paired", L"pareado"), DateText(d.createdUnix), L(L"last seen", L"visto"), DateText(d.lastSeenUnix)),
                 T(tk::kTextCaption), p.textMuted);
        float bx = row.Right() - buttonsW - 16;
        const float nameW = c.Measure(d.label, T(tk::kTextBody, Weight::Semibold)).w;
        const float badgeX = std::min(tx + nameW + 10, bx - 120);
        if (d.connected) ui.Badge(badgeX, row.y + 11, L(L"Connected", L"Conectado"), p.success, p.success.WithAlpha(0.14f));
        else if (d.revoked) ui.Badge(badgeX, row.y + 11, L(L"Revoked", L"Revogado"), p.danger, p.danger.WithAlpha(0.14f));
        else if (d.legacy) ui.Badge(badgeX, row.y + 11, L(L"Needs code", L"Precisa de código"), p.warning, p.warning.WithAlpha(0.14f));
        if (r.w >= 640) {
            if (ui.Button("revoke", {bx, row.y + 16, 130, tk::kControlH}, d.revoked ? L(L"Restore", L"Restaurar") : L(L"Revoke", L"Revogar"),
                          ui::ButtonKind::Secondary, d.revoked ? Icon::Check : Icon::Shield)) {
                out.revokeDevice = std::pair{d.id, !d.revoked};
            }
            bx += 138;
            if (ui.Button("remove", {bx, row.y + 16, 122, tk::kControlH}, L(L"Remove", L"Remover"), ui::ButtonKind::Ghost, Icon::Trash)) {
                confirm_ = Confirm{Confirm::Kind::RemoveDevice, d.id, d.label};
            }
        } else {
            if (ui.IconButton("revoke", {bx, row.y + 16, 40, 36}, d.revoked ? Icon::Check : Icon::Shield,
                              d.revoked ? L(L"Restore", L"Restaurar") : L(L"Revoke", L"Revogar"))) {
                out.revokeDevice = std::pair{d.id, !d.revoked};
            }
            if (ui.IconButton("remove", {bx + 48, row.y + 16, 40, 36}, Icon::Trash, L(L"Remove", L"Remover"))) {
                confirm_ = Confirm{Confirm::Kind::RemoveDevice, d.id, d.label};
            }
        }
        ui.PopId();
        y += 76;
    }
    if (m.phase == ServerPhase::Streaming) {
        if (ui.Button("dev-disconnect", {r.x, y + 4, 200, tk::kControlH}, L(L"Disconnect client", L"Desconectar cliente"), ui::ButtonKind::Secondary, Icon::Disconnect)) {
            out.disconnect = true;
        }
        y += 52;
    }
    ui.EndScroll(y + off + tk::kSpace8);
}

// ---- settings ------------------------------------------------------------------------------

void HostShell::DrawSettings(ui::Ui& ui, const Rect& r, const HostModel& m, HostActions& out) {
    const auto& p = ui.P();
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("settings", view);
    float y = tk::kSpace8 - off;
    const bool running = m.phase != ServerPhase::Stopped;
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Settings", L"Configurações"),
                   running ? L(L"Video and network settings apply the next time hosting starts.",
                               L"Configurações de vídeo e rede valem na próxima vez que a transmissão iniciar.")
                           : L(L"Saved on this PC.", L"Salvas neste PC."));
    const float w = std::min(r.w, 820.0f);
    const float labelW = std::min(300.0f, w * 0.44f);
    const float ctrlX = r.x + 20 + labelW, ctrlW = w - labelW - 40;
    bool changed = false;
    auto section = [&](Icon icon, std::wstring_view title, float rows, float extra = 0) {
        const Rect box{r.x, y, w, 56 + rows * 52.0f + extra};
        ui.Panel(box);
        ui.Draw().DrawIcon(icon, {box.x + 20, box.y + 18, 18, 18}, p.accent);
        ui.Label({box.x + 48, box.y + 16, box.w - 68, 22}, title, T(tk::kTextSubtitle, Weight::Semibold), p.text);
        return box.y + 52;
    };
    auto label = [&](float ry, std::wstring_view l, std::wstring_view hint = {}) {
        ui.Label({r.x + 20, ry + (hint.empty() ? 6 : 0), labelW - 12, 22}, l, T(tk::kTextBody), p.text);
        if (!hint.empty()) ui.Label({r.x + 20, ry + 20, labelW - 12, 18}, hint, T(tk::kTextCaption), p.textMuted);
    };
    auto info = [&](float ry, std::wstring_view l, std::wstring_view value, Color col) {
        label(ry, l);
        ui.Label({ctrlX, ry + 6, ctrlW, 22}, value, T(tk::kTextBody, Weight::Semibold), col);
    };
    auto toggle = [&](std::string_view id, float ry, std::wstring_view l, std::wstring_view hint, bool& v, bool enabled = true) {
        // R9.0: like the Client, the text of a toggle row runs up to the toggle.
        const float tw = std::max(labelW - 12, w - 20 - 44 - 20 - 16);
        ui.Label({r.x + 20, ry + (hint.empty() ? 6 : 0), tw, 22}, l, T(tk::kTextBody), p.text);
        if (!hint.empty()) ui.Label({r.x + 20, ry + 20, tw, 18}, hint, T(tk::kTextCaption), p.textMuted);
        return ui.Toggle(id, {ctrlX + ctrlW - 44, ry, 44, tk::kControlH}, l, v, enabled);
    };

    // Video
    float ry = section(Icon::Monitor, L(L"Video", L"Vídeo"), 4, 22);
    {
        static constexpr std::uint32_t kW[] = {1280, 1600, 1920, 2560, 3840}, kH[] = {720, 900, 1080, 1440, 2160};
        static std::wstring res[5] = {L"1280 × 720", L"1600 × 900", L"1920 × 1080", L"2560 × 1440", L"3840 × 2160"};
        int ri = 2;
        for (int i = 0; i < 5; ++i) {
            if (kH[i] == draft_.video.height) ri = i;
        }
        label(ry, L(L"Maximum resolution", L"Resolução máxima"), L(L"Clients may ask for less", L"Clientes podem pedir menos"));
        if (ui.Select("v-res", {ctrlX, ry, ctrlW, tk::kControlH}, res, ri, L(L"Maximum resolution", L"Resolução máxima"))) {
            draft_.video.width = kW[ri];
            draft_.video.height = kH[ri];
            changed = true;
        }
        ry += 52;
        static constexpr std::uint32_t kF[] = {30, 60, 90, 120, 144};
        static std::wstring fps[5] = {L"30 FPS", L"60 FPS", L"90 FPS", L"120 FPS", L"144 FPS"};
        int fi = 1;
        for (int i = 0; i < 5; ++i) {
            if (kF[i] == draft_.video.fps) fi = i;
        }
        label(ry, L(L"Frame rate", L"Taxa de quadros"));
        if (ui.Select("v-fps", {ctrlX, ry, ctrlW, tk::kControlH}, fps, fi, L(L"Frame rate", L"Taxa de quadros"))) {
            draft_.video.fps = kF[fi];
            changed = true;
        }
        ry += 52;
        static constexpr std::uint32_t kB[] = {6000, 12000, 20000, 35000, 50000, 80000};
        static std::wstring br[6];
        br[0] = L(L"6 Mbps · low", L"6 Mbps · baixa");
        br[1] = L(L"12 Mbps · medium", L"12 Mbps · média");
        br[2] = L(L"20 Mbps · high (wired LAN)", L"20 Mbps · alta (rede cabeada)");
        br[3] = L(L"35 Mbps · very high", L"35 Mbps · muito alta");
        br[4] = L"50 Mbps";
        br[5] = L"80 Mbps";
        int bi = 2;
        for (int i = 0; i < 6; ++i) {
            if (kB[i] == draft_.video.bitrateKbps) bi = i;
        }
        label(ry, L(L"Bitrate", L"Taxa de bits"), L(L"Higher needs a faster network", L"Mais alta exige rede mais rápida"));
        if (ui.Select("v-br", {ctrlX, ry, ctrlW, tk::kControlH}, br, bi, L(L"Bitrate", L"Taxa de bits"))) {
            draft_.video.bitrateKbps = kB[bi];
            changed = true;
        }
        ry += 52;
        info(ry, L(L"Encoder", L"Codificador"), std::format(L"{} · {}", m.encoderName, m.gpuName.empty() ? L"NVIDIA" : m.gpuName), p.text);
        ry += 40;
        ui.Label({r.x + 20, ry, w - 40, 18}, L(L"H.264, HEVC or AV1 on the NVIDIA GPU (NVENC), agreed with the Client.",
                                               L"H.264, HEVC ou AV1 na GPU NVIDIA (NVENC), conforme o Cliente."),
                 T(tk::kTextCaption), p.textMuted);
    }
    y = ry + 30 + tk::kSpace6;

    // R4.3 Host display resolution matching
    ry = section(Icon::Monitor, L(L"Match Host resolution to Client", L"Adaptar resolução do Host ao Cliente"), 4, 34);
    {
        if (toggle("d-allow", ry, L(L"Allow authorized Clients to request display changes",
                                    L"Permitir que Clientes autorizados solicitem troca de resolução"),
                   L(L"Disabled by default; only changes resolution on the selected monitor",
                     L"Desligado por padrão; altera somente a resolução do monitor selecionado"),
                   draft_.allowRemoteDisplaySwitch)) {
            changed = true;
        }
        ry += 52;
        static std::wstring modes[3];
        modes[0] = L(L"Preserve Host", L"Preservar Host");
        modes[1] = L(L"Match Client", L"Adaptar ao Cliente");
        modes[2] = L(L"Automatic", L"Automático");
        int dm = std::clamp(static_cast<int>(draft_.displayMatchMode), 0, 2);
        label(ry, L(L"Display matching mode", L"Modo de adaptação do monitor"),
              L(L"Automatic matches only when supported and helpful", L"Automático adapta apenas quando suportado e útil"));
        if (ui.Segmented("d-mode", {ctrlX, ry, ctrlW, tk::kControlH}, modes, dm,
                         L(L"Display matching mode", L"Modo de adaptação do monitor"))) {
            draft_.displayMatchMode = static_cast<std::uint8_t>(dm);
            changed = true;
        }
        ry += 52;
        if (toggle("d-restore-auto", ry, L(L"Restore original resolution automatically",
                                           L"Restaurar resolução original automaticamente"),
                   L(L"Restores after disconnect, game exit or Host shutdown",
                     L"Restaura ao desconectar, fechar o jogo ou encerrar o Host"),
                   draft_.autoRestoreDisplay)) {
            changed = true;
        }
        ry += 52;
        label(ry, L(L"Emergency recovery", L"Recuperação de emergência"),
              L(L"Immediately restores the saved display resolution", L"Restaura imediatamente a resolução salva do monitor"));
        if (ui.Button("d-restore-now", {ctrlX, ry, std::min(ctrlW, 260.0f), tk::kControlH},
                      L(L"Restore original resolution", L"Restaurar resolução original"), ui::ButtonKind::Secondary, Icon::Monitor)) {
            out.restoreDisplayNow = true;
            ShowToast(L(L"Display restoration requested.", L"Restauração da resolução solicitada."), false, ui.NowUs());
        }
        ry += 44;
        ui.Label({r.x + 20, ry, w - 40, 28},
                 L(L"Never changes Windows DPI, scaling, monitor layout, HDR or unrelated monitors.",
                   L"Nunca altera DPI do Windows, escala, posição de monitores, HDR ou outros monitores."),
                 T(tk::kTextCaption), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    }
    y = ry + 34 + tk::kSpace6;

    // Audio
    ry = section(Icon::Volume, L(L"Audio", L"Áudio"), 2, 40);
    info(ry, L(L"Source", L"Origem"), L(L"The game's own audio only", L"Somente o áudio do próprio jogo"), p.text);
    ry += 44;
    if (toggle("au-mute", ry, L(L"Mute this PC during the game", L"Mutar som local do Host durante o jogo"),
               L(L"Restored when the session ends", L"O som volta ao fim da sessão"), draft_.muteHostAudio)) {
        changed = true;
    }
    ry += 46;
    {
        using MS = audio::HostMuteState;
        ui.Label({r.x + 20, ry, w - 40, 40},
                 m.hostMute == MS::Failed  ? L(L"Windows did not allow muting this device; the sound stays on.", L"O Windows não permitiu mutar este dispositivo; o som continua ligado.")
                 : m.hostMute == MS::Muted ? L(L"This PC is muted now; the Client keeps hearing the game.", L"Este PC está mudo agora; o Cliente continua ouvindo o jogo.")
                 : L(L"Captured from the game process (Opus 48 kHz stereo). If it can't be captured the game streams without sound — "
                     L"system audio, microphones and voice chats are never sent.",
                     L"Capturado do processo do jogo (Opus 48 kHz estéreo). Se não puder ser capturado, o jogo é transmitido sem som — "
                     L"áudio do sistema, microfones e chats de voz nunca são enviados."),
                 T(tk::kTextCaption), m.hostMute == MS::Failed ? p.warning : p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    }
    y = ry + 48 + tk::kSpace6;

    // Input
    ry = section(Icon::Keyboard, L(L"Input", L"Entrada"), 5, 34);
    {
        bool allow = m.inputAllowed;
        if (toggle("i-allow", ry, L(L"Allow keyboard and mouse", L"Permitir teclado e mouse"),
                   L(L"This session only — always off at start", L"Só nesta sessão — sempre desligado ao iniciar"), allow)) {
            out.allowInput = allow;
        }
        ry += 52;
        if (toggle("i-mouse", ry, L(L"Automatic local mouse priority", L"Prioridade automática do mouse local"),
                   L(L"Using this PC's mouse pauses the remote mouse and keyboard for 3 s", L"Usar o mouse deste PC pausa mouse e teclado remotos por 3 s"),
                   draft_.localMousePriority)) {
            changed = true;
        }
        ry += 52;
        static std::wstring prioModes[3];
        prioModes[0] = L(L"Manual lock only", L"Somente bloqueio manual");
        prioModes[1] = L(L"Suspend during local activity", L"Suspender durante uso local");
        prioModes[2] = L(L"Require manual unlock", L"Exigir liberação manual");
        int pm = std::clamp<int>(draft_.localInputPriorityMode, 0, 2);
        label(ry, L(L"Prioritize local input", L"Priorizar controle local"),
              L(L"Virtual devices may look like local use", L"Dispositivos virtuais podem parecer locais"));
        if (ui.Select("i-prio", {ctrlX, ry, ctrlW, tk::kControlH}, prioModes, pm,
                      L(L"Prioritize local input", L"Priorizar controle local"))) {
            draft_.localInputPriorityMode = static_cast<std::uint8_t>(pm);
            changed = true;
        }
        ry += 52;
        static std::wstring hotkeys[3] = {L"Ctrl+Alt+F12", L"Ctrl+Alt+F11", L""};
        hotkeys[2] = L(L"None", L"Nenhum");
        int hk = std::clamp<int>(draft_.emergencyLockShortcut, 0, 2);
        label(ry, L(L"Additional emergency lock shortcut", L"Atalho extra da trava de emergência"),
              m.extraHotkeyConflict ? L(L"In use by another app — choose another", L"Em uso por outro app — escolha outro")
              : m.hotkeyConflict    ? L(L"Ctrl+Shift+F12 is in use by another app", L"Ctrl+Shift+F12 em uso por outro app")
                                    : L(L"Ctrl+Shift+F12 always works, also in this menu", L"Ctrl+Shift+F12 sempre funciona, até neste menu"));
        if (ui.Segmented("i-hotkey", {ctrlX, ry, ctrlW, tk::kControlH}, hotkeys, hk,
                         L(L"Additional emergency lock shortcut", L"Atalho extra da trava de emergência"))) {
            draft_.emergencyLockShortcut = static_cast<std::uint8_t>(hk);
            changed = true;
        }
        ry += 52;
        info(ry, L(L"Game controllers", L"Controles"), m.gamepadBackendReady ? L(L"Ready (ViGEmBus)", L"Prontos (ViGEmBus)") : L(L"ViGEmBus not found", L"ViGEmBus não encontrado"),
             m.gamepadBackendReady ? p.success : p.textMuted);
        ry += 40;
        ui.Label({r.x + 20, ry, w - 40, 34},
                 L(L"Xbox 360 controllers of the Client need the ViGEmBus driver on this PC; OrbitStream does not install it. Automatic mouse priority does not pause them.",
                   L"Controles Xbox 360 do Cliente exigem o driver ViGEmBus neste PC; o OrbitStream não o instala. A prioridade automática do mouse não os pausa."),
                 T(tk::kTextCaption), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    }
    y = ry + 40 + tk::kSpace6;

    // Network
    ry = section(Icon::Wifi, L(L"Network", L"Rede"), 4);
    {
        if (!portInit_) {
            portText_ = std::to_wstring(draft_.port);
            portInit_ = true;
        }
        label(ry, L(L"Port", L"Porta"), L"1024 – 65535");
        ui::FieldOptions fo;
        fo.mono = true;
        fo.maxLength = 5;
        fo.readOnly = running;
        if (ui.TextField("n-port", {ctrlX, ry, 140, tk::kControlH}, portText_, L"47900", L(L"Port", L"Porta"), fo)) {
            if (auto v = ParseUInt(platform::WideToUtf8(portText_), 1024, 65535)) {
                draft_.port = static_cast<std::uint16_t>(*v);
                changed = true;
            }
        }
        ry += 52;
        bool lan = draft_.allowLan;
        if (toggle("n-lan", ry, L(L"Allow devices on my network", L"Permitir dispositivos da minha rede"),
                   L(L"Off: only this PC can connect", L"Desligado: só este PC conecta"), lan, !running)) {
            draft_.allowLan = lan;
            if (lan) draft_.useTls = true;
            changed = true;
        }
        ry += 52;
        bool consent = draft_.requireConsentPrompt;
        if (toggle("n-consent", ry, L(L"Ask before a device connects", L"Perguntar antes de um dispositivo conectar"),
                   L(L"For devices that are not paired yet", L"Para dispositivos ainda não pareados"), consent, !running)) {
            draft_.requireConsentPrompt = consent;
            changed = true;
        }
        ry += 52;
        static std::wstring life[4];
        life[0] = L(L"5 minutes", L"5 minutos");
        life[1] = L(L"10 minutes", L"10 minutos");
        life[2] = L(L"30 minutes", L"30 minutos");
        life[3] = L(L"While hosting runs", L"Enquanto a transmissão estiver ativa");
        static constexpr std::uint32_t kLife[] = {5, 10, 30, 0};
        int li = 1;
        for (int i = 0; i < 4; ++i) {
            if (kLife[i] == draft_.pairingCodeMinutes) li = i;
        }
        label(ry, L(L"Pairing code expires after", L"Código de pareamento expira em"));
        if (ui.Select("n-life", {ctrlX, ry, ctrlW, tk::kControlH}, life, li, L(L"Pairing code expires after", L"Código de pareamento expira em"))) {
            draft_.pairingCodeMinutes = kLife[li];
            changed = true;
        }
    }
    y = ry + 52 + tk::kSpace6;

    // Appearance
    ry = section(Icon::Sun, L(L"Appearance", L"Aparência"), 4);
    {
        static std::wstring langs[3];
        langs[0] = L(L"Windows language", L"Idioma do Windows");
        langs[1] = L"English";
        langs[2] = L"Português (Brasil)";
        int sel = !appearance_.language ? 0 : (*appearance_.language == Language::English ? 1 : 2);
        label(ry, L(L"Language", L"Idioma"));
        if (ui.Select("a-lang", {ctrlX, ry, ctrlW, tk::kControlH}, langs, sel, L(L"Language", L"Idioma"))) {
            appearance_.language = sel == 0 ? std::nullopt : std::optional<Language>(sel == 1 ? Language::English : Language::PortugueseBr);
            changed = true;
        }
        ry += 52;
        static std::wstring themes[2];
        themes[0] = L(L"Dark", L"Escuro");
        themes[1] = L(L"Light", L"Claro");
        int th = static_cast<int>(appearance_.theme);
        label(ry, L(L"Theme", L"Tema"));
        if (ui.Segmented("a-theme", {ctrlX, ry, ctrlW, tk::kControlH}, themes, th, L(L"Theme", L"Tema"))) {
            appearance_.theme = static_cast<client::ThemeChoice>(th);
            changed = true;
        }
        ry += 52;
        static std::wstring accents[4];
        accents[0] = L(L"Blue", L"Azul");
        accents[1] = L(L"Teal", L"Ciano");
        accents[2] = L(L"Violet", L"Violeta");
        accents[3] = L(L"Amber", L"Âmbar");
        label(ry, L(L"Accent color", L"Cor de destaque"));
        if (ui.Segmented("a-accent", {ctrlX, ry, ctrlW, tk::kControlH}, accents, appearance_.accent, L(L"Accent color", L"Cor de destaque"))) {
            changed = true;
        }
        ry += 52;
        if (toggle("a-motion", ry, L(L"Reduce motion", L"Reduzir animações"), L(L"No transitions", L"Sem transições"), appearance_.reducedMotion)) {
            changed = true;
        }
    }
    y = ry + 52 + tk::kSpace6;

    // Advanced
    ry = section(Icon::Alert, L(L"Advanced", L"Avançado"), 3, 30);
    {
        static std::vector<std::wstring> displays;
        displays.clear();
        for (const auto& d : m.displays) displays.push_back(std::format(L"{} · {}×{}", d.name, d.width, d.height));
        if (displays.empty()) displays.push_back(L"—");
        int di = std::clamp(static_cast<int>(draft_.displayIndex), 0, static_cast<int>(displays.size()) - 1);
        label(ry, L(L"Display used for games", L"Monitor usado pelos jogos"));
        if (ui.Select("x-display", {ctrlX, ry, ctrlW, tk::kControlH}, displays, di, L(L"Display used for games", L"Monitor usado pelos jogos")) &&
            !m.displays.empty()) {
            draft_.displayIndex = static_cast<std::uint32_t>(di);
            changed = true;
        }
        ry += 52;
        bool cursor = draft_.video.captureCursor;
        if (toggle("x-cursor", ry, L(L"Show the mouse cursor in the stream", L"Mostrar o cursor do mouse na transmissão"), {}, cursor, !running)) {
            draft_.video.captureCursor = cursor;
            changed = true;
        }
        ry += 52;
        label(ry, L(L"Logs", L"Logs"), L(L"No keystrokes or codes are logged", L"Teclas e códigos não são registrados"));
        if (ui.Button("x-logs", {ctrlX, ry, 200, tk::kControlH}, L(L"Open logs folder", L"Abrir pasta de logs"), ui::ButtonKind::Secondary, Icon::Folder)) {
            out.openLogs = true;
        }
        ry += 48;
        ui.Label({r.x + 20, ry, w - 40, 30},
                 L(L"Only the chosen game is streamed. A desktop diagnostic exists for development, from the command line only (--desktop-diagnostic).",
                   L"Só o jogo escolhido é transmitido. Existe um diagnóstico de desenvolvimento, só por linha de comando (--desktop-diagnostic)."),
                 T(tk::kTextCaption), p.textFaint, {HAlign::Left, VAlign::Top, true, false});
    }
    y = ry + 34 + tk::kSpace8;
    // R8.0 Direct P2P without VPN (Mode A copy/paste, Mode B optional rendezvous URL).
    {
        const auto& d = m.direct;
        const bool busy = d.state == net::DirectState::Preparing || d.state == net::DirectState::WaitingPeer || d.state == net::DirectState::Punching || d.service;
        float ry2 = section(Icon::Globe, L(L"Direct P2P connection (no VPN)", L"Conexão Direta P2P (sem VPN)"), 5, 34);
        info(ry2, L(L"Status", L"Estado"), DirectP2pStatusText(d),
             d.state == net::DirectState::Failed ? p.danger : d.state == net::DirectState::Connected ? p.success : p.textMuted);
        ry2 += 52;
        label(ry2, L(L"Pairing over the internet", L"Pareamento pela internet"), L(L"Works behind CGNAT without Tailscale", L"Funciona atrás de CGNAT sem Tailscale"));
        const float bw = (ctrlW - 8) / 2;
        if (ui.Button("p2p-gen", {ctrlX, ry2, bw, tk::kControlH}, L(L"Generate P2P code", L"Gerar código P2P"), ui::ButtonKind::Primary, Icon::Link,
                      running && !busy)) {
            out.directGenerate = true;
        }
        if (ui.Button("p2p-cancel", {ctrlX + bw + 8, ry2, bw, tk::kControlH}, L(L"Cancel", L"Cancelar"), ui::ButtonKind::Secondary, Icon::Close, busy)) {
            out.directCancel = true;
        }
        ry2 += 52;
        const bool rooms = d.viaRendezvous && !d.room.empty();
        label(ry2, rooms ? L(L"Room code (tell the Client)", L"Código da sala (diga ao Cliente)") : L(L"P2P code (send it to the Client)", L"Código P2P (envie ao Cliente)"));
        std::wstring shown = W(rooms ? d.room : d.token);
        ui::FieldOptions ro;
        ro.readOnly = true;
        ro.mono = true;
        ro.maxLength = 400;
        ui.TextField("p2p-token", {ctrlX, ry2, ctrlW - 110, tk::kControlH}, shown, L(L"Click “Generate P2P code”", L"Clique em “Gerar código P2P”"),
                     L(L"P2P code", L"Código P2P"), ro);
        if (ui.Button("p2p-copy", {ctrlX + ctrlW - 100, ry2, 100, tk::kControlH}, L(L"Copy", L"Copiar"), ui::ButtonKind::Secondary, Icon::Copy, !shown.empty())) {
            if (ui.setClipboard) ui.setClipboard(shown);
        }
        ry2 += 52;
        label(ry2, L(L"Paste the Client's answer", L"Colar resposta do Cliente"), L(L"Only for copy/paste mode", L"Só no modo copiar e colar"));
        ui::FieldOptions ao;
        ao.mono = true;
        ao.maxLength = 400;
        if (ui.TextField("p2p-answer", {ctrlX, ry2, ctrlW - 216, tk::kControlH}, directAnswer_, L"OSA1-…", L(L"Client answer", L"Resposta do Cliente"), ao)) {
            directAnswer_ = W(net::NormalizePastedP2p(platform::WideToUtf8(directAnswer_)));
        }
        if (ui.Button("p2p-answer-paste", {ctrlX + ctrlW - 208, ry2, 80, tk::kControlH}, L(L"Paste", L"Colar"), ui::ButtonKind::Secondary)) {
            const auto pasted = W(net::NormalizePastedP2p(platform::WideToUtf8(ui.getClipboard ? ui.getClipboard() : std::wstring{})));
            if (pasted.empty()) {
                ShowToast(L(L"The clipboard is empty or busy — copy the answer again.", L"Área de transferência vazia ou ocupada — copie a resposta de novo."), true,
                          ui.NowUs());
            } else {
                directAnswer_ = pasted;
            }
        }
        if (ui.Button("p2p-answer-go", {ctrlX + ctrlW - 120, ry2, 120, tk::kControlH}, L(L"Connect", L"Conectar"), ui::ButtonKind::Primary, Icon::None,
                      d.state == net::DirectState::WaitingPeer && !d.viaRendezvous && !directAnswer_.empty())) {
            out.directAnswer = platform::WideToUtf8(directAnswer_);
            directAnswer_.clear();
        }
        ry2 += 52;
        label(ry2, L(L"Signaling URL (Rendezvous)", L"URL de sinalização (Rendezvous)"), L(L"Optional · see deploy/rendezvous-worker", L"Opcional · veja deploy/rendezvous-worker"));
        std::wstring url = W(draft_.rendezvousUrl);
        ui::FieldOptions uo;
        uo.maxLength = 200;
        if (ui.TextField("p2p-url", {ctrlX, ry2, ctrlW, tk::kControlH}, url, L"https://orbitstream-rendezvous.….workers.dev", L(L"Signaling URL", L"URL de sinalização"), uo)) {
            draft_.rendezvousUrl = net::NormalizePastedP2p(platform::WideToUtf8(url));
            changed = true;
        }
        ry2 += 52;
        ui.Label({r.x + 20, ry2, w - 40, 30},
                 L(L"The rendezvous only relays two short public codes (UDP endpoints). Video, keys and pairing never pass through it.",
                   L"O rendezvous só repassa dois códigos públicos curtos (endpoints UDP). Vídeo, chaves e pareamento nunca passam por ele."),
                 T(tk::kTextCaption), p.textFaint, {HAlign::Left, VAlign::Top, true, false});
        y = ry2 + 34 + tk::kSpace8;
    }
    // R9.0
    update::DrawUpdatePanel(ui, {r.x, y, w, update::kUpdatePanelHeight}, labelW, m.update, draft_.updateFeed, draft_.updateCheckOnStart,
                            m.phase == ServerPhase::Streaming || m.phase == ServerPhase::Handshaking, out.update);
    if (out.update.settingsChanged) changed = true;
    y += update::kUpdatePanelHeight + tk::kSpace8;
    ui.EndScroll(y + off);
    if (changed) out.settingsChanged = true;
}

}  // namespace orbit::host

namespace orbit::host {

std::wstring HostGamepadStatusText(const HostModel& m, bool detailed) {
    if (!m.gamepadBackendReady) {
        return L(L"ViGEmBus unavailable — keyboard/mouse unaffected", L"ViGEmBus indisponível — teclado/mouse não afetados");
    }
    int slots = 0;
    for (int i = 0; i < 4; ++i) slots += (m.gamepadSlots >> i) & 1;
    std::wstring s = std::format(L"{} · {} {}", L(L"ViGEmBus ready", L"ViGEmBus pronto"), slots, L(L"connected", L"conectado(s)"));
    if (detailed) {
        s += std::format(L" · {} {}, {} {}, {} {}", L(L"received", L"recebidos"), m.gamepadReceived, L(L"injected", L"injetados"),
                         m.gamepadInjected, L(L"rejected", L"rejeitados"), m.gamepadRejected);
    }
    return s;
}

}  // namespace orbit::host

namespace orbit::host {

std::wstring DirectP2pStatusText(const net::DirectView& d) {
    const std::wstring nat = platform::Utf8ToWide(net::DirectController::NatText(d.nat, CurrentLanguage() == Language::PortugueseBr));
    switch (d.state) {
        case net::DirectState::Preparing:
            if (!d.error.empty()) return std::format(L"{} · {}", platform::Utf8ToWide(d.error), L(L"retrying", L"tentando de novo"));
            return L(L"Preparing (STUN)…", L"Preparando (STUN)…");
        case net::DirectState::WaitingPeer:
            if (d.service) return std::format(L"{} · {}", L(L"Room published, waiting for the Client", L"Sala publicada, aguardando o Cliente"), nat);
            if (const int left = d.SecondsLeft(NowUs()); left > 0) {
                return std::format(L"{} ({}:{:02}) · {}", L(L"Waiting for the Client", L"Aguardando o Cliente"), left / 60, left % 60, nat);
            }
            return std::format(L"{} · {}", L(L"Waiting for the Client", L"Aguardando o Cliente"), nat);
        case net::DirectState::Punching: return L(L"Opening the direct path…", L"Abrindo o caminho direto…");
        case net::DirectState::Connected:
            return std::format(L"{} · UDP-GCM · MTU {} B · {}", L(L"Connected (Direct P2P)", L"Conectado (Direto P2P)"), d.payloadBudget, nat);
        case net::DirectState::Failed: return platform::Utf8ToWide(d.error.empty() ? std::string("Falha") : d.error);
        case net::DirectState::Cancelled: return L(L"Cancelled", L"Cancelado");
        default: return L(L"Inactive", L"Inativo");
    }
}

}  // namespace orbit::host

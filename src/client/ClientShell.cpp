#include "client/ClientShell.h"
#include "client/ReconnectPolicy.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <format>

#include "core/Clock.h"
#include "core/Locale.h"
#include "orbit/Version.h"
#include "core/Version.h"
#include "security/Crypto.h"
#include "security/Invitation.h"
#include "platform/Win32.h"

namespace orbit::client {

using ui::Color;
using ui::Font;
using ui::HAlign;
using ui::Icon;
using ui::Point;
using ui::Rect;
using ui::TextOptions;
using ui::TextStyle;
using ui::VAlign;
using ui::Weight;
namespace tk = ui::tokens;

const wchar_t* L(const wchar_t* en, const wchar_t* pt) noexcept {
    return CurrentLanguage() == Language::PortugueseBr ? pt : en;
}

namespace {

TextStyle T(float size, Weight w = Weight::Regular, Font f = Font::Text) { return {size, w, f}; }

std::wstring W(std::string_view s) { return platform::Utf8ToWide(s); }

bool InGameState(net::GameSessionState s) {
    return s == net::GameSessionState::LaunchingGame || s == net::GameSessionState::WaitingForGameWindow ||
           s == net::GameSessionState::Playing || s == net::GameSessionState::Paused;
}

std::wstring RelativeDay(std::int64_t unix) {
    if (unix <= 0) return L(L"Never", L"Nunca");
    const std::int64_t now = static_cast<std::int64_t>(::time(nullptr));
    const std::int64_t days = (now - unix) / 86400;
    if (days <= 0) return L(L"Today", L"Hoje");
    if (days == 1) return L(L"Yesterday", L"Ontem");
    return std::format(L"{} {}", days, L(L"days ago", L"dias atrás"));
}

std::wstring ErrorTitle(net::SessionError e) {
    switch (e) {
        case net::SessionError::LaunchFailed: return L(L"The game could not be started", L"Não foi possível iniciar o jogo");
        case net::SessionError::WindowTimeout: return L(L"The game window did not appear", L"A janela do jogo não apareceu");
        case net::SessionError::CaptureFailed: return L(L"The game window could not be captured", L"Não foi possível capturar a janela do jogo");
        case net::SessionError::GameExited: return L(L"The game was closed", L"O jogo foi fechado");
        case net::SessionError::GameCrashed: return L(L"The game stopped unexpectedly", L"O jogo parou inesperadamente");
        case net::SessionError::AudioUnavailable: return L(L"Game audio is unavailable", L"O áudio do jogo está indisponível");
        case net::SessionError::NotAuthorized: return L(L"This game is not authorized", L"Este jogo não está autorizado");
        case net::SessionError::StoppedByUser: return L(L"Session ended", L"Sessão encerrada");
        case net::SessionError::HostError: return L(L"The host reported an error", L"O host relatou um erro");
        case net::SessionError::WaitingForElevation:
            return L(L"Game requires administrator authorization on the host",
                     L"O jogo requer autorização de administrador no host");
        case net::SessionError::ElevationRefused:
            return L(L"Administrator authorization was refused on the host",
                     L"A autorização de administrador foi recusada no host");
        case net::SessionError::ElevatedGameUipi:
            return L(L"Elevated game detected (input restricted by Windows UIPI)",
                     L"Jogo elevado detectado (entrada restrita pelo UIPI do Windows)");
        default: return {};
    }
}

struct InputStateInfo {
    std::wstring title, detail;
    bool ok = false;
};

InputStateInfo DescribeInput(const ShellModel& m) {
    using S = net::InputState;
    InputStateInfo i;
    if (m.phase != ConnPhase::Connected) {
        i.title = L(L"Not connected", L"Desconectado");
        i.detail = L(L"Keyboard and mouse are forwarded only to an authorized game during a session.",
                     L"Teclado e mouse são encaminhados somente para um jogo autorizado durante uma sessão.");
        return i;
    }
    const S s = m.inputDiag ? m.inputDiag->state : (m.inputEnabled ? S::Active : S::Disabled);
    switch (s) {
        case S::Active:
            i.ok = true;
            i.title = L(L"Remote input enabled", L"Controle remoto habilitado");
            i.detail = m.mouseCaptured ? L(L"Mouse captured. Ctrl+Alt+M releases it.", L"Mouse capturado. Ctrl+Alt+M libera.")
                                       : L(L"Click the game to capture the mouse.", L"Clique no jogo para capturar o mouse.");
            break;
        case S::Disabled:
            i.title = L(L"Disabled by security policy", L"Desativado pela política de segurança");
            i.detail = L(L"On the host, enable \"Allow keyboard and mouse\" for this session.",
                         L"No host, ative \"Permitir teclado e mouse\" para esta sessão.");
            break;
        case S::WaitingForGame:
            i.title = L(L"Waiting for the game", L"Aguardando o jogo");
            i.detail = L(L"Input is delivered only to the authorized game window.",
                         L"A entrada é enviada somente para a janela do jogo autorizado.");
            break;
        case S::WaitingForFocus:
            i.title = L(L"Waiting for game focus on the host", L"Aguardando o foco do jogo no host");
            i.detail = L(L"Another window is in front of the game on the host. Bring the game to the front there.",
                         L"Outra janela está na frente do jogo no host. Traga o jogo para a frente lá.");
            break;
        case S::ClientForeground:
            i.title = L(L"Same-computer test: the Client has focus", L"Teste no mesmo PC: o Client está em foco");
            i.detail = L(L"Input only reaches the game while the game window is in front. On one PC the Client window is in "
                         L"front, so input is held back by design. Use a second computer to play.",
                         L"A entrada só chega ao jogo enquanto a janela do jogo está na frente. Em um único PC a janela do "
                         L"Client fica na frente, então a entrada é retida por segurança. Use um segundo computador para jogar.");
            break;
        case S::BlockedByWindows:
            i.title = L(L"Blocked by Windows", L"Bloqueado pelo Windows");
            i.detail = L(L"The game runs as administrator and the host does not, so Windows refuses simulated input. "
                         L"Start the game without administrator rights.",
                         L"O jogo está como administrador e o host não, então o Windows recusa a entrada simulada. "
                         L"Inicie o jogo sem privilégios de administrador.");
            break;
        case S::EmergencyStop:
            i.title = L(L"Stopped by the host", L"Interrompido pelo host");
            i.detail = L(L"The host user used the emergency stop. Only they can enable input again.",
                         L"O usuário do host usou a parada de emergência. Somente ele pode reativar a entrada.");
            break;
        case S::SecureDesktop:
            i.title = L(L"Host screen locked", L"Tela do host bloqueada");
            i.detail = L(L"The host shows the lock screen or a Windows security prompt.",
                         L"O host está na tela de bloqueio ou em um aviso de segurança do Windows.");
            break;
        case S::LockedByHost:
            i.title = L(L"Locked by Host", L"Bloqueado pelo Host");
            i.detail = L(L"The Host owner temporarily locked remote input while video and audio continue.",
                         L"O dono do Host bloqueou temporariamente o controle remoto enquanto vídeo e áudio continuam.");
            break;
        case S::SuspendedLocalActivity:
            i.title = L(L"Suspended due to local activity", L"Suspenso por uso local no Host");
            i.detail = L(L"Local keyboard or mouse activity on the Host temporarily paused remote input.",
                         L"Atividade local de teclado ou mouse no Host pausou temporariamente o controle remoto.");
            break;
    }
    return i;
}

std::wstring ProfileName(platform::StreamProfile p) {
    switch (p) {
        case platform::StreamProfile::Compatibility: return L(L"Compatibility", L"Compatibilidade");
        case platform::StreamProfile::Balanced: return L(L"Balanced", L"Equilibrado");
        default: return L(L"Custom", L"Personalizado");
    }
}

constexpr std::uint32_t kResW[] = {854, 1280, 1366, 1600, 1920, 2560, 3840};
constexpr std::uint32_t kResH[] = {480, 720, 768, 900, 1080, 1440, 2160};
constexpr std::uint32_t kFps[] = {30, 60, 90, 120, 144, 165, 240};
constexpr std::uint32_t kBitrates[] = {3000, 5000, 10000, 15000, 20000, 30000, 50000};

}  // namespace

std::wstring ClientShell::ShortcutLabel(OverlayShortcut s) {
    switch (s) {
        case OverlayShortcut::CtrlAltO: return L"Ctrl+Alt+O";
        case OverlayShortcut::F1: return L"F1";
        default: return L"Ctrl+Shift+O";
    }
}

std::wstring ClientShell::FullscreenShortcutLabel(FullscreenShortcut s) {
    switch (s) {
        case FullscreenShortcut::F11Only: return L"F11";
        case FullscreenShortcut::CtrlAltF: return L"Ctrl+Alt+F";
        default: return L"Alt+Enter / F11";
    }
}

bool ClientShell::StreamInputMode(const ShellModel& m) const noexcept {
    return page_ == Page::Stream && !overlayOpen_ && !quickOpen_ && m.gameState == net::GameSessionState::Playing;  // R7.0: + Quick Overlay
}

void ClientShell::Toast(std::wstring text, bool error, std::int64_t nowUs) {
    toast_ = std::move(text);
    toastError_ = error;
    toastUntilUs_ = nowUs + 6'000'000;
}

float ClientShell::PageHeader(ui::Ui& ui, const Rect& r, std::wstring_view title, std::wstring_view subtitle) {
    ui.Heading({r.x, r.y, r.w, 36}, title, tk::kTextHeadline);
    float y = r.y + 38;
    if (!subtitle.empty()) {
        ui.Label({r.x, y, r.w, 22}, subtitle, T(tk::kTextBody), ui.P().textMuted);
        y += 24;
    }
    return y + tk::kSpace5;
}

void ClientShell::DrawEmptyState(ui::Ui& ui, const Rect& r, Icon icon, std::wstring_view title, std::wstring_view body) {
    const auto& p = ui.P();
    const float w = std::min(r.w, 460.0f);
    const Rect box{r.x + (r.w - w) * 0.5f, r.y, w, 150};
    ui.Draw().FillCircle({box.Center().x, box.y + 30}, 28, p.accentSoft);
    ui.Draw().DrawIcon(icon, {box.Center().x - 14, box.y + 16, 28, 28}, p.accent);
    ui.Label({box.x, box.y + 70, box.w, 26}, title, T(tk::kTextSubtitle, Weight::Semibold), p.text, {HAlign::Center});
    ui.Label({box.x, box.y + 98, box.w, 44}, body, T(tk::kTextSmall), p.textMuted, {HAlign::Center, VAlign::Top, true, false});
}

void ClientShell::Draw(ui::Ui& ui, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const ui::Size vp = ui.Viewport();
    const std::int64_t now = ui.NowUs();

    // ---- automatic navigation & fullscreen lifecycle from session state ----------------
    if (m.gameState != lastGameState_) {
        if (InGameState(m.gameState) && page_ != Page::Stream) {
            pageBeforeStream_ = page_ == Page::Details ? Page::Library : page_;
            page_ = Page::Stream;
            overlayOpen_ = false;
            quickOpen_ = false;
            streamHintUntilUs_ = now + 5'000'000;
            if (settings_.autoFullscreen && !m.fullscreen) {
                out.requestedFullscreen = true;
                autoEnteredFullscreen_ = true;
            }
        } else if (!InGameState(m.gameState) && page_ == Page::Stream) {
            page_ = m.phase == ConnPhase::Connected ? Page::Library : Page::Home;
            overlayOpen_ = false;
            quickOpen_ = false;
            if (autoEnteredFullscreen_) {
                out.requestedFullscreen = false;
                autoEnteredFullscreen_ = false;
            }
            if (m.statusError != net::SessionError::None && m.statusError != net::SessionError::StoppedByUser) {
                Toast(ErrorTitle(m.statusError) + (m.statusDetail.empty() ? L"" : L"\n" + m.statusDetail), true, now);
            }
        }
        lastGameState_ = m.gameState;
    }
    if (m.phase != lastPhase_) {
        if (m.phase == ConnPhase::Connected && (page_ == Page::Computers || page_ == Page::Home)) page_ = Page::Library;
        if (m.phase == ConnPhase::Idle && lastPhase_ != ConnPhase::Idle && !m.connMessage.empty()) {
            Toast(m.connMessage, m.connMessageIsError, now);
        }
        if (m.phase == ConnPhase::Idle && page_ == Page::Stream) {
            page_ = Page::Home;
            if (autoEnteredFullscreen_) {
                out.requestedFullscreen = false;
                autoEnteredFullscreen_ = false;
            }
        }
        lastPhase_ = m.phase;
    }
    // ---- Host remote-input lock notifications (R4.3.2) ---------------------------------
    if (m.phase == ConnPhase::Connected) {
        const net::InputState curIn = m.inputDiag ? m.inputDiag->state
                                                  : (m.inputEnabled ? net::InputState::Active : net::InputState::Disabled);
        if (curIn != lastInputState_) {
            if (curIn == net::InputState::LockedByHost) {
                Toast(L(L"The Host has temporarily locked remote input.",
                        L"O Host bloqueou temporariamente o controle remoto."),
                      false, now);
            } else if (curIn == net::InputState::SuspendedLocalActivity) {
                Toast(L(L"Remote input suspended due to local activity on the Host.",
                        L"Controle remoto suspenso devido a atividade local no Host."),
                      false, now);
            } else if ((lastInputState_ == net::InputState::LockedByHost ||
                        lastInputState_ == net::InputState::SuspendedLocalActivity ||
                        lastInputState_ == net::InputState::WaitingForFocus) &&
                       curIn == net::InputState::Active) {
                Toast(L(L"Remote input is available again.",
                        L"O controle remoto está disponível novamente."),
                      false, now);
            }
            lastInputState_ = curIn;
        }
    } else {
        lastInputState_ = net::InputState::Disabled;
    }

    if (page_ == Page::Stream) {
        DrawStream(ui, m, out);
    } else {
        // Window background with a subtle top gradient.
        c.FillRoundVertical({0, 0, vp.w, std::min(vp.h, 360.0f)}, 0, p.bgGradientTop, p.bg);
        const bool autoCollapse = vp.w < tk::kSidebarAutoCollapseBelow;
        const bool collapsed = autoCollapse || settings_.sidebarCollapsed;
        const float sw = collapsed ? tk::kSidebarCollapsed : tk::kSidebarExpanded;
        DrawSidebar(ui, {0, 0, sw, vp.h}, m, out, collapsed);
        const float pad = vp.w - sw < tk::kCompactBelow ? tk::kPagePaddingCompact : tk::kPagePadding;
        const float cw = std::min(vp.w - sw - 2 * pad, tk::kMaxContentWidth);
        const Rect content{sw + pad, 0, std::max(200.0f, cw), vp.h};
        switch (page_) {
            case Page::Home: DrawHome(ui, content, m, out); break;
            case Page::Library: DrawLibrary(ui, content, m, out); break;
            case Page::Details: DrawDetails(ui, content, m, out); break;
            case Page::Computers: DrawComputers(ui, content, m, out); break;
            case Page::Settings: DrawSettings(ui, content, m, out); break;
            case Page::Diagnostics: DrawDiagnostics(ui, content, m, out); break;
            default: break;
        }
        if (ui.EscapePressed() && page_ == Page::Details) {
            ui.ConsumeEscape();
            page_ = Page::Library;
        }
    }
    if (confirmForget_) DrawForgetModal(ui, m, out);

    // ---- toast ---------------------------------------------------------------------------
    if (!toast_.empty() && now < toastUntilUs_) {
        const float w = std::min(vp.w - 32, 440.0f);
        const float h = c.Measure(toast_, T(tk::kTextSmall), w - 56, true).h + 28;
        const Rect r{vp.w - w - 16, vp.h - h - 16, w, h};
        c.FillRound(r.Offset(0, 2), tk::kRadiusMd, Color{0, 0, 0, 0.25f});
        c.FillRound(r, tk::kRadiusMd, p.surfaceRaised);
        c.StrokeRound(r, tk::kRadiusMd, toastError_ ? p.danger.WithAlpha(0.6f) : p.borderStrong);
        c.DrawIcon(toastError_ ? Icon::Alert : Icon::Info, {r.x + 14, r.y + 14, 18, 18}, toastError_ ? p.danger : p.info);
        ui.Label({r.x + 42, r.y + 12, r.w - 80, r.h - 24}, toast_, T(tk::kTextSmall), p.text, {HAlign::Left, VAlign::Top, true, false});
        if (ui.IconButton("toast-close", {r.Right() - 34, r.y + 8, 26, 26}, Icon::Close, L(L"Dismiss", L"Dispensar"))) {
            toastUntilUs_ = 0;
        }
        ui.RequestRedrawIn(static_cast<int>(std::min<std::int64_t>((toastUntilUs_ - now) / 1000 + 1, 6000)));
    }
}

void ClientShell::DrawSidebar(ui::Ui& ui, const Rect& r, const ShellModel& m, ShellActions& out, bool collapsed) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    c.FillRect(r, p.sidebar);
    c.FillRect({r.Right() - 1, r.y, 1, r.h}, p.border);
    float y = 18;
    c.DrawLogo({collapsed ? r.x + 18 : r.x + 20, y, 32, 32}, p.accent, p.text);
    if (!collapsed) {
        ui.Label({r.x + 62, y - 1, r.w - 70, 20}, L"OrbitStream", T(tk::kTextSubtitle, Weight::Semibold, Font::Display), p.text);
        ui.Label({r.x + 62, y + 18, r.w - 70, 16}, L"Client", T(tk::kTextCaption), p.textMuted);
    }
    y += 56;
    struct Nav {
        Page page;
        Icon icon;
        const wchar_t* en;
        const wchar_t* pt;
    };
    static constexpr Nav kNav[] = {
        {Page::Home, Icon::Home, L"Home", L"Início"},
        {Page::Library, Icon::Library, L"Library", L"Biblioteca"},
        {Page::Computers, Icon::Monitor, L"Computers", L"Computadores"},
        {Page::Settings, Icon::Settings, L"Settings", L"Configurações"},
        {Page::Diagnostics, Icon::Activity, L"Diagnostics", L"Diagnóstico"},
    };
    for (const auto& n : kNav) {
        const bool sel = page_ == n.page || (n.page == Page::Library && page_ == Page::Details);
        ui.PushId(static_cast<std::uint64_t>(n.page));
        if (ui.NavItem("nav", {r.x + 10, y, r.w - 20, 40}, n.icon, L(n.en, n.pt), sel, collapsed)) page_ = n.page;
        ui.PopId();
        y += 44;
    }

    // Connection status block at the bottom.
    float by = r.Bottom() - (collapsed ? 112 : 132);
    if (InGameState(m.gameState)) {
        if (ui.Button("nav-stream", {r.x + 10, by - 52, r.w - 20, 40}, collapsed ? L"" : L(L"Back to game", L"Voltar ao jogo"),
                      ui::ButtonKind::Primary, Icon::Play)) {
            page_ = Page::Stream;
        }
    }
    ui.Divider(r.x + 12, r.Right() - 12, by);
    by += 14;
    Color dot = p.textFaint;
    std::wstring status = L(L"Not connected", L"Desconectado");
    switch (m.phase) {
        case ConnPhase::Connected: dot = p.success; status = L(L"Connected", L"Conectado"); break;
        case ConnPhase::Connecting:
        case ConnPhase::Authenticating: dot = p.warning; status = L(L"Connecting…", L"Conectando…"); break;
        case ConnPhase::Reconnecting: dot = p.warning; status = L(L"Reconnecting…", L"Reconectando…"); break;
        default: break;
    }
    if (collapsed) {
        ui.StatusDot({r.x + r.w * 0.5f, by + 8}, dot);
    } else {
        ui.StatusDot({r.x + 24, by + 9}, dot);
        ui.Label({r.x + 38, by, r.w - 46, 18}, status, T(tk::kTextSmall, Weight::Semibold), p.text);
        if (m.phase != ConnPhase::Idle) {
            ui.Label({r.x + 38, by + 18, r.w - 46, 18}, m.hostName, T(tk::kTextCaption), p.textMuted);
        }
        ui.Label({r.x + 20, r.Bottom() - 64, r.w - 28, 16}, std::format(L"v{}", W(kVersionString)), T(tk::kTextCaption),
                 p.textFaint);
    }
    const Rect toggle{collapsed ? r.x + 16 : r.Right() - 46, r.Bottom() - 44, 36, 32};
    const bool autoCollapsed = ui.Viewport().w < tk::kSidebarAutoCollapseBelow;
    if (!autoCollapsed && ui.IconButton("sidebar-toggle", toggle, collapsed ? Icon::ChevronRight : Icon::ChevronLeft,
                                        collapsed ? L(L"Expand sidebar", L"Expandir menu lateral")
                                                  : L(L"Collapse sidebar", L"Recolher menu lateral"))) {
        settings_.sidebarCollapsed = !settings_.sidebarCollapsed;
        out.settingsChanged = true;
    }
}

void ClientShell::DrawConnectionCard(ui::Ui& ui, const Rect& r, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    c.FillRoundVertical(r, tk::kRadiusXl, p.accent.WithAlpha(0.20f).Mix(p.surface, 0.45f), p.surface);
    c.StrokeRound(r, tk::kRadiusXl, p.border);
    const Rect icon{r.x + 24, r.y + 24, 48, 48};
    c.FillRound(icon, tk::kRadiusLg, p.accentSoft);
    c.DrawIcon(Icon::Monitor, icon.Inset(12), p.accent);
    const float tx = icon.Right() + 18;
    const float tw = r.w - (tx - r.x) - 24;
    std::wstring title, sub;
    switch (m.phase) {
        case ConnPhase::Connected:
            title = std::format(L"{} {}", L(L"Connected to", L"Conectado a"), m.hostName);
            sub = InGameState(m.gameState) ? L(L"A game session is running.", L"Uma sessão de jogo está em andamento.")
                                           : L(L"Choose a game from the library to start playing.",
                                               L"Escolha um jogo na biblioteca para começar a jogar.");
            break;
        case ConnPhase::Connecting:
        case ConnPhase::Authenticating:
            title = std::format(L"{} {}", L(L"Connecting to", L"Conectando a"), m.hostName);
            sub = m.phase == ConnPhase::Authenticating
                      ? L(L"Waiting for the host. Its user may need to allow this device.",
                          L"Aguardando o host. O usuário dele pode precisar permitir este dispositivo.")
                      : L(L"Establishing a secure connection…", L"Estabelecendo uma conexão segura…");
            break;
        case ConnPhase::Reconnecting:
            title = L(L"Connection lost", L"Conexão perdida");
            // R7.0 auto-reconnect banner; "Cancelar" below stops it.
            sub = ReconnectBanner(m.reconnectAttempt, m.reconnectMax, CurrentLanguage() == Language::PortugueseBr);
            break;
        default:
            title = m.hosts.empty() ? L(L"Add your first computer", L"Adicione seu primeiro computador")
                                    : L(L"Not connected", L"Desconectado");
            sub = !m.connMessage.empty() ? m.connMessage
                  : m.hosts.empty()
                      ? L(L"On the gaming PC, open OrbitStream Host, start the server and copy the invitation.",
                          L"No PC de jogos, abra o OrbitStream Host, inicie o servidor e copie o convite.")
                      : L(L"Pick a saved computer to connect.", L"Escolha um computador salvo para conectar.");
            break;
    }
    ui.Label({tx, r.y + 22, tw, 28}, title, T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
    ui.Label({tx, r.y + 52, tw, 40}, sub, T(tk::kTextSmall), m.connMessageIsError && m.phase == ConnPhase::Idle ? p.danger : p.textMuted,
             {HAlign::Left, VAlign::Top, true, true});
    float bx = tx;
    const float by = r.Bottom() - 24 - tk::kControlH;
    auto button = [&](std::string_view id, std::wstring_view label, ui::ButtonKind kind, Icon icon) {
        const float w = c.Measure(label, T(tk::kTextBody, Weight::Semibold)).w + (icon != Icon::None ? 52 : 32);
        const bool clicked = ui.Button(id, {bx, by, w, tk::kControlH}, label, kind, icon);
        bx += w + tk::kSpace2;
        return clicked;
    };
    if (m.phase == ConnPhase::Connected) {
        if (InGameState(m.gameState)) {
            if (button("cc-game", L(L"Back to game", L"Voltar ao jogo"), ui::ButtonKind::Primary, Icon::Play)) page_ = Page::Stream;
        } else if (button("cc-lib", L(L"Open library", L"Abrir biblioteca"), ui::ButtonKind::Primary, Icon::Library)) {
            page_ = Page::Library;
        }
        if (button("cc-disc", L(L"Disconnect", L"Desconectar"), ui::ButtonKind::Secondary, Icon::Disconnect)) out.disconnect = true;
    } else if (m.phase != ConnPhase::Idle) {
        if (button("cc-cancel", L(L"Cancel", L"Cancelar"), ui::ButtonKind::Secondary, Icon::Close)) out.disconnect = true;
        ui.Spinner({r.Right() - 44, r.y + 44}, 14, p.accent);
    } else {
        if (!m.hosts.empty()) {
            const HostView& h = m.hosts.front();
            if (button("cc-connect", std::format(L"{} {}", L(L"Connect to", L"Conectar a"), h.name), ui::ButtonKind::Primary,
                       Icon::Link)) {
                ConnectSaved(h, out);
            }
        }
        if (button("cc-add", L(L"Add computer", L"Adicionar computador"),
                   m.hosts.empty() ? ui::ButtonKind::Primary : ui::ButtonKind::Secondary, Icon::Plus)) {
            page_ = Page::Computers;
        }
    }
}

float ClientShell::DrawGameGrid(ui::Ui& ui, const Rect& r, float y, const std::vector<const GameView*>& games,
                                const ShellModel& m, ShellActions& out, std::string_view idPrefix) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const float gap = tk::kSpace4;
    const int cols = std::max(1, static_cast<int>((r.w + gap) / (tk::kCardIdealWidth + gap)));
    const float cardW = std::min(tk::kCardMaxWidth * 1.4f, (r.w - gap * (cols - 1)) / cols);
    const float coverH = std::floor(cardW / tk::kCoverAspect);
    const float cardH = coverH + 52;
    const bool canPlay = m.phase == ConnPhase::Connected && m.gameState == net::GameSessionState::GameSelection;
    ui.PushId(idPrefix);
    for (std::size_t i = 0; i < games.size(); ++i) {
        const GameView& g = *games[i];
        const int col = static_cast<int>(i) % cols;
        const int row = static_cast<int>(i) / cols;
        const Rect card{r.x + col * (cardW + gap), y + row * (cardH + gap), cardW, cardH};
        if (card.Bottom() < 0 || card.y > ui.Viewport().h) continue;  // off screen: nothing to draw
        ui.PushId(g.id);
        if (ui.Card("card", card, g.title, selectedGame_ == g.id)) {
            selectedGame_ = g.id;
            page_ = Page::Details;
        }
        const Rect cover{card.x + 1, card.y + 1, card.w - 2, coverH};
        if (g.cover) c.Image(g.cover, cover, tk::kRadiusLg - 1);
        else ui.Placeholder(cover, g.title, tk::kRadiusLg - 1);
        ui.Label({card.x + 14, cover.Bottom() + 8, card.w - 28, 22}, g.title, T(tk::kTextBody, Weight::Semibold), p.text);
        const std::wstring sub = g.recentRank >= 0 ? L(L"Recently played", L"Jogado recentemente")
                                                   : (canPlay ? L(L"Ready to play", L"Pronto para jogar")
                                                              : L(L"Available on the host", L"Disponível no host"));
        ui.Label({card.x + 14, cover.Bottom() + 28, card.w - 28, 18}, sub, T(tk::kTextCaption), p.textMuted);
        const bool hot = card.Contains(ui.Mouse()) || ui.Focused(ui.Id("card")) || ui.Focused(ui.Id("play"));
        if (canPlay && hot) {
            const Rect play{cover.Right() - 52, cover.Bottom() - 52, 40, 40};
            if (ui.IconButton("play", play, Icon::Play, std::format(L"{} {}", L(L"Play", L"Jogar"), g.title),
                              ui::ButtonKind::Primary)) {
                out.launchGame = g.id;
            }
        }
        ui.PopId();
    }
    ui.PopId();
    const int rows = (static_cast<int>(games.size()) + cols - 1) / cols;
    return y + rows * (cardH + gap);
}

void ClientShell::DrawHome(ui::Ui& ui, const Rect& r, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("home", view);
    float y = tk::kSpace8 - off;
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Home", L"Início"),
                   L(L"Play your PC games on this computer: only the game is streamed.",
                     L"Jogue os jogos do seu PC neste computador: somente o jogo é transmitido."));
    if (m.phase == ConnPhase::Connected) {
        DrawConnectionCard(ui, {r.x, y, r.w, 156}, m, out);
        y += 156 + tk::kSpace8;
    } else {
        // Not connected: saved computers and the connection form side by side, nothing to navigate to.
        const bool twoCols = r.w > 900;
        const float formW = twoCols ? 380 : r.w;
        const float listW = twoCols ? r.w - formW - tk::kSpace6 : r.w;
        ui.Label({r.x, y, listW, 26}, L(L"Your computers", L"Seus computadores"), T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
        const float ly = DrawHostList(ui, r.x, y + 38, listW, m, out);
        const float fy = DrawConnectForm(ui, twoCols ? r.x + listW + tk::kSpace6 : r.x, twoCols ? y : ly + tk::kSpace4, formW, m, out);
        y = std::max(ly, fy) + tk::kSpace8;
    }

    // Continue playing: real history for this host only.
    std::vector<const GameView*> recent;
    for (const auto& g : m.games) {
        if (g.recentRank >= 0) recent.push_back(&g);
    }
    std::sort(recent.begin(), recent.end(), [](auto* a, auto* b) { return a->recentRank < b->recentRank; });
    if (recent.size() > 4) recent.resize(4);
    if (!recent.empty()) {
        ui.Label({r.x, y, r.w, 26}, L(L"Continue playing", L"Continuar jogando"), T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
        if (m.gamesFromCache) {
            ui.Label({r.x, y + 26, r.w, 18}, L(L"Connect to the host to play.", L"Conecte-se ao host para jogar."), T(tk::kTextSmall),
                     p.textMuted);
            y += 18;
        }
        y = DrawGameGrid(ui, r, y + 36, recent, m, out, "recent") + tk::kSpace6;
    }

    // Recommended configuration for this PC (from the real hardware probe).
    const auto& rec = m.recommendation;
    const Rect card{r.x, y, r.w, 112};
    ui.Panel(card, tk::kRadiusLg);
    c.DrawIcon(Icon::Cpu, {card.x + 22, card.y + 22, 22, 22}, p.accent);
    ui.Label({card.x + 56, card.y + 18, card.w - 80, 24},
             std::format(L"{}: {} · {}×{} · {} FPS", L(L"Recommended for this PC", L"Recomendado para este PC"),
                         ProfileName(rec.profile), rec.width, rec.height, rec.fps),
             T(tk::kTextSubtitle, Weight::Semibold), p.text);
    const std::wstring gpuLine =
        m.gpu.adapterName.empty() ? L(L"Graphics adapter unknown", L"Placa de vídeo desconhecida") : W(m.gpu.adapterName);
    ui.Label({card.x + 56, card.y + 44, card.w - 80, 20},
             std::format(L"{} · {}", gpuLine,
                         m.softwareDecode ? L(L"Software decoding (CPU)", L"Decodificação por software (CPU)")
                                          : L(L"Hardware H.264 decoding", L"Decodificação H.264 por hardware")),
             T(tk::kTextSmall), p.textMuted);
    if (ui.Link("home-diag", {card.x + 56, card.y + 72, 220, 22}, L(L"View diagnostics", L"Ver diagnóstico"), T(tk::kTextSmall, Weight::Semibold))) {
        page_ = Page::Diagnostics;
    }
    if (ui.Link("home-profile", {card.x + 290, card.y + 72, 220, 22}, L(L"Change profile", L"Alterar perfil"), T(tk::kTextSmall, Weight::Semibold))) {
        page_ = Page::Settings;
    }
    y += card.h + tk::kSpace8;
    ui.EndScroll(y + off);
}

void ClientShell::DrawLibrary(ui::Ui& ui, const Rect& r, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("library", view);
    float y = tk::kSpace8 - off;
    const std::wstring sub = m.phase == ConnPhase::Connected ? std::format(L"{} {}", L(L"Games authorized on", L"Jogos autorizados em"), m.hostName)
                                                             : L(L"Not connected", L"Desconectado");
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Library", L"Biblioteca"), sub);

    if (m.phase != ConnPhase::Connected && m.games.empty()) {
        DrawEmptyState(ui, {r.x, y + 40, r.w, 200}, Icon::Library, L(L"Connect to see your games", L"Conecte-se para ver seus jogos"),
                       L(L"The library shows only the games the host authorized for remote play.",
                         L"A biblioteca mostra somente os jogos que o host autorizou para jogar remotamente."));
        const float bw = 200;
        if (ui.Button("lib-go", {r.x + (r.w - bw) * 0.5f, y + 210, bw, tk::kControlH}, L(L"Go to Computers", L"Ir para Computadores"),
                      ui::ButtonKind::Primary, Icon::Monitor)) {
            page_ = Page::Computers;
        }
        ui.EndScroll(y + 280 + off);
        return;
    }

    // Toolbar: search + sort.
    const float searchW = std::min(360.0f, r.w * 0.55f);
    ui::FieldOptions fo;
    fo.leadingIcon = Icon::Search;
    fo.maxLength = 64;
    ui.TextField("lib-search", {r.x, y, searchW, tk::kControlH}, search_, L(L"Search games", L"Buscar jogos"),
                 L(L"Search games", L"Buscar jogos"), fo);
    static std::wstring sortOpts[2];
    sortOpts[0] = L"A–Z";
    sortOpts[1] = L(L"Recent", L"Recentes");
    const float segW = std::min(220.0f, r.w - searchW - tk::kSpace3);
    if (segW > 120) ui.Segmented("lib-sort", {r.Right() - segW, y, segW, tk::kControlH}, sortOpts, sort_, L(L"Sort", L"Ordenar"));
    y += tk::kControlH + tk::kSpace6;

    if (m.gameState != net::GameSessionState::GameSelection && m.phase == ConnPhase::Connected) {
        ui.Badge(r.x, y - 12, L(L"A game session is active: return to the library to start another game.",
                                L"Há uma sessão de jogo ativa: volte à biblioteca para iniciar outro jogo."),
                 p.warning, p.warning.WithAlpha(0.14f), Icon::Info);
        y += 24;
    }

    std::vector<const GameView*> list;
    std::wstring needle = search_;
    std::transform(needle.begin(), needle.end(), needle.begin(), ::towlower);
    for (const auto& g : m.games) {
        if (!needle.empty()) {
            std::wstring t = g.title;
            std::transform(t.begin(), t.end(), t.begin(), ::towlower);
            if (t.find(needle) == std::wstring::npos) continue;
        }
        list.push_back(&g);
    }
    std::stable_sort(list.begin(), list.end(), [&](const GameView* a, const GameView* b) {
        if (sort_ == 1) {
            const int ra = a->recentRank < 0 ? 1000 : a->recentRank, rb = b->recentRank < 0 ? 1000 : b->recentRank;
            if (ra != rb) return ra < rb;
        }
        return ::CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, a->title.c_str(), -1, b->title.c_str(), -1,
                                 nullptr, nullptr, 0) == CSTR_LESS_THAN;
    });
    if (m.games.empty()) {
        DrawEmptyState(ui, {r.x, y + 30, r.w, 200}, Icon::Library, L(L"No games authorized yet", L"Nenhum jogo autorizado ainda"),
                       L(L"On the host, add games to the library and enable them for remote play.",
                         L"No host, adicione jogos à biblioteca e habilite-os para jogar remotamente."));
        y += 240;
    } else if (list.empty()) {
        DrawEmptyState(ui, {r.x, y + 30, r.w, 200}, Icon::Search, L(L"No matching games", L"Nenhum jogo encontrado"),
                       L(L"Try another search.", L"Tente outra busca."));
        y += 240;
    } else {
        y = DrawGameGrid(ui, r, y, list, m, out, "lib");
    }
    ui.EndScroll(y + off + tk::kSpace8);
}

void ClientShell::DrawDetails(ui::Ui& ui, const Rect& r, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const GameView* g = nullptr;
    for (const auto& x : m.games) {
        if (x.id == selectedGame_) g = &x;
    }
    if (!g) {
        page_ = Page::Library;
        return;
    }
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("details", view);
    float y = tk::kSpace6 - off;
    if (ui.Button("det-back", {r.x, y, 120, tk::kControlSmallH}, L(L"Library", L"Biblioteca"), ui::ButtonKind::Ghost, Icon::ChevronLeft)) {
        page_ = Page::Library;
    }
    y += tk::kControlSmallH + tk::kSpace4;
    const float bannerH = std::clamp(r.w / tk::kCoverAspect, 180.0f, 360.0f);
    const Rect banner{r.x, y, r.w, bannerH};
    if (g->cover) c.Image(g->cover, banner, tk::kRadiusXl);
    else ui.Placeholder(banner, g->title, tk::kRadiusXl);
    c.FillRoundVertical({banner.x, banner.y + banner.h * 0.45f, banner.w, banner.h * 0.55f}, tk::kRadiusXl, Color{0, 0, 0, 0},
                        Color{0.02f, 0.03f, 0.05f, 0.82f});
    ui.Label({banner.x + 28, banner.Bottom() - 70, banner.w - 56, 40}, g->title,
             T(tk::kTextDisplay, Weight::Semibold, Font::Display), Color{1, 1, 1, 1});
    y += bannerH + tk::kSpace6;

    const bool canPlay = m.phase == ConnPhase::Connected && m.gameState == net::GameSessionState::GameSelection;
    float bx = r.x;
    if (ui.Button("det-play", {bx, y, 168, tk::kControlLargeH}, L(L"Play", L"Jogar"), ui::ButtonKind::Primary, Icon::Play, canPlay)) {
        out.launchGame = g->id;
    }
    bx += 168 + tk::kSpace4;
    const std::wstring avail = canPlay ? L(L"Ready to play", L"Pronto para jogar")
                               : m.phase != ConnPhase::Connected ? L(L"Connect to the host to play", L"Conecte-se ao host para jogar")
                                                                 : L(L"Another session is active", L"Outra sessão está ativa");
    ui.Badge(bx, y + 10, avail, canPlay ? p.success : p.warning, (canPlay ? p.success : p.warning).WithAlpha(0.14f),
             canPlay ? Icon::Check : Icon::Info);
    y += tk::kControlLargeH + tk::kSpace8;

    const float colGap = tk::kSpace6;
    const bool twoCols = r.w > 760;
    const float colW = twoCols ? (r.w - colGap) * 0.5f : r.w;
    auto section = [&](Rect box, std::wstring_view title, const std::vector<std::pair<std::wstring, std::wstring>>& rows) {
        box.h = 52 + rows.size() * 30.0f;
        ui.Panel(box);
        ui.Label({box.x + 20, box.y + 16, box.w - 40, 22}, title, T(tk::kTextSubtitle, Weight::Semibold), p.text);
        float ry = box.y + 48;
        for (const auto& [k, v] : rows) {
            ui.Label({box.x + 20, ry, box.w * 0.45f, 22}, k, T(tk::kTextSmall), p.textMuted);
            ui.Label({box.x + box.w * 0.45f, ry, box.w * 0.55f - 20, 22}, v, T(tk::kTextSmall, Weight::Semibold), p.text);
            ry += 30;
        }
        return box.h;
    };
    std::vector<std::pair<std::wstring, std::wstring>> stream;
    const auto& rec = m.recommendation;
    std::wstring prof;
    switch (settings_.profile) {
        case ProfileChoice::Compatibility: prof = L(L"Compatibility (720p · 30 FPS)", L"Compatibilidade (720p · 30 FPS)"); break;
        case ProfileChoice::Balanced: prof = L(L"Balanced (1080p · 60 FPS)", L"Equilibrado (1080p · 60 FPS)"); break;
        case ProfileChoice::Custom:
            prof = std::format(L"{} ({}p · {} FPS)", L(L"Custom", L"Personalizado"), settings_.customHeight, settings_.customFps);
            break;
        default: prof = std::format(L"{} — {}", L(L"Automatic", L"Automático"), ProfileName(rec.profile)); break;
    }
    stream.push_back({L(L"Client profile", L"Perfil do cliente"), prof});
    if (m.phase == ConnPhase::Connected && m.streamConfig.width) {
        stream.push_back({L(L"Host stream settings", L"Configuração do host"),
                          std::format(L"{}×{} · {} FPS · {:.0f} Mbps", m.streamConfig.width, m.streamConfig.height, m.streamConfig.fps,
                                      m.streamConfig.bitrateKbps / 1000.0)});
    }
    stream.push_back({L(L"Decoding", L"Decodificação"),
                      m.softwareDecode ? L(L"Software (CPU)", L"Software (CPU)") : L(L"Hardware (GPU)", L"Hardware (GPU)")});
    const float h1 = section({r.x, y, colW, 0}, L(L"Stream", L"Transmissão"), stream);
    std::vector<std::pair<std::wstring, std::wstring>> compat = {
        {L(L"Captured", L"Capturado"), L(L"Only this game's window", L"Somente a janela deste jogo")},
        {L(L"Audio", L"Áudio"), L(L"Only this game's audio", L"Somente o áudio deste jogo")},
        {L(L"Microphone", L"Microfone"), L(L"Never transmitted", L"Nunca transmitido")},
        {L(L"Keyboard and mouse", L"Teclado e mouse"), L(L"Needs the host's permission", L"Requer permissão do host")},
    };
    const float h2 = section({twoCols ? r.x + colW + colGap : r.x, twoCols ? y : y + h1 + colGap, colW, 0},
                             L(L"Privacy and compatibility", L"Privacidade e compatibilidade"), compat);
    y += twoCols ? std::max(h1, h2) : h1 + colGap + h2;
    ui.EndScroll(y + off + tk::kSpace8);
}

void ClientShell::ConnectSaved(const HostView& h, ShellActions& out) {
    ConnectRequest req{h.address, std::to_string(h.port), {}, {}, {}};
    if (h.direct && !h.OneClickDirect()) {  // Mode A: the Host has to generate a new code; open the form ready for it
        page_ = Page::Computers;
        advancedOpen_ = directMode_ = true;
        p2pOffer_.clear();
        friendly_ = h.name;
        Toast(L(L"Paste a new P2P code from the Host to connect.", L"Cole um código P2P novo do Host para conectar."), false, NowUs());
        return;
    }
    if (h.direct) {
        req.direct = true;
        req.p2pOffer = h.room;
        req.p2pUrl = h.rendezvousUrl;
        req.fingerprint = h.fingerprintHex;  // the room must still belong to this Host
    }
    out.connect = std::move(req);
}

std::wstring ClientP2pStatusText(const net::DirectView& d, std::int64_t nowUs) {
    const int left = d.SecondsLeft(nowUs);
    const std::wstring clock = std::format(L"{}:{:02}", left / 60, left % 60);
    switch (d.state) {
        case net::DirectState::Preparing:
            return d.viaRendezvous && left > 0 ? std::format(L"{} — {}", L(L"Looking for the Host in the room", L"Procurando o Host na sala"), clock)
                                               : std::wstring(L(L"Preparing the direct path (STUN)…", L"Preparando o caminho direto (STUN)…"));
        case net::DirectState::Punching:
            if (d.viaRendezvous) return std::format(L"{} — {}", L(L"Opening the direct path", L"Abrindo o caminho direto"), clock);
            return std::format(L"{} {}", L(L"Copy your answer below and paste it on the Host. Time left:",
                                           L"Copie a sua resposta e cole no Host. Tempo restante:"), clock);
        default: return {};
    }
}

net::ClientPreferencesMsg StreamPreferences(const ClientSettings& s, const platform::ProfileRecommendation& rec, std::uint32_t displayW,
                                            std::uint32_t displayH) noexcept {
    net::ClientPreferencesMsg p;
    const std::uint32_t fps = RequestedFps(s);
    // More frames need more bits, not proportionally: 15 Mbps at 60 becomes 20 at 90 and 25 at 120.
    auto scaled = [&](std::uint32_t kbps60) { return fps >= 120 ? std::min(kbps60 * 5 / 3, 50'000u) : fps >= 90 ? std::min(kbps60 * 4 / 3, 50'000u) : kbps60; };
    auto fixed = [&](std::uint32_t w, std::uint32_t h, std::uint32_t kbps) {
        p.maxWidth = p.requestedWidth = static_cast<std::uint16_t>(w);
        p.maxHeight = p.requestedHeight = static_cast<std::uint16_t>(h);
        p.maxFps = p.requestedFps = static_cast<std::uint16_t>(fps);
        p.maxBitrateKbps = p.requestedBitrateKbps = kbps;
    };
    switch (s.profile) {
        case ProfileChoice::Compatibility: fixed(1280, 720, 5000); break;
        case ProfileChoice::Balanced: fixed(1920, 1080, scaled(15000)); break;
        case ProfileChoice::HighQuality: fixed(2560, 1440, scaled(30000)); break;
        case ProfileChoice::Competitive: fixed(1920, 1080, 25000); break;
        case ProfileChoice::Custom: fixed(s.customWidth, s.customHeight, s.customBitrateKbps); break;
        default: {
            // Automatic: request Client display resolution when enabled, bounded by hardware recommendation.
            const bool compat = rec.profile == platform::StreamProfile::Compatibility;
            const bool high = fps > 60 && !compat;  // a PC limited to 720p30 stays there
            if (s.useClientDisplayResolution && displayW >= 640 && displayH >= 480) {
                p.requestedWidth = static_cast<std::uint16_t>(displayW & ~1u);
                p.requestedHeight = static_cast<std::uint16_t>(displayH & ~1u);
                p.requestedFps = static_cast<std::uint16_t>(high ? fps : rec.fps);
                p.requestedBitrateKbps = high ? scaled(rec.bitrateKbps) : rec.bitrateKbps;
            } else if (high) {
                p.requestedFps = static_cast<std::uint16_t>(fps);
                p.requestedBitrateKbps = scaled(rec.bitrateKbps);
            }
            if (compat) {
                p.maxWidth = static_cast<std::uint16_t>(rec.width);
                p.maxHeight = static_cast<std::uint16_t>(rec.height);
                p.maxFps = static_cast<std::uint16_t>(rec.fps);
                p.maxBitrateKbps = rec.bitrateKbps;
            }
            break;
        }
    }
    return p;
}

std::wstring FpsAboveDisplayHint(std::uint32_t fps, std::uint32_t displayHz) {
    if (displayHz == 0 || fps <= displayHz + 1) return {};  // 59 / 119 Hz are 59.94 / 119.88
    return CurrentLanguage() == Language::PortugueseBr
               ? std::format(L"Monitor atual em {} Hz — {} FPS reduz latência, mas exige mais do decodificador", displayHz, fps)
               : std::format(L"Display running at {} Hz — {} FPS lowers latency but asks more of the decoder", displayHz, fps);
}

bool DecodeBacklogDetector::Update(const Sample& s, std::int64_t nowUs) noexcept {
    const double t = 1000.0 / std::max<std::uint32_t>(s.fps, 24);
    if (!seeded_ || s.drops < drops_) {
        seeded_ = true;
        drops_ = s.drops;
    }
    if (s.drops > drops_) {
        // One burst is not a backlog: drops count only when they keep happening.
        if (lastDropUs_ == 0 || nowUs - lastDropUs_ > 1'500'000) dropsSinceUs_ = nowUs;
        lastDropUs_ = nowUs;
        drops_ = s.drops;
    }
    const bool dropping = lastDropUs_ != 0 && nowUs - lastDropUs_ <= 1'500'000 && lastDropUs_ > dropsSinceUs_;
    const double limitMs = s.fps >= 90 ? std::min(6.0 * 120.0 / s.fps, 0.72 * t) : 0.72 * t;  // 6 ms at 120 fps
    const bool slow = s.decodeMs > limitMs || s.queueMs > 2.0 * t || (s.receivedFps > 20 && s.decodedFps < 0.85 * s.receivedFps);
    if (slow || dropping) {
        if (badSinceUs_ == 0) badSinceUs_ = nowUs;
        lastBadUs_ = nowUs;
        if (nowUs - badSinceUs_ >= 2'000'000) active_ = true;
    } else {
        if (nowUs - lastBadUs_ > 500'000) badSinceUs_ = 0;
        if (active_ && nowUs - lastBadUs_ >= 3'000'000) active_ = false;
    }
    return active_;
}

float ClientShell::DrawHostList(ui::Ui& ui, float x, float y, float w, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    float ly = y;
    if (m.hosts.empty()) {
        ui.Panel({x, ly, w, 150});
        DrawEmptyState(ui, {x, ly + 16, w, 130}, Icon::Monitor, L(L"No saved computers", L"Nenhum computador salvo"),
                       L(L"Paste the invitation from the host to add one.", L"Cole o convite do host para adicionar um."));
        return ly + 150 + tk::kSpace4;
    }
    for (std::size_t i = 0; i < m.hosts.size(); ++i) {
        const auto& h = m.hosts[i];
        const Rect card{x, ly, w, 104};
        ui.PushId(static_cast<std::uint64_t>(i) + 1000);
        ui.Panel(card, tk::kRadiusLg);
        if (h.current) c.StrokeRound(card, tk::kRadiusLg, p.accent, 1.6f);
        const Rect ic{card.x + 18, card.y + 18, 40, 40};
        c.FillRound(ic, tk::kRadiusMd, p.accentSoft);
        c.DrawIcon(Icon::Monitor, ic.Inset(10), p.accent);
        const float btnW = 132;
        const float textW = card.w - (ic.Right() + 14 - card.x) - btnW - 30;
        ui.Label({ic.Right() + 14, card.y + 16, textW, 22}, h.name, T(tk::kTextSubtitle, Weight::Semibold), p.text);
        ui.Label({ic.Right() + 14, card.y + 40, textW, 18},
                 std::format(L"{} · {} {}", h.direct ? std::wstring(L(L"Direct P2P", L"Direto P2P")) : std::format(L"{}:{}", W(h.address), h.port), L(L"last connection", L"última conexão"), RelativeDay(h.lastConnectedUnix)),
                 T(tk::kTextCaption), p.textMuted);
        float bx = ic.Right() + 14;
        const float maxBx = card.Right() - btnW - 30;
        auto badge = [&](std::wstring_view t, Color fg, Color bg, Icon icon) {
            if (bx + ui.BadgeWidth(t, icon) > maxBx) return;
            bx += ui.Badge(bx, card.y + 66, t, fg, bg, icon) + 6;
        };
        // TLS: the host certificate fingerprint is pinned; a different identity is never accepted silently.
        if (!h.fingerprintHex.empty()) badge(L(L"TLS identity pinned", L"Identidade TLS fixada"), p.success, p.success.WithAlpha(0.14f), Icon::Lock);
        if (h.paired) badge(L(L"Paired", L"Pareado"), p.success, p.success.WithAlpha(0.14f), Icon::Check);
        else badge(L(L"Code needed", L"Código necessário"), p.warning, p.warning.WithAlpha(0.14f), Icon::Key);
        if (h.OneClickDirect()) badge(L(L"One click", L"1 clique"), p.accent, p.accentSoft, Icon::Link);
        else if (h.direct) badge(L(L"New code each time", L"Código a cada conexão"), p.textMuted, p.accentSoft, Icon::Link);
        if (h.current && m.phase == ConnPhase::Connected) badge(L(L"Connected", L"Conectado"), p.accent, p.accentSoft, Icon::Check);
        const Rect primary{card.Right() - btnW - 18, card.y + 18, btnW, tk::kControlH};
        if (h.current && m.phase != ConnPhase::Idle) {
            if (ui.Button("disc", primary, L(L"Disconnect", L"Desconectar"), ui::ButtonKind::Secondary, Icon::Disconnect)) out.disconnect = true;
        } else if (ui.Button("conn", primary, L(L"Connect", L"Conectar"), ui::ButtonKind::Primary, Icon::Link, m.phase == ConnPhase::Idle)) {
            ConnectSaved(h, out);
        }
        if (ui.Button("forget", {primary.x, primary.Bottom() + 8, btnW, tk::kControlSmallH}, L(L"Forget", L"Esquecer"), ui::ButtonKind::Ghost,
                      Icon::Trash, !(h.current && m.phase != ConnPhase::Idle))) {
            confirmForget_ = std::make_pair(h.address, h.port);
        }
        ui.PopId();
        ly += card.h + tk::kSpace3;
    }
    return ly;
}

namespace {

std::wstring CheckText(CheckState s) {
    switch (s) {
        case CheckState::Running: return L(L"checking…", L"verificando…");
        case CheckState::Ok: return L(L"OK", L"OK");
        case CheckState::Failed: return L(L"failed", L"falhou");
        case CheckState::Skipped: return L(L"not verified", L"não verificado");
        default: return L"—";
    }
}

// One line per step of the last attempt: "TCP ✓ · TLS ✓ · Identity ✓ · Pairing ✗".
std::wstring StepsLine(const ConnReport& r) {
    auto mark = [](CheckState s) -> std::wstring {
        switch (s) {
            case CheckState::Ok: return L"✓";
            case CheckState::Failed: return L"✗";
            case CheckState::Running: return L"…";
            case CheckState::Skipped: return L"–";
            default: return L"·";
        }
    };
    return std::format(L"TCP {} · TLS {} · {} {} · {} {}", mark(r.tcp), mark(r.tls), L(L"Identity", L"Identidade"), mark(r.identity),
                       L(L"Pairing", L"Pareamento"), r.test ? std::wstring(L"–") : mark(r.pairing));
}

}  // namespace

std::wstring InvitationSummary(std::wstring_view typed, bool* ok) {
    if (ok) *ok = false;
    std::wstring t(typed);
    while (!t.empty() && std::iswspace(t.front())) t.erase(t.begin());
    while (!t.empty() && std::iswspace(t.back())) t.pop_back();
    if (t.empty()) return {};
    const std::string u = platform::WideToUtf8(t);
    if (u.size() >= 8 && (u.starts_with("orbit://") || u.starts_with("ORBIT://") || u.starts_with("Orbit://"))) {
        const auto c = security::CheckInvitation(u);
        switch (c.problem) {
            case security::InvitationProblem::None: {
                if (ok) *ok = true;
                const auto& fp = c.invitation.fingerprintHex;
                return std::format(L"{} {}:{} · {} {}…{}", L(L"Destination", L"Destino"), platform::Utf8ToWide(c.invitation.address), c.invitation.port,
                                   L(L"TLS identity", L"identidade TLS"), platform::Utf8ToWide(fp.substr(0, 4)), platform::Utf8ToWide(fp.substr(60)));
            }
            case security::InvitationProblem::MissingPort: return L(L"Incomplete invitation: the port is missing.", L"Convite incompleto: falta a porta.");
            case security::InvitationProblem::BadAddress: return L(L"Invalid invitation: the address is not valid.", L"Convite inválido: o endereço não é válido.");
            case security::InvitationProblem::BadPort: return L(L"Invalid invitation: the port must be 1024–65535.", L"Convite inválido: a porta deve ser 1024–65535.");
            case security::InvitationProblem::MissingFingerprint:
                return L(L"Incomplete invitation: the TLS fingerprint (/pair?fp=…) is missing. Copy it again on the host.",
                         L"Convite incompleto: falta a impressão digital TLS (/pair?fp=…). Copie de novo no host.");
            case security::InvitationProblem::BadFingerprint:
                return L(L"Incomplete invitation: the TLS fingerprint must have 64 hex characters. Copy it again on the host.",
                         L"Convite incompleto: a impressão digital TLS deve ter 64 caracteres hexadecimais. Copie de novo no host.");
            default: return L(L"This is not an OrbitStream invitation.", L"Isto não é um convite do OrbitStream.");
        }
    }
    if (ok) *ok = true;
    return std::format(L"{} {} · {}", L(L"Address", L"Endereço"), t,
                       L(L"identity checked only if this computer is saved (or with the invitation)",
                         L"identidade verificada só se este computador estiver salvo (ou com o convite)"));
}

std::wstring PairingCodeHint(std::wstring_view typed, bool* ok) {
    if (ok) *ok = false;
    const auto c = security::CheckSessionCode(platform::WideToUtf8(typed));
    switch (c.problem) {
        case security::SessionCodeProblem::Empty:
            if (ok) *ok = true;  // empty is fine: paired computers need no code
            return L(L"Only for the first connection: 24 letters/digits shown on the host.",
                     L"Só na primeira conexão: 24 letras/números exibidos no host.");
        case security::SessionCodeProblem::None:
            if (ok) *ok = true;
            return L(L"Complete code (24 characters).", L"Código completo (24 caracteres).");
        case security::SessionCodeProblem::TooShort:
        case security::SessionCodeProblem::TooLong:
            return std::format(L"{} {}/24 {}", L(L"The code has", L"O código tem"), c.count,
                               L(L"characters — copy the complete code on the host.", L"caracteres — copie o código completo no host."));
        case security::SessionCodeProblem::InvalidCharacter:
            return L(L"Only letters, digits, dashes and spaces are allowed (the letters U, I, L and O are not used).",
                     L"Só letras, números, hífens e espaços são permitidos (as letras U, I, L e O não são usadas).");
    }
    return {};
}

std::vector<std::pair<std::wstring, std::wstring>> ClientConnectionRows(const ConnReport& r) {
    std::vector<std::pair<std::wstring, std::wstring>> rows;
    if (r.attempts == 0 && r.address.empty()) {
        rows.emplace_back(L(L"Status", L"Status"), L(L"No connection attempt yet", L"Nenhuma tentativa de conexão ainda"));
        return rows;
    }
    rows.emplace_back(L(L"Destination", L"Destino"), r.address.empty() ? std::wstring(L"—") : platform::Utf8ToWide(r.address));
    rows.emplace_back(L(L"Port", L"Porta"), r.port ? std::format(L"{}", r.port) : std::wstring(L"—"));
    rows.emplace_back(L(L"Kind", L"Tipo"), r.test ? L(L"Connection test (no stream)", L"Teste de conexão (sem transmissão)")
                                                  : L(L"Connection", L"Conexão"));
    rows.emplace_back(L(L"TCP connection", L"Conexão TCP"), CheckText(r.tcp));
    rows.emplace_back(L(L"TLS encryption", L"Criptografia TLS"),
                      r.tlsVersion.empty() ? CheckText(r.tls)
                                           : std::format(L"{} · {}", CheckText(r.tls), platform::Utf8ToWide(r.tlsVersion)));
    rows.emplace_back(L(L"Host certificate", L"Certificado do host"),
                      r.fingerprintShort.empty()
                          ? CheckText(r.identity)
                          : std::format(L"{} · SHA-256 {}", CheckText(r.identity), platform::Utf8ToWide(r.fingerprintShort)));
    rows.emplace_back(L(L"Trusted Host identity", L"Identidade confiável do Host"),
                      r.identity == CheckState::Ok
                          ? (r.trustedHostKnown ? L(L"Verified against saved trusted Host", L"Verificada contra Host confiável salvo")
                                                : L(L"Verified against expected fingerprint", L"Verificada pela impressão digital esperada"))
                          : (r.identity == CheckState::Failed
                                 ? L(L"Changed or mismatched — connection blocked", L"Alterada ou divergente — conexão bloqueada")
                                 : CheckText(r.identity)));
    rows.emplace_back(L(L"Device pairing", L"Pareamento do dispositivo"),
                      r.test ? std::wstring(L(L"not part of the test", L"fora do teste"))
                             : (r.pairing == CheckState::Ok
                                    ? (r.usedDeviceCredential
                                           ? L(L"Paired device credential (mutual HMAC)", L"Credencial de dispositivo pareado (HMAC mútuo)")
                                           : L(L"First-time pairing code verified", L"Código de pareamento inicial verificado"))
                                    : CheckText(r.pairing)));
    rows.emplace_back(L(L"Authentication", L"Autenticação"),
                      r.test ? std::wstring(L(L"not run (connection test only)", L"não executada (apenas teste)"))
                             : (r.pairing == CheckState::Ok
                                    ? L(L"Authenticated", L"Autenticado")
                                    : CheckText(r.pairing)));
    rows.emplace_back(L(L"Attempts", L"Tentativas"), std::format(L"{}", r.attempts));
    rows.emplace_back(L(L"Last error", L"Último erro"), r.error.Empty() ? std::wstring(L(L"none", L"nenhum")) : FailureTitle(r.error.kind));
    if (!r.error.Empty()) rows.emplace_back(L(L"Details", L"Detalhes"), TechnicalDetails(r.error, r.attempts));
    return rows;
}

std::wstring ClientConnectionSummary(const ConnReport& r) {
    std::wstring s = std::format(L"OrbitStream Client — {}\r\n", L(L"connection diagnostics", L"diagnóstico de conexão"));
    auto sanitized = r;
    sanitized.error.technical.clear();
    for (const auto& [k, v] : ClientConnectionRows(sanitized)) s += std::format(L"{}: {}\r\n", k, v);
    return s;
}

float ClientShell::ConnectFormHeight(
const ShellModel& m) const noexcept {
    const bool busy = m.phase == ConnPhase::Connecting || m.phase == ConnPhase::Authenticating || m.phase == ConnPhase::Reconnecting;
    const bool hasReport = busy || m.conn.attempts > 0 || !m.conn.error.Empty() || !m.connMessage.empty();
    return 18 + 30 + 44 + 3 * (20 + tk::kControlH + tk::kSpace3) + 2 * 20 + tk::kControlSmallH + tk::kSpace2 +
           (advancedOpen_ ? (tk::kControlH + tk::kSpace3) + (directMode_ ? 3 : 2) * (20 + tk::kControlH + tk::kSpace3) : 0) + (hasReport ? 22.0f + 58 : 0) +
           (!m.conn.error.Empty() ? 26.0f + (detailsOpen_ ? 62 : 0) : 0) + tk::kControlH + 20;
}

float ClientShell::DrawConnectForm(ui::Ui& ui, float fx, float fy, float formW, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    const float formH = ConnectFormHeight(m);
    ui.Panel({fx, fy, formW, formH}, tk::kRadiusLg);
    const float ix = fx + 20, iw = formW - 40;
    float iy = fy + 18;
    ui.Label({ix, iy, iw, 24}, L(L"Connect to a computer", L"Conectar a um computador"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    iy += 30;
    ui.Label({ix, iy, iw, 36},
             L(L"On the host's Dashboard: Start hosting, then Copy the invitation and Show the code.",
               L"No Painel do host: Iniciar transmissão, depois Copiar o convite e Mostrar o código."),
             T(tk::kTextSmall), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    iy += 44;
    auto field = [&](std::string_view id, std::wstring_view label, std::wstring& value, std::wstring_view placeholder, ui::FieldOptions fo = {}) {
        ui.Label({ix, iy, iw, 18}, label, T(tk::kTextCaption, Weight::Semibold), p.textMuted);
        iy += 20;
        const bool changed = ui.TextField(id, {ix, iy, iw, tk::kControlH}, value, placeholder, label, fo);
        iy += tk::kControlH + tk::kSpace3;
        return changed;
    };
    auto hint = [&](std::wstring_view text, bool good) {
        ui.Label({ix, iy - tk::kSpace3 + 2, iw, 18}, text, T(tk::kTextCaption), good ? p.textMuted : p.warning);
        iy += 20;
    };
    ui::FieldOptions inviteOpt;
    inviteOpt.mono = true;
    inviteOpt.leadingIcon = Icon::Link;
    inviteOpt.maxLength = 200;
    field("add-invite", L(L"Invitation (orbit://…) or saved address", L"Convite (orbit://…) ou endereço salvo"), invite_, L"orbit://…", inviteOpt);
    bool inviteOk = false;
    {
        const std::wstring s = InvitationSummary(invite_, &inviteOk);
        hint(s.empty() ? L(L"Paste the invitation copied from the host.", L"Cole o convite copiado do host.") : s, inviteOk || s.empty());
    }
    ui::FieldOptions codeOpt;
    codeOpt.mono = true;
    codeOpt.maxLength = 40;  // 24 characters + 5 dashes, with room for spaces from a paste (R4.1 cut it at 24)
    if (field("add-code", L(L"Pairing code (first time only)", L"Código de pareamento (só na primeira vez)"), code_,
              platform::Utf8ToWide(security::kSessionCodePlaceholder), codeOpt)) {
        // A complete code is shown in its canonical form (upper case, groups of four).
        auto c = security::CheckSessionCode(platform::WideToUtf8(code_));
        if (c.problem == security::SessionCodeProblem::None && platform::Utf8ToWide(c.canonical) != code_) code_ = platform::Utf8ToWide(c.canonical);
        security::SecureZero(c.canonical.data(), c.canonical.size());
    }
    bool codeOk = false;
    {
        const std::wstring h = PairingCodeHint(code_, &codeOk);
        hint(h, codeOk);
    }
    ui::FieldOptions nameOpt;
    nameOpt.maxLength = 40;
    field("add-name", L(L"Name (optional)", L"Nome (opcional)"), friendly_, L(L"Living room PC", L"PC da sala"), nameOpt);
    if (ui.Button("add-adv", {ix, iy, iw, tk::kControlSmallH},
                  advancedOpen_ ? L(L"Hide advanced", L"Ocultar avançado") : L(L"Advanced (manual address)", L"Avançado (endereço manual)"),
                  ui::ButtonKind::Ghost, advancedOpen_ ? Icon::ChevronDown : Icon::ChevronRight)) {
        advancedOpen_ = !advancedOpen_;
    }
    iy += tk::kControlSmallH + tk::kSpace2;
    if (advancedOpen_) {
        ui::FieldOptions mono;
        mono.mono = true;
        {  // R8.0: connection mode
            static std::wstring modes[2];
            modes[0] = L(L"IP / LAN / Tailscale", L"IP / LAN / Tailscale");
            modes[1] = L(L"Direct P2P (no VPN)", L"Direto P2P (sem VPN)");
            int mode = directMode_ ? 1 : 0;
            if (ui.Segmented("add-mode", {ix, iy, iw, tk::kControlH}, modes, mode, L(L"Connection mode", L"Modo de conexão"))) directMode_ = mode == 1;
            iy += tk::kControlH + tk::kSpace3;
        }
        if (directMode_) {
            ui.Label({ix, iy, iw, 18}, L(L"Host P2P code (OSO1-…) or room code", L"Código P2P do Host (OSO1-…) ou código da sala"), T(tk::kTextCaption, Weight::Semibold), p.textMuted);
            iy += 20;
            mono.maxLength = 400;
            if (ui.TextField("p2p-offer", {ix, iy, iw - 108, tk::kControlH}, p2pOffer_, L"OSO1-…", L(L"Host P2P code", L"Código P2P do Host"), mono)) {
                p2pOffer_ = platform::Utf8ToWide(net::NormalizePastedP2p(platform::WideToUtf8(p2pOffer_)));
            }
            if (ui.Button("p2p-offer-paste", {ix + iw - 100, iy, 100, tk::kControlH}, L(L"Paste", L"Colar"), ui::ButtonKind::Secondary)) {
                const auto pasted = net::NormalizePastedP2p(platform::WideToUtf8(ui.getClipboard ? ui.getClipboard() : std::wstring{}));
                if (pasted.empty()) {
                    Toast(L(L"The clipboard is empty or busy — copy the code again.", L"Área de transferência vazia ou ocupada — copie o código de novo."), true,
                          ui.NowUs());
                } else {
                    p2pOffer_ = platform::Utf8ToWide(pasted);
                }
            }
            iy += tk::kControlH + tk::kSpace3;
            ui.Label({ix, iy, iw, 18}, L(L"Signaling URL (optional, Mode B)", L"URL de sinalização (opcional, Modo B)"), T(tk::kTextCaption, Weight::Semibold), p.textMuted);
            iy += 20;
            mono.maxLength = 200;
            if (ui.TextField("p2p-url", {ix, iy, iw, tk::kControlH}, p2pUrl_, L"https://…workers.dev", L(L"Signaling URL", L"URL de sinalização"), mono)) {
                p2pUrl_ = platform::Utf8ToWide(net::NormalizePastedP2p(platform::WideToUtf8(p2pUrl_)));
            }
            iy += tk::kControlH + tk::kSpace3;
            ui.Label({ix, iy, iw, 18}, L(L"Your answer (send it to the Host)", L"Sua resposta (envie ao Host)"), T(tk::kTextCaption, Weight::Semibold), p.textMuted);
            iy += 20;
            std::wstring ans = platform::Utf8ToWide(m.p2p.viaRendezvous ? std::string() : m.p2p.token);
            ui::FieldOptions ro;
            ro.readOnly = true;
            ro.mono = true;
            ro.maxLength = 400;
            ui.TextField("p2p-answer", {ix, iy, iw - 108, tk::kControlH}, ans, L(L"Appears after Connect", L"Aparece após Conectar"), L(L"P2P answer", L"Resposta P2P"), ro);
            if (ui.Button("p2p-answer-copy", {ix + iw - 100, iy, 100, tk::kControlH}, L(L"Copy", L"Copiar"), ui::ButtonKind::Secondary, Icon::Copy, !ans.empty()) && ui.setClipboard) ui.setClipboard(ans);
            iy += tk::kControlH + tk::kSpace3;
        } else {
        const float half = (iw - tk::kSpace3) * 0.68f;
        ui.Label({ix, iy, half, 18}, L(L"Address", L"Endereço"), T(tk::kTextCaption, Weight::Semibold), p.textMuted);
        ui.Label({ix + half + tk::kSpace3, iy, iw - half - tk::kSpace3, 18}, L(L"Port", L"Porta"), T(tk::kTextCaption, Weight::Semibold), p.textMuted);
        iy += 20;
        ui.TextField("adv-host", {ix, iy, half, tk::kControlH}, advHost_, L"192.168.0.10", L(L"Address", L"Endereço"), mono);
        mono.maxLength = 5;
        ui.TextField("adv-port", {ix + half + tk::kSpace3, iy, iw - half - tk::kSpace3, tk::kControlH}, advPort_, L"47900", L(L"Port", L"Porta"), mono);
        iy += tk::kControlH + tk::kSpace3;
        mono.maxLength = 100;
        ui.Label({ix, iy, iw, 18}, L(L"Host TLS fingerprint (SHA-256)", L"Impressão digital TLS do host (SHA-256)"), T(tk::kTextCaption, Weight::Semibold), p.textMuted);
        iy += 20;
        ui.TextField("adv-fp", {ix, iy, iw, tk::kControlH}, advFp_, L"64 hex", L(L"TLS fingerprint", L"Impressão digital TLS"), mono);
        iy += tk::kControlH + tk::kSpace3;
        }
    }
    // Progress / result of the last attempt, step by step, right above the buttons.
    const bool busy = m.phase == ConnPhase::Connecting || m.phase == ConnPhase::Authenticating || m.phase == ConnPhase::Reconnecting;
    const bool hasReport = busy || m.conn.attempts > 0 || !m.conn.error.Empty() || !m.connMessage.empty();
    if (hasReport) {
        if (busy) ui.Spinner({ix + 8, iy + 11}, 7, p.accent);
        const std::wstring dest = m.conn.address.empty() ? std::wstring{} : std::format(L"{}:{} · ", platform::Utf8ToWide(m.conn.address), m.conn.port);
        ui.SelectableText("conn-steps", {ix + (busy ? 24.0f : 0.0f), iy, iw - (busy ? 24.0f : 0.0f), 22}, dest + StepsLine(m.conn), T(tk::kTextCaption, Weight::Semibold),
                          p.textMuted);
        iy += 22;
        std::wstring msg;
        if (busy) {
            msg = m.phase == ConnPhase::Reconnecting ? ReconnectBanner(m.reconnectAttempt, m.reconnectMax, CurrentLanguage() == Language::PortugueseBr)
                  : m.phase == ConnPhase::Authenticating ? std::wstring(L(L"Verifying the host's TLS identity and this device…", L"Verificando a identidade TLS do host e este dispositivo…"))
                                                         : std::wstring(L(L"Connecting…", L"Conectando…"));
            if (const auto s = ClientP2pStatusText(m.p2p, NowUs()); !s.empty()) {
                msg = m.phase == ConnPhase::Reconnecting ? msg + L" " + s : s;
            }
        } else if (m.phase == ConnPhase::Connected) {
            msg = std::format(L"{} {} · TLS", L(L"Connected to", L"Conectado a"), m.hostName);
        } else {
            msg = m.connMessage;
        }
        ui.Label({ix, iy, iw, 54}, msg, T(tk::kTextSmall), m.connMessageIsError && !busy ? p.danger : m.phase == ConnPhase::Connected ? p.success : p.textMuted,
                 {HAlign::Left, VAlign::Top, true, true});
        iy += 58;
    }
    if (!m.conn.error.Empty()) {
        if (ui.Button("conn-details", {ix, iy, iw * 0.6f, tk::kControlSmallH},
                      detailsOpen_ ? L(L"Hide technical details", L"Ocultar detalhes técnicos") : L(L"Technical details", L"Detalhes técnicos"),
                      ui::ButtonKind::Ghost, detailsOpen_ ? Icon::ChevronDown : Icon::ChevronRight)) {
            detailsOpen_ = !detailsOpen_;
        }
        const std::wstring details = TechnicalDetails(m.conn.error, m.conn.attempts);
        if (ui.Button("conn-details-copy", {ix + iw * 0.6f + 8, iy, iw * 0.4f - 8, tk::kControlSmallH}, L(L"Copy", L"Copiar"), ui::ButtonKind::Ghost,
                      Icon::Copy)) {
            if (ui.setClipboard) ui.setClipboard(details);
        }
        iy += 26;
        if (detailsOpen_) {
            ui.SelectableText("conn-details-text", {ix, iy + 2, iw, 22}, details, T(tk::kTextCaption, Weight::Regular, Font::Mono), p.textMuted);
            ui.Label({ix, iy + 26, iw, 34}, FailureAdvice(m.conn.error.kind), T(tk::kTextCaption), p.textFaint, {HAlign::Left, VAlign::Top, true, true});
            iy += 62;
        }
    }
    const bool haveTarget = directMode_ ? !p2pOffer_.empty() : (!invite_.empty() || !advHost_.empty());
    if (directMode_) inviteOk = true;  // the Host code replaces the orbit:// invitation
    const float by = fy + formH - tk::kControlH - 20;
    const float testW = std::min(170.0f, iw * 0.49f);
    auto request = [&](bool test) {
        ConnectRequest req;
        if (directMode_) {
            req.direct = true;
            req.p2pOffer = platform::WideToUtf8(p2pOffer_);
            while (!req.p2pOffer.empty() && std::isspace(static_cast<unsigned char>(req.p2pOffer.back()))) req.p2pOffer.pop_back();
            req.p2pUrl = platform::WideToUtf8(p2pUrl_);
            req.code = platform::WideToUtf8(code_);
            req.friendlyName = platform::WideToUtf8(friendly_);
            out.connect = std::move(req);
            code_.clear();
            return;
        }
        std::wstring target = invite_.empty() ? advHost_ : invite_;
        while (!target.empty() && std::iswspace(target.front())) target.erase(target.begin());
        while (!target.empty() && std::iswspace(target.back())) target.pop_back();
        std::wstring port = advPort_.empty() ? std::wstring(L"47900") : advPort_;
        // "192.168.0.40:47900" typed in the main field: split it (an orbit:// invitation is parsed later).
        if (!target.starts_with(L"orbit://")) {
            if (const auto colon = target.rfind(L':'); colon != std::wstring::npos && target.find(L':') == colon && colon + 1 < target.size()) {
                port = target.substr(colon + 1);
                target.resize(colon);
            }
        }
        req.host = platform::WideToUtf8(target);
        req.port = platform::WideToUtf8(port);
        req.testOnly = test;
        if (!test) req.code = platform::WideToUtf8(code_);
        req.fingerprint = platform::WideToUtf8(advFp_);
        req.friendlyName = platform::WideToUtf8(friendly_);
        out.connect = std::move(req);
        if (!test) code_.clear();  // a pairing code is single use: never kept in the form
    };
    if (busy) {
        if (ui.Button("add-cancel", {ix, by, iw, tk::kControlH}, L(L"Cancel", L"Cancelar"), ui::ButtonKind::Secondary, Icon::Close)) out.disconnect = true;
    } else {
        const bool idle = m.phase == ConnPhase::Idle;
        if (ui.Button("add-connect", {ix, by, iw - testW - 8, tk::kControlH}, L(L"Connect", L"Conectar"), ui::ButtonKind::Primary, Icon::Link,
                      haveTarget && idle && inviteOk && codeOk) ||
            ((ui.Submitted("add-invite") || ui.Submitted("add-code")) && haveTarget && idle && inviteOk && codeOk)) {
            request(false);
        }
        if (ui.Button("add-test", {ix + iw - testW, by, testW, tk::kControlH}, L(L"Test connection", L"Testar conexão"), ui::ButtonKind::Secondary,
                      Icon::Wifi, haveTarget && idle && inviteOk)) {
            request(true);
        }
    }
    return fy + formH;
}

void ClientShell::DrawComputers(ui::Ui& ui, const Rect& r, const ShellModel& m, ShellActions& out) {
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("computers", view);
    float y = tk::kSpace8 - off;
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Computers", L"Computadores"),
                   L(L"Gaming PCs this device trusts. Identities are verified with the host's invitation.",
                     L"PCs de jogos em que este dispositivo confia. As identidades são verificadas pelo convite do host."));
    const bool twoCols = r.w > 900;
    const float formW = twoCols ? 380 : r.w;
    const float listW = twoCols ? r.w - formW - tk::kSpace6 : r.w;
    const float ly = DrawHostList(ui, r.x, y, listW, m, out);
    const float endForm = DrawConnectForm(ui, twoCols ? r.x + listW + tk::kSpace6 : r.x, twoCols ? y : ly + tk::kSpace4, formW, m, out);
    ui.EndScroll(std::max(ly, endForm) + off + tk::kSpace8);
}

void ClientShell::DrawForgetModal(ui::Ui& ui, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    const ui::Size vp = ui.Viewport();
    ui.BeginModal("forget-modal");
    const float w = std::min(vp.w - 32, 440.0f);
    const Rect box{(vp.w - w) * 0.5f, (vp.h - 220) * 0.5f, w, 220};
    ui.Panel(box, tk::kRadiusXl, true);
    std::wstring name;
    for (const auto& h : m.hosts) {
        if (h.address == confirmForget_->first && h.port == confirmForget_->second) name = h.name;
    }
    ui.Label({box.x + 24, box.y + 22, box.w - 48, 26}, L(L"Forget this computer?", L"Esquecer este computador?"),
             T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
    ui.Label({box.x + 24, box.y + 58, box.w - 48, 80},
             std::format(L"{}\n{}", name,
                         L(L"Its identity and this device's credential will be removed. To connect again you will need a new "
                           L"invitation and pairing code.",
                           L"A identidade dele e a credencial deste dispositivo serão removidas. Para conectar de novo você precisará "
                           L"de um novo convite e código de pareamento.")),
             T(tk::kTextSmall), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    const float bw = 130;
    if (ui.Button("fm-cancel", {box.Right() - 2 * bw - 32, box.Bottom() - 60, bw, tk::kControlH}, L(L"Cancel", L"Cancelar"),
                  ui::ButtonKind::Secondary) ||
        ui.EscapePressed()) {
        ui.ConsumeEscape();
        confirmForget_.reset();
    } else if (ui.Button("fm-ok", {box.Right() - bw - 24, box.Bottom() - 60, bw, tk::kControlH}, L(L"Forget", L"Esquecer"),
                         ui::ButtonKind::Danger, Icon::Trash)) {
        out.forgetHost = *confirmForget_;
        confirmForget_.reset();
    }
    ui.EndModal();
}

void ClientShell::DrawSettings(ui::Ui& ui, const Rect& r, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("settings", view);
    float y = tk::kSpace8 - off;
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Settings", L"Configurações"),
                   L(L"Preferences are saved on this computer only.", L"As preferências ficam salvas somente neste computador."));
    const float w = std::min(r.w, 760.0f);
    const float labelW = std::min(260.0f, w * 0.42f);
    const float ctrlX = r.x + 20 + labelW, ctrlW = w - labelW - 40;
    bool changed = false;

    auto beginSection = [&](std::wstring_view title, int rows, float extra = 0) {
        const Rect box{r.x, y, w, 56 + rows * 52.0f + extra};
        ui.Panel(box);
        ui.Label({box.x + 20, box.y + 16, box.w - 40, 22}, title, T(tk::kTextSubtitle, Weight::Semibold), p.text);
        return box.y + 52;
    };
    auto rowLabel = [&](float ry, std::wstring_view label, std::wstring_view hint = {}) {
        ui.Label({r.x + 20, ry + (hint.empty() ? 6 : 0), labelW - 12, 22}, label, T(tk::kTextBody), p.text);
        if (!hint.empty()) ui.Label({r.x + 20, ry + 20, labelW - 12, 18}, hint, T(tk::kTextCaption), p.textMuted);
    };
    // R5.4.1: rows whose only control is the 44-DIP toggle at the right edge let the label run up to the toggle (less
    // ellipsis); whatever still does not fit shows its full text in a hover tooltip.
    auto toggleRowLabel = [&](float ry, std::wstring_view label, std::wstring_view hint = {}) {
        const float tw = std::max(labelW - 12, w - 20 - 44 - 20 - 16);
        ui.Label({r.x + 20, ry + (hint.empty() ? 6 : 0), tw, 22}, label, T(tk::kTextBody), p.text);
        if (!hint.empty()) ui.Label({r.x + 20, ry + 20, tw, 18}, hint, T(tk::kTextCaption), p.textMuted);
    };

    // Appearance
    float ry = beginSection(L(L"Appearance", L"Aparência"), 4);
    {
        static std::wstring langs[3];
        langs[0] = L(L"Windows language", L"Idioma do Windows");
        langs[1] = L"English";
        langs[2] = L"Português (Brasil)";
        int sel = !settings_.language ? 0 : (*settings_.language == Language::English ? 1 : 2);
        rowLabel(ry, L(L"Language", L"Idioma"));
        if (ui.Select("set-lang", {ctrlX, ry, ctrlW, tk::kControlH}, langs, sel, L(L"Language", L"Idioma"))) {
            settings_.language = sel == 0 ? std::nullopt : std::optional<Language>(sel == 1 ? Language::English : Language::PortugueseBr);
            changed = true;
        }
        ry += 52;
        static std::wstring themes[2];
        themes[0] = L(L"Dark", L"Escuro");
        themes[1] = L(L"Light", L"Claro");
        int th = static_cast<int>(settings_.theme);
        rowLabel(ry, L(L"Theme", L"Tema"));
        if (ui.Segmented("set-theme", {ctrlX, ry, ctrlW, tk::kControlH}, themes, th, L(L"Theme", L"Tema"))) {
            settings_.theme = static_cast<ThemeChoice>(th);
            changed = true;
        }
        ry += 52;
        static std::wstring accents[4];
        accents[0] = L(L"Blue", L"Azul");
        accents[1] = L(L"Teal", L"Ciano");
        accents[2] = L(L"Violet", L"Violeta");
        accents[3] = L(L"Amber", L"Âmbar");
        rowLabel(ry, L(L"Accent color", L"Cor de destaque"));
        if (ui.Segmented("set-accent", {ctrlX, ry, ctrlW, tk::kControlH}, accents, settings_.accent, L(L"Accent color", L"Cor de destaque"))) {
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Reduce motion", L"Reduzir animações"), L(L"No transitions or spinners", L"Sem transições nem animações"));
        if (ui.Toggle("set-motion", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH}, L(L"Reduce motion", L"Reduzir animações"), settings_.reducedMotion)) {
            changed = true;
        }
    }
    y = ry + 52 + tk::kSpace6;

    // Streaming
    const bool custom = settings_.profile == ProfileChoice::Custom;
    const bool fpsRow = !custom && settings_.profile != ProfileChoice::Compatibility;  // R8.1
    const std::wstring fpsHint = FpsAboveDisplayHint(RequestedFps(settings_), m.displayHz);
    ry = beginSection(L(L"Streaming", L"Transmissão"), custom ? 12 : fpsRow ? 10 : 9, fpsHint.empty() ? 40.0f : 64.0f);  // R5.3: +1 row (UDP media); R7.0: +1 (codec)
    {
        static std::wstring profiles[6];
        profiles[0] = std::format(L"{} ({})", L(L"Automatic", L"Automático"), ProfileName(m.recommendation.profile));
        profiles[1] = L(L"Compatibility · 720p · 30 FPS", L"Compatibilidade · 720p · 30 FPS");
        profiles[2] = std::format(L"{} · 1080p · {} FPS", L(L"Balanced", L"Equilibrado"), settings_.targetFps);
        profiles[3] = L(L"Custom", L"Personalizado");
        profiles[4] = std::format(L"{} · 1440p · {} FPS", L(L"High quality", L"Alta qualidade"), settings_.targetFps);
        profiles[5] = L(L"Competitive · 1080p · 120 FPS", L"Competitivo · 1080p · 120 FPS");
        int sel = std::clamp(static_cast<int>(settings_.profile), 0, 5);
        rowLabel(ry, L(L"Profile", L"Perfil"), L(L"Negotiated within Host limits", L"Negociado dentro dos limites do Host"));
        if (ui.Select("set-profile", {ctrlX, ry, ctrlW, tk::kControlH}, profiles, sel, L(L"Profile", L"Perfil"))) {
            settings_.profile = static_cast<ProfileChoice>(sel);
            changed = true;
        }
        ry += 52;
        auto drawFpsHint = [&] {
            if (fpsHint.empty()) return;
            ui.Label({r.x + 20, ry - 14, w - 40, 20}, fpsHint, T(tk::kTextCaption), p.warning);
            ry += 24;
        };
        if (fpsRow) {  // R8.1
            static std::wstring rates[3] = {L"60", L"90", L"120"};
            const std::uint32_t cur = RequestedFps(settings_);
            int fi = cur >= 120 ? 2 : cur >= 90 ? 1 : 0;
            rowLabel(ry, L(L"Frame rate (FPS)", L"Taxa de quadros (FPS)"),
                     m.displayHz ? std::format(L"{} {} Hz", L(L"This display:", L"Este monitor:"), m.displayHz) : std::wstring{});
            if (ui.Segmented("set-target-fps", {ctrlX, ry, ctrlW, tk::kControlH}, rates, fi, L(L"Frame rate (FPS)", L"Taxa de quadros (FPS)"))) {
                settings_.targetFps = fi == 2 ? 120u : fi == 1 ? 90u : 60u;
                if (settings_.profile == ProfileChoice::Competitive && fi != 2) settings_.profile = ProfileChoice::Balanced;  // same 1080p, other rate
                changed = true;
            }
            ry += 52;
            drawFpsHint();
        }
        if (custom) {
            static std::wstring res[7] = {L"854 × 480", L"1280 × 720", L"1366 × 768", L"1600 × 900",
                                          L"1920 × 1080", L"2560 × 1440", L"3840 × 2160"};
            int ri = 4;
            for (int i = 0; i < 7; ++i) {
                if (kResW[i] == settings_.customWidth && kResH[i] == settings_.customHeight) ri = i;
            }
            rowLabel(ry, L(L"Streaming resolution", L"Resolução da transmissão"));
            if (ui.Select("set-res", {ctrlX, ry, ctrlW, tk::kControlH}, res, ri, L(L"Streaming resolution", L"Resolução da transmissão"))) {
                settings_.customWidth = kResW[ri];
                settings_.customHeight = kResH[ri];
                changed = true;
            }
            ry += 52;
            static std::wstring fps[7] = {L"30 FPS", L"60 FPS", L"90 FPS", L"120 FPS", L"144 FPS", L"165 FPS", L"240 FPS"};
            int fi = 1;
            for (int i = 0; i < 7; ++i) {
                if (kFps[i] == settings_.customFps) fi = i;
            }
            rowLabel(ry, L(L"Frame rate (FPS)", L"Taxa de quadros (FPS)"));
            if (ui.Select("set-fps", {ctrlX, ry, ctrlW, tk::kControlH}, fps, fi, L(L"Frame rate (FPS)", L"Taxa de quadros (FPS)"))) {
                settings_.customFps = kFps[fi];
                changed = true;
            }
            ry += 52;
            drawFpsHint();
            static std::wstring br[7] = {L"3 Mbps", L"5 Mbps", L"10 Mbps", L"15 Mbps", L"20 Mbps", L"30 Mbps", L"50 Mbps"};
            int bi = 3;
            for (int i = 0; i < 7; ++i) {
                if (kBitrates[i] == settings_.customBitrateKbps) bi = i;
            }
            rowLabel(ry, L(L"Maximum bitrate", L"Taxa de bits máxima"));
            if (ui.Select("set-br", {ctrlX, ry, ctrlW, tk::kControlH}, br, bi, L(L"Maximum bitrate", L"Taxa de bits máxima"))) {
                settings_.customBitrateKbps = kBitrates[bi];
                changed = true;
            }
            ry += 52;
        }
        static std::wstring pmodes[3];
        pmodes[0] = L(L"Native fit", L"Ajuste nativo");
        pmodes[1] = L(L"Fill screen (crop)", L"Preencher tela (corte)");
        pmodes[2] = L(L"Stretch", L"Esticar");
        int pm = std::clamp(static_cast<int>(settings_.presentationMode), 0, 2);
        rowLabel(ry, L(L"Fullscreen scaling", L"Escala em tela cheia"),
                 L(L"Native fit avoids stretching", L"Ajuste nativo evita distorção"));
        if (ui.Segmented("set-pmode", {ctrlX, ry, ctrlW, tk::kControlH}, pmodes, pm, L(L"Fullscreen scaling", L"Escala em tela cheia"))) {
            settings_.presentationMode = static_cast<PresentationMode>(pm);
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Use Client display resolution", L"Usar resolução do monitor do Cliente"),
                 std::format(L"{} × {} ({})", m.displayW, m.displayH, W(AspectRatioLabel(m.displayW, m.displayH))));
        if (ui.Toggle("set-client-native", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Use Client display resolution", L"Usar resolução do monitor do Cliente"), settings_.useClientDisplayResolution)) {
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Request Host resolution match", L"Solicitar adaptação de resolução do Host"),
                 L(L"Only applied if authorized on the Host", L"Só aplica se autorizado localmente no Host"));
        if (ui.Toggle("set-host-match", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Request Host resolution match", L"Solicitar adaptação de resolução do Host"), settings_.requestHostDisplayMatch)) {
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Adaptive bitrate", L"Taxa de bits adaptativa"),
                 L(L"Gradually lowers bitrate on congestion", L"Reduz bitrate gradualmente em congestionamento"));
        if (ui.Toggle("set-abr", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Adaptive bitrate", L"Taxa de bits adaptativa"), settings_.adaptiveBitrate)) {
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Low-latency frame pacing", L"Frame pacing de baixa latência"),
                 L(L"Present immediately instead of smoothing cadence", L"Exibe imediatamente em vez de suavizar a cadência"));
        if (ui.Toggle("set-pacing", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Low-latency frame pacing", L"Frame pacing de baixa latência"), settings_.lowLatencyPacing)) {
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Encrypted UDP media (recommended)", L"Mídia UDP criptografada (recomendado)"),
                 L(L"AES-256-GCM; automatically falls back to TCP-TLS if blocked", L"AES-256-GCM; volta automaticamente para TCP-TLS se bloqueado"));
        if (ui.Toggle("set-udp", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Encrypted UDP media (recommended)", L"Mídia UDP criptografada (recomendado)"), settings_.preferUdpTransport)) {
            changed = true;
        }
        ry += 52;
        static std::wstring dec[2];
        dec[0] = L(L"Automatic (hardware first)", L"Automático (hardware primeiro)");
        dec[1] = L(L"Software (CPU)", L"Software (CPU)");
        int di = static_cast<int>(settings_.decoder);
        rowLabel(ry, L(L"Video decoding", L"Decodificação de vídeo"), L(L"Applied on restart", L"Aplicado ao reiniciar"));
        if (ui.Segmented("set-dec", {ctrlX, ry, ctrlW, tk::kControlH}, dec, di, L(L"Video decoding", L"Decodificação de vídeo"))) {
            settings_.decoder = static_cast<DecoderChoice>(di);
            changed = true;
        }
        ry += 52;
        // R7.0: video codec. Automatic = AV1 > HEVC > H.264 by what BOTH PCs do in hardware.
        static std::wstring codecs[4];
        codecs[0] = L(L"Automatic", L"Automático");
        codecs[1] = L"H.264";
        codecs[2] = L"HEVC (H.265)";
        codecs[3] = L"AV1";
        int ci = static_cast<int>(settings_.codecPreference);
        rowLabel(ry, L(L"Video codec", L"Codec de vídeo"),
                 L(L"Automatic: the best of both PCs", L"Automático: o melhor dos dois PCs"));
        if (ui.Segmented("set-codec", {ctrlX, ry, ctrlW, tk::kControlH}, codecs, ci, L(L"Video codec", L"Codec de vídeo"))) {
            settings_.codecPreference = static_cast<CodecPreference>(ci);
            changed = true;
        }
        ry += 52;
        ui.Label({r.x + 20, ry - 6, w - 40, 36},
                 L(L"Settings are negotiated with the Host; Host local policy controls physical display changes.",
                   L"As configurações são negociadas com o Host; a política local do Host controla trocas físicas de monitor."),
                 T(tk::kTextCaption), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    }
    y = ry + 40 + tk::kSpace6;

    // In game
    ry = beginSection(L(L"In game", L"Durante o jogo"), 9);  // R6.0: +1 row (controller support); R7.0: +1 (auto-reconnect)
    {
        toggleRowLabel(ry, L(L"Enter fullscreen automatically", L"Entrar em tela cheia automaticamente"),
                 L(L"Hides title bar and taskbar during streaming", L"Oculta barra de título e barra de tarefas ao transmitir"));
        if (ui.Toggle("set-autofs", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Enter fullscreen automatically", L"Entrar em tela cheia automaticamente"), settings_.autoFullscreen)) {
            changed = true;
        }
        ry += 52;
        static std::wstring fsSc[3] = {L"Alt+Enter / F11", L"F11", L"Ctrl+Alt+F"};
        int fsi = std::clamp(static_cast<int>(settings_.fullscreenShortcut), 0, 2);
        rowLabel(ry, L(L"Fullscreen shortcut", L"Atalho de tela cheia"));
        if (ui.Segmented("set-fs-sc", {ctrlX, ry, ctrlW, tk::kControlH}, fsSc, fsi,
                         L(L"Fullscreen shortcut", L"Atalho de tela cheia"))) {
            settings_.fullscreenShortcut = static_cast<FullscreenShortcut>(fsi);
            changed = true;
        }
        ry += 52;
        static std::wstring sc[3] = {L"Ctrl+Shift+O", L"Ctrl+Alt+O", L"F1"};
        int si = static_cast<int>(settings_.overlayShortcut);
        rowLabel(ry, L(L"Menu shortcut", L"Atalho do menu"));
        if (ui.Segmented("set-sc", {ctrlX, ry, ctrlW, tk::kControlH}, sc, si, L(L"Menu shortcut", L"Atalho do menu"))) {
            settings_.overlayShortcut = static_cast<OverlayShortcut>(si);
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Statistics strip", L"Faixa de estatísticas"), L(L"FPS, bitrate and latency", L"FPS, taxa de bits e latência"));
        if (ui.Toggle("set-stats", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH}, L(L"Statistics strip", L"Faixa de estatísticas"),
                      settings_.showStatsOverlay)) {
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Advanced statistics overlay", L"Estatísticas avançadas"),
                 L(L"Host display, capture, encode, decoder and audio", L"Monitor do host, captura, codificação, decodificador e áudio"));
        if (ui.Toggle("set-stats-adv", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Advanced statistics overlay", L"Estatísticas avançadas"), settings_.advancedStatsOverlay)) {
            changed = true;
        }
        ry += 52;
        float vol = static_cast<float>(settings_.volumePercent);
        rowLabel(ry, std::format(L"{} · {}%", L(L"Volume", L"Volume"), settings_.volumePercent));
        if (ui.Slider("set-vol", {ctrlX, ry, ctrlW, tk::kControlH}, vol, 0, 100, L(L"Volume", L"Volume"))) {
            settings_.volumePercent = static_cast<int>(std::lround(vol));
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Mute game audio", L"Silenciar áudio do jogo"));
        if (ui.Toggle("set-mute", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH}, L(L"Mute game audio", L"Silenciar áudio do jogo"), settings_.muted)) {
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Controller support (XInput)", L"Suporte a controle (XInput)"),
                       L(L"Xbox/XInput controllers; the Host needs ViGEmBus", L"Controles Xbox/XInput; o Host precisa do ViGEmBus"));
        if (ui.Toggle("set-gamepad", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Controller support (XInput)", L"Suporte a controle (XInput)"), settings_.gamepadEnabled)) {
            changed = true;
        }
        ry += 52;
        toggleRowLabel(ry, L(L"Automatic reconnection", L"Reconexão automática"),
                       L(L"After a network drop, reconnects and resumes the game", L"Após queda de rede, reconecta e retoma o jogo"));
        if (ui.Toggle("set-autoreconnect", {ctrlX + ctrlW - 44, ry, 44, tk::kControlH},
                      L(L"Automatic reconnection", L"Reconexão automática"), settings_.autoReconnect)) {
            changed = true;
        }
    }
    y = ry + 52 + tk::kSpace8;
    // R9.0
    update::DrawUpdatePanel(ui, {r.x, y, w, update::kUpdatePanelHeight}, labelW, m.update, settings_.updateFeed, settings_.updateCheckOnStart,
                            m.phase != ConnPhase::Idle, out.update);
    if (out.update.settingsChanged) changed = true;
    y += update::kUpdatePanelHeight + tk::kSpace8;
    if (changed) out.settingsChanged = true;
    ui.EndScroll(y + off);
}

std::wstring ClientShell::BuildDiagnosticsText(const ShellModel& m, PresentationMode mode) {
    const auto& g = m.gpu;
    std::wstring s = std::format(L"OrbitStream Client {} ({})\n", W(kVersionString), W(kBuildLabel));  // R6.0: + build label
    s += std::format(L"OS: {}\nCPU: {}\n", m.osVersion, m.cpuName);
    s += std::format(L"GPU: {} ({} 0x{:04X}:0x{:04X})\nDriver: {}\nFeature level: {}{}\n", W(g.adapterName), W(platform::VendorName(g.vendorId)),
                     g.vendorId, g.deviceId, W(g.driverVersion), W(platform::FeatureLevelName(g.featureLevel)), g.warp ? L" (WARP)" : L"");
    s += std::format(L"Video device: {}  DXVA H.264: {}  1080p: {}  2160p: {}  NV12: {}\n", g.videoDevice, g.h264DecodeProfile,
                     g.h264Decode1080p, g.h264Decode2160p, g.nv12Texture);
    s += std::format(L"Decoder: {}\n", m.softwareDecode ? L"software (CPU)" : L"hardware (DXVA)");
    s += std::format(L"Codec: {}\n", m.codecPath);  // R7.0
    s += std::format(L"Recommended: {}x{} @ {} fps, {} kbps ({})\n", m.recommendation.width, m.recommendation.height, m.recommendation.fps,
                     m.recommendation.bitrateKbps, W(m.recommendation.reason));
    s += std::format(L"Display: {}x{}  Viewport: {}x{}  Fullscreen: {}\n", m.displayW, m.displayH, m.viewportPxW, m.viewportPxH, m.fullscreen);
    s += std::format(L"Presentation: requestedFps={}  negotiatedFps={}  displayHz={}  tearing={}  decoderBacklog={}\n", m.requestedFps,
                     m.metrics.valid ? m.streamConfig.fps : m.lastSessionMetrics.valid ? m.lastSessionConfig.fps : 0, m.displayHz,
                     !m.tearingSupported ? L"unsupported" : m.tearingActive ? L"on" : L"off", m.decoderBacklog);  // R8.1
    {
        const bool playing = m.gameState == net::GameSessionState::Playing;
        s += std::format(L"SessionMode: {}\nAudio: {} volume={}%{}\n", playing ? L"Game" : L"none", playing ? L"game process only" : L"no session", m.streamVolume, m.streamMuted ? L" (muted)" : L"");  // R9.0
    }
    s += std::format(L"TLS: status={} version={} cert={} trustedKnown={} pairedCred={}\n",
                     static_cast<int>(m.conn.tls), W(m.conn.tlsVersion), W(m.conn.fingerprintShort),
                     m.conn.trustedHostKnown, m.conn.usedDeviceCredential);
    // R5.4.1: the session block is printed while streaming (live) AND after the session ended, from the last
    // connected snapshot, so a report copied right after disconnecting still has the numbers.
    const bool live = m.metrics.valid;
    if (live || m.lastSessionMetrics.valid) {
        const auto& x = live ? m.metrics : m.lastSessionMetrics;
        const auto& sc = live ? m.streamConfig : m.lastSessionConfig;
        s += live ? std::wstring(L"Session: live\n") : std::wstring(L"Session: ended (last connected snapshot)\n");
        s += std::format(L"Summary: {} | FPS recv {:.0f} / dec {:.0f} / rnd {:.0f} | {:.1f} Mbps | RTT {:.1f} ms | NetJit rtt {:.1f} / tr {:.1f} ms | "
                         L"AppQ {:.2f} ms | Pace p50 {:.1f} / p95 {:.1f} / p99 {:.1f} ms | Dec {:.2f} ms | Rnd {:.2f} ms | Drops {} | "
                         L"Audio buf {:.0f} / target {:.0f} ms, und {}, drp {} | UDP loss {:.2f}% | FEC {} | NACK {}/{} | Incomplete {} | "
                         L"KeyReq {} | Fallbacks {}\n",
                         W(x.transport), x.recvFps, x.decodedFps, x.renderFps, x.mbps, x.rttMs, x.netRttJitterMs, x.netTransitJitterMs,
                         x.appQueueMs, x.pacingP50Ms, x.pacingP95Ms, x.pacingP99Ms, x.decodeMs, x.renderMs, x.droppedFrames,
                         x.audioBufferMs, x.audioTargetMs, x.audioUnderruns, x.audioDrops, x.udpLossPct, x.udpFecRecovered,
                         x.udpNackRecovered, x.udpNackRequested, x.udpIncompleteFrames, x.keyRequests, x.udpFallbacks);
        s += std::format(L"Resolutions: hostDisplay={}x{}@{}Hz  capture={}x{}  encoded={}x{}  clientViewport={}x{}  mode={}  letterboxOrigin={}\n",
                         sc.hostDisplayWidth, sc.hostDisplayHeight, sc.hostDisplayRefreshHz,
                         sc.sourceWidth, sc.sourceHeight, x.frameW, x.frameH, m.viewportPxW, m.viewportPxH,
                         W(ToString(mode)), W(ToString(x.letterboxOrigin)));
        s += std::format(L"Stream: recv {:.1f} fps  dec {:.1f} fps  render {:.1f} fps  {:.2f} Mbps (target {} kbps, estAvail {} kbps)  "
                         L"decode {:.2f} ms  render {:.2f} ms  rtt {:.1f} ms  netJitter(rtt {:.1f} ms, transit {:.1f} ms)  "
                         L"appQueue {:.2f} ms  pacing(p50 {:.1f} / p95 {:.1f} / p99 {:.1f} ms, jit {:.2f} ms)  "
                         L"drops {}  audio(buf {:.0f} ms / target {:.0f} ms, underruns {}, drops {}, gaps {}, driftAdj {})  "
                         L"audioTrim(trimmed {:.0f} ms, floor {:.0f} ms)  bottleneck={}\n",
                         x.recvFps, x.decodedFps, x.renderFps, x.mbps, sc.targetBitrateKbps ? sc.targetBitrateKbps : sc.bitrateKbps,
                         x.estThroughputKbps, x.decodeMs, x.renderMs, x.rttMs, x.netRttJitterMs, x.netTransitJitterMs,
                         x.appQueueMs, x.pacingP50Ms, x.pacingP95Ms, x.pacingP99Ms, x.pacingJitterMs, x.droppedFrames,
                         x.audioBufferMs, x.audioTargetMs, x.audioUnderruns, x.audioDrops, x.audioSourceGaps, x.audioDriftAdjustments,
                         x.audioTrimmedMs, x.audioMinDepthMs,
                         W(x.bottleneck));
        if (x.udpPayloadBudget) s += std::format(L"Direct-P2P: udpPayloadBudget={} B  nat={}\n", x.udpPayloadBudget, W(x.natType));
        s += std::format(L"Transport: {}  udp(loss {:.2f}%, lostDatagrams {}, incompleteFrames {}, brokenChainDrops {}, replayRejects {}, "
                         L"authFailures {}, fallbacks {}, recoveries {}, lastFallback {})\n",
                         W(x.transport), x.udpLossPct, x.udpLostDatagrams, x.udpIncompleteFrames, x.udpBrokenChainDrops,
                         x.udpReplayRejects, x.udpAuthFailures, x.udpFallbacks, x.udpRecoveries, W(x.udpLastFallback));
        s += std::format(L"UDP video: delivered {} udpKeyRequests {} incompleteReasons(expired {}, reorderTimeout {}, supersededByIdr {}, evicted {}, missingFragments {})\n",
                         x.udpFramesDelivered, x.udpKeyRequests, x.udpIncExpired, x.udpIncReorder, x.udpIncSuperseded, x.udpIncEvicted,
                         x.udpMissingFrags);
        s += std::format(L"UDP recovery: fec(recovered {}, parityReceived {}, rejected {}) nack(requested {}, recovered {}, framesSaved {})\n",
                         x.udpFecRecovered, x.udpParityReceived, x.udpFecRejected, x.udpNackRequested, x.udpNackRecovered, x.udpNackFrames);
    }
    if (m.inputDiag) {
        const auto& d = *m.inputDiag;
        s += std::format(L"Input (host): state={} received={} accepted={} injected={} refused-by-windows={} rejected: disabled={} "
                         L"focus={} shortcut={} rate={} invalid={} locked={} localPriority={} elevated={}\n",
                         W(net::ToString(d.state)), d.received, d.accepted, d.injected, d.injectFailures, d.rejectedDisabled, d.rejectedFocus,
                         d.rejectedShortcut, d.rejectedRate, d.rejectedInvalid, d.rejectedLocked, d.rejectedLocalPriority, d.targetElevated);
    }
    {
        // R7.0: after the session ended, the counters of that session (R6.0 printed the live ones, already zeroed).
        const bool ended = !m.metrics.valid && m.lastSessionMetrics.valid;
        const auto& lm = m.lastSessionMetrics;
        s += std::format(L"Input (client): captured={} sent={} held-back={}{}\n", ended ? lm.inputCaptured : m.inputCaptured,
                         ended ? lm.inputSent : m.inputSent, ended ? lm.inputSuppressed : m.inputSuppressed,
                         ended ? L" (ended session)" : L"");
    }
    {  // R6.0 controllers (no button contents, only counters)
        const auto& g = m.gamepad;
        s += std::format(L"Gamepad (client): enabled={} xinput={} detected={} forwarded={} sent={} neutralized={}\n", g.enabled,
                         g.xinputAvailable, g.detected, g.forwarded, g.sent, g.neutralized);
        if (g.host) {
            s += std::format(L"Gamepad (host): backend={} connectedSlots=0x{:X} received={} injected={} rejected={}\n",
                             W(net::ToString(g.host->backend)), g.host->connectedSlots, g.host->received, g.host->injected, g.host->rejected);
        } else {
            s += L"Gamepad (host): no status (not connected, Host older than R6.0 or controller support off)\n";
        }
    }
    return s;
}

void ClientShell::DrawDiagnostics(ui::Ui& ui, const Rect& r, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    const Rect view{r.x, 0, r.w + tk::kPagePadding, r.h};
    const float off = ui.BeginScroll("diag", view);
    float y = tk::kSpace8 - off;
    y = PageHeader(ui, {r.x, y, r.w, 0}, L(L"Diagnostics", L"Diagnóstico"),
                   L(L"Real measurements from this computer and the current session.",
                     L"Medições reais deste computador e da sessão atual."));
    if (ui.Button("diag-copy", {r.x, y - 8, 190, tk::kControlSmallH}, L(L"Copy report", L"Copiar relatório"), ui::ButtonKind::Secondary,
                  Icon::Copy)) {
        out.copyDiagnostics = true;
        Toast(L(L"Diagnostics copied (no keystrokes or secrets).", L"Diagnóstico copiado (sem teclas digitadas nem segredos)."), false,
              ui.NowUs());
    }
    if (ui.Button("diag-logs", {r.x + 200, y - 8, 170, tk::kControlSmallH}, L(L"Open logs folder", L"Abrir pasta de logs"),
                  ui::ButtonKind::Ghost, Icon::Folder)) {
        out.openLogsFolder = true;
    }
    y += tk::kControlSmallH + tk::kSpace3;
    const bool twoCols = r.w > 860;
    const float gap = tk::kSpace6;
    const float colW = twoCols ? (r.w - gap) * 0.5f : r.w;
    using Rows = std::vector<std::pair<std::wstring, std::wstring>>;
    auto section = [&](float x, float sy, std::wstring_view title, Icon icon, const Rows& rows, std::wstring_view note = {}) {
        const float noteH = note.empty() ? 0 : ui.Draw().Measure(note, T(tk::kTextSmall), colW - 40, true).h + 12;
        const Rect box{x, sy, colW, 56 + rows.size() * 28.0f + noteH};
        ui.Panel(box);
        ui.Draw().DrawIcon(icon, {box.x + 20, box.y + 18, 18, 18}, p.accent);
        ui.Label({box.x + 46, box.y + 14, box.w - 66, 24}, title, T(tk::kTextSubtitle, Weight::Semibold), p.text);
        float ry = box.y + 48;
        for (const auto& [k, v] : rows) {
            ui.Label({box.x + 20, ry, box.w * 0.46f - 20, 22}, k, T(tk::kTextSmall), p.textMuted);
            ui.PushId(static_cast<std::uint64_t>(ry * 7 + box.x));
            ui.SelectableText("v", {box.x + box.w * 0.46f, ry, box.w * 0.54f - 20, 22}, v, T(tk::kTextSmall, Weight::Semibold), p.text);
            ui.PopId();
            ry += 28;
        }
        if (!note.empty()) {
            ui.Label({box.x + 20, ry + 4, box.w - 40, noteH}, note, T(tk::kTextSmall), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
        }
        return box.h;
    };
    const auto& g = m.gpu;
    auto yesNo = [](bool b) { return std::wstring(b ? L(L"Yes", L"Sim") : L(L"No", L"Não")); };
    Rows hw = {
        {L(L"Graphics", L"Placa de vídeo"), g.adapterName.empty() ? L"—" : W(g.adapterName)},
        {L(L"Vendor", L"Fabricante"), W(platform::VendorName(g.vendorId))},
        {L(L"Driver", L"Driver"), g.driverVersion.empty() ? L"—" : W(g.driverVersion)},
        {L(L"Direct3D feature level", L"Nível de recursos Direct3D"), W(platform::FeatureLevelName(g.featureLevel)) + (g.warp ? L" (WARP)" : L"")},
        {L(L"H.264 hardware decoding", L"Decodificação H.264 por hardware"),
         g.h264DecodeProfile ? (g.h264Decode2160p ? L"1080p · 4K" : (g.h264Decode1080p ? L"1080p" : L(L"limited", L"limitada")))
                             : L(L"Not available", L"Indisponível")},
        {L(L"NV12 textures", L"Texturas NV12"), yesNo(g.nv12Texture)},
        {L(L"Decoder in use", L"Decodificador em uso"),
         !m.decoderAvailable ? L(L"Unavailable", L"Indisponível")
                             : (m.softwareDecode ? L(L"Software (CPU)", L"Software (CPU)") : L(L"Hardware (GPU)", L"Hardware (GPU)"))},
        {L(L"Video codec", L"Codec de vídeo"), m.codecPath},
        {L(L"Processor", L"Processador"), m.cpuName.empty() ? L"—" : m.cpuName},
        {L(L"Windows", L"Windows"), m.osVersion},
    };
    const float h1 = section(r.x, y, L(L"This computer", L"Este computador"), Icon::Cpu, hw, m.decoderNote);
    const auto& rec = m.recommendation;
    Rows rr = {
        {L(L"Profile", L"Perfil"), ProfileName(rec.profile)},
        {L(L"Resolution", L"Resolução"), std::format(L"{} × {}", rec.width, rec.height)},
        {L(L"Frame rate", L"Taxa de quadros"), std::format(L"{} FPS", rec.fps)},
        {L(L"Bitrate", L"Taxa de bits"), std::format(L"{:.0f} Mbps", rec.bitrateKbps / 1000.0)},
        {L(L"Display", L"Monitor"), m.displayHz ? std::format(L"{} × {} · {} Hz", m.displayW, m.displayH, m.displayHz) : std::format(L"{} × {}", m.displayW, m.displayH)},
        {L(L"Tearing (low latency)", L"Tearing (baixa latência)"), !m.tearingSupported ? L(L"Not supported", L"Sem suporte")
                                                                   : m.tearingActive   ? L(L"On", L"Ativo")
                                                                                       : L(L"Off", L"Desativado")},
    };
    const float h2 = section(twoCols ? r.x + colW + gap : r.x, twoCols ? y : y + h1 + gap, L(L"Recommended", L"Recomendado"),
                             Icon::Check, rr);
    y += twoCols ? std::max(h1, h2) + gap : h1 + h2 + 2 * gap;

    const auto& x = m.metrics;
    Rows st;
    if (x.valid) {
        st = {
            {L(L"Video", L"Vídeo"), std::format(L"{} × {} · {}", x.frameW, x.frameH, m.codecName.empty() ? std::wstring(L"H.264") : m.codecName)},
            {L(L"Audio source / volume", L"Origem do áudio / volume"),
             std::format(L"{} · {}", L(L"game only", L"só o jogo"),
                         m.streamMuted ? std::wstring(L(L"muted", L"mudo")) : std::format(L"{}%", m.streamVolume))},
            {L(L"Viewport", L"Viewport"), std::format(L"{} × {} ({})", m.viewportPxW, m.viewportPxH, m.fullscreen ? L(L"Fullscreen", L"Tela cheia") : L(L"Windowed", L"Janela"))},
            {L(L"Frame rate requested / negotiated", L"FPS pedido / negociado"), std::format(L"{} / {} FPS", m.requestedFps, m.streamConfig.fps)},
            {L(L"Frames recv / dec / shown", L"Quadros rec / dec / exib"), std::format(L"{:.0f} / {:.0f} / {:.0f} FPS", x.recvFps, x.decodedFps, x.renderFps)},
            {L(L"Bitrate / est. capacity", L"Bitrate / cap. estimada"), std::format(L"{:.1f} / {:.1f} Mbps", x.mbps, x.estThroughputKbps / 1000.0)},
            {L(L"RTT / net jitter (RTT / transit)", L"RTT / jitter de rede (RTT / trânsito)"),
             std::format(L"{:.1f} / {:.1f} / {:.1f} ms", x.rttMs, x.netRttJitterMs, x.netTransitJitterMs)},
            {L(L"App queue / pacing (p50/p95/p99)", L"Fila do app / pacing (p50/p95/p99)"),
             std::format(L"{:.2f} ms · {:.1f} / {:.1f} / {:.1f} ms", x.appQueueMs, x.pacingP50Ms, x.pacingP95Ms, x.pacingP99Ms)},
            {L(L"Decode / present", L"Decodificação / exibição"), std::format(L"{:.2f} / {:.2f} ms", x.decodeMs, x.renderMs)},
            {L(L"Media transport", L"Transporte de mídia"),
             std::format(L"{} · {} {:.2f}% · {} {} · {} {}", W(x.transport), L(L"loss", L"perda"), x.udpLossPct,
                         x.udpIncompleteFrames, L(L"incomplete", L"incompletos"), x.udpReplayRejects, L(L"replay rej.", L"replay rej."))},
            {L(L"UDP recovery (R5.4)", L"Recuperação UDP (R5.4)"),
             std::format(L"FEC {} · NACK {}/{} · {} {} · {} {} ({})", x.udpFecRecovered, x.udpNackRecovered, x.udpNackRequested,
                         x.keyRequests, L(L"IDR req.", L"pedidos IDR"), x.udpFallbacks, L(L"fallbacks", L"fallbacks"),
                         W(x.udpLastFallback)) + std::format(L" · {} {}", x.udpRecoveries, L(L"recoveries", L"recuperações"))},
            {L(L"Apparent bottleneck", L"Gargalo aparente"), m.decoderBacklog ? std::wstring(L"Bottleneck decoder") : W(x.bottleneck)},
            {L(L"Dropped frames", L"Quadros descartados"), std::format(L"{}", x.droppedFrames)},
            {L(L"Audio buffer / target", L"Buffer de áudio / alvo"),
             std::format(L"{:.0f} / {:.0f} ms · {} {} · {} {} · {} {}", x.audioBufferMs, x.audioTargetMs, x.audioUnderruns,
                         L(L"underruns", L"faltas"), x.audioDrops, L(L"drops", L"descartes"), x.audioDriftAdjustments,
                         L(L"drift adj.", L"aj. drift"))},
            {L(L"Client CPU / memory", L"CPU / memória do cliente"), std::format(L"{:.1f}% · {:.0f} MiB", x.cpuPercent, x.workingSetMiB)},
        };
        ui.RequestRedrawIn(1000);  // live numbers: refreshed once per second, not continuously
    } else {
        st = {{L(L"Status", L"Status"), L(L"No stream running", L"Nenhuma transmissão em andamento")}};
    }
    const float h3 = section(r.x, y, L(L"Stream", L"Transmissão"), Icon::Activity, st);

    const auto info = DescribeInput(m);
    Rows in = {{L(L"State", L"Estado"), info.title}};
    if (m.inputDiag) {
        const auto& d = *m.inputDiag;
        in.push_back({L(L"Received by host", L"Recebidos pelo host"), std::format(L"{}", d.received)});
        in.push_back({L(L"Delivered to the game", L"Entregues ao jogo"), std::format(L"{}", d.injected)});
        in.push_back({L(L"Blocked by Host lock", L"Bloqueados pela trava do Host"), std::format(L"{}", d.rejectedLocked + d.rejectedLocalPriority)});
        in.push_back({L(L"Held back (focus)", L"Retidos (foco)"), std::format(L"{}", d.rejectedFocus)});
        in.push_back({L(L"Held back (not allowed)", L"Retidos (não permitido)"), std::format(L"{}", d.rejectedDisabled)});
        in.push_back({L(L"Blocked shortcuts", L"Atalhos bloqueados"), std::format(L"{}", d.rejectedShortcut)});
        in.push_back({L(L"Refused by Windows", L"Recusados pelo Windows"), std::format(L"{}", d.injectFailures)});
        if (!d.targetExe.empty()) in.push_back({L(L"Target game", L"Jogo de destino"), W(d.targetExe)});
    }
    in.push_back({L(L"Sent by this client", L"Enviados por este cliente"), std::format(L"{} / {}", m.inputSent, m.inputCaptured)});
    in.push_back({L(L"Controller", L"Controle"), ClientGamepadText(m.gamepad)});  // R6.0
    in.push_back({L(L"Virtual controller (Host)", L"Controle virtual (Host)"), HostGamepadText(m.gamepad)});
    const float h4 = section(twoCols ? r.x + colW + gap : r.x, twoCols ? y : y + h3 + gap, L(L"Keyboard and mouse", L"Teclado e mouse"),
                             Icon::Keyboard, in, info.detail);
    y += twoCols ? std::max(h3, h4) : h3 + h4 + gap;
    {
        y += gap;
        const auto rows = ClientConnectionRows(m.conn);
        const float h5 = section(r.x, y, L(L"Connection", L"Conexão"), Icon::Wifi, rows,
                                 L(L"Select any value to copy it. The summary never includes pairing codes or keys.",
                                   L"Selecione qualquer valor para copiar. O resumo nunca inclui códigos de pareamento nem chaves."));
        if (ui.Button("diag-conn-copy", {r.x + colW - 170, y + 12, 150, tk::kControlSmallH}, L(L"Copy summary", L"Copiar resumo"),
                      ui::ButtonKind::Ghost, Icon::Copy)) {
            if (ui.setClipboard) ui.setClipboard(ClientConnectionSummary(m.conn));
            Toast(L(L"Connection summary copied.", L"Resumo da conexão copiado."), false, ui.NowUs());
        }
        y += h5;
    }
    ui.EndScroll(y + off + tk::kSpace8);
}

void ClientShell::DrawStream(ui::Ui& ui, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const ui::Size vp = ui.Viewport();
    const std::int64_t now = ui.NowUs();
    const bool playing = m.gameState == net::GameSessionState::Playing && m.hasVideo;
    if (!playing) {
        if (!m.hasVideo) c.FillRect({0, 0, vp.w, vp.h}, p.videoBg);
        std::wstring title, body;
        switch (m.gameState) {
            case net::GameSessionState::LaunchingGame:
                title = L(L"Starting the game…", L"Iniciando o jogo…");
                body = m.statusDetail;
                break;
            case net::GameSessionState::WaitingForGameWindow:
                title = L(L"Waiting for the game window", L"Aguardando a janela do jogo");
                body = L(L"Launchers and splash screens are skipped: only the game itself is shown.",
                         L"Inicializadores e telas de abertura são ignorados: somente o jogo é mostrado.");
                break;
            case net::GameSessionState::Paused:
                title = L(L"Game paused on the host", L"Jogo pausado no host");
                body = L(L"The game window is minimized or unavailable. Nothing else from the host is shown.",
                         L"A janela do jogo está minimizada ou indisponível. Nada mais do host é mostrado.");
                break;
            default:
                title = L(L"Waiting for video…", L"Aguardando vídeo…");
                body = m.statusDetail;
                break;
        }
        const float w = std::min(vp.w - 32, 460.0f);
        const Rect card{(vp.w - w) * 0.5f, (vp.h - 200) * 0.5f, w, 200};
        c.FillRound(card, tk::kRadiusXl, p.surfaceRaised.WithAlpha(0.94f));
        c.StrokeRound(card, tk::kRadiusXl, p.border);
        if (m.gameState == net::GameSessionState::Paused) c.DrawIcon(Icon::Pause, {card.Center().x - 14, card.y + 22, 28, 28}, p.warning);
        else ui.Spinner({card.Center().x, card.y + 38}, 15, p.accent);
        ui.Label({card.x + 24, card.y + 70, card.w - 48, 26}, title, T(tk::kTextSubtitle, Weight::Semibold), p.text, {HAlign::Center});
        ui.Label({card.x + 24, card.y + 98, card.w - 48, 40}, body, T(tk::kTextSmall), p.textMuted, {HAlign::Center, VAlign::Top, true, true});
        const float bw = 186;
        const float totalBw = bw * 2 + tk::kSpace2;
        const float bx0 = card.x + (card.w - totalBw) * 0.5f;
        if (ui.Button("st-return", {bx0, card.Bottom() - 52, bw, tk::kControlH},
                      L(L"Return to library", L"Voltar à biblioteca"), ui::ButtonKind::Secondary, Icon::Library)) {
            out.stopGame = true;
        }
        if (ui.Button("st-fs", {bx0 + bw + tk::kSpace2, card.Bottom() - 52, bw, tk::kControlH},
                      m.fullscreen ? L(L"Window", L"Janela") : L(L"Fullscreen", L"Tela cheia"),
                      ui::ButtonKind::Ghost, m.fullscreen ? Icon::ExitFullscreen : Icon::Fullscreen)) {
            autoEnteredFullscreen_ = false;  // explicit user toggle overrides auto-exit
            out.requestedFullscreen = !m.fullscreen;
        }
    }

    // Statistics strip (Simple vs Advanced opt-in) and input status chip: small, top corners, never over the centre.
    if (settings_.showStatsOverlay && m.metrics.valid) {
        const auto& x = m.metrics;
        const auto& sc = m.streamConfig;
        if (!settings_.advancedStatsOverlay) {
            const std::wstring s = std::format(L"{}×{} · {:.0f} FPS · {:.1f} Mbps · RTT {:.0f} ms · {} {:.1f} ms ({})",
                                               x.frameW, x.frameH, x.renderFps, x.mbps, x.rttMs,
                                               L(L"decode", L"decod."), x.decodeMs, m.softwareDecode ? L"CPU" : L"GPU") +
                                   (m.decoderBacklog ? L" · Bottleneck decoder" : L"");
            const float tw = c.Measure(s, T(tk::kTextCaption, Weight::Medium, Font::Mono)).w + 24;
            const Rect strip{12, 12, tw, 26};
            c.FillRound(strip, 13, Color{0, 0, 0, 0.55f});
            ui.Label(strip.Inset(12, 0), s, T(tk::kTextCaption, Weight::Medium, Font::Mono), Color{1, 1, 1, 0.92f});
        } else {
            const std::wstring hostDisp = sc.hostDisplayWidth ? std::format(L"{}×{}@{}Hz", sc.hostDisplayWidth, sc.hostDisplayHeight, sc.hostDisplayRefreshHz)
                                                              : L"—";
            const std::wstring capRes = sc.sourceWidth ? std::format(L"{}×{}", sc.sourceWidth, sc.sourceHeight) : L"—";
            const std::wstring lines[] = {
                std::format(L"Host {} | Cap {} | Enc {}×{} {} | View {}×{} | Mode {}", hostDisp, capRes, x.frameW, x.frameH, m.codecName, m.viewportPxW, m.viewportPxH, W(ToString(settings_.presentationMode))),
                std::format(L"FPS recv {:.0f} / dec {:.0f} / rnd {:.0f} | {:.1f} Mbps | RTT {:.1f} ms | NetJit rtt {:.1f} / tr {:.1f} ms | Drops {} | Bottleneck {}", x.recvFps, x.decodedFps, x.renderFps, x.mbps, x.rttMs, x.netRttJitterMs, x.netTransitJitterMs, x.droppedFrames, m.decoderBacklog ? std::wstring(L"decoder") : W(x.bottleneck)),
                std::format(L"AppQ {:.2f} ms | Pace p50 {:.1f} / p95 {:.1f} / p99 {:.1f} ms | Dec {:.2f} ms ({}) | Rnd {:.2f} ms | Audio {:.0f}/{:.0f} ms ({} und, {} drp)",
                            x.appQueueMs, x.pacingP50Ms, x.pacingP95Ms, x.pacingP99Ms, x.decodeMs, m.softwareDecode ? L"CPU" : L"GPU", x.renderMs, x.audioBufferMs, x.audioTargetMs, x.audioUnderruns, x.audioDrops),
                std::format(L"Net {} | UDP loss {:.2f}% | FEC {} | NACK {}/{} | Incomplete {} | KeyReq {} | Replay rej {} | Fallbacks {} ({}) | Recoveries {}", W(x.transport),
                            x.udpLossPct, x.udpFecRecovered, x.udpNackRecovered, x.udpNackRequested, x.udpIncompleteFrames, x.keyRequests,
                            x.udpReplayRejects, x.udpFallbacks, W(x.udpLastFallback), x.udpRecoveries),
            };
            float maxW = 0.0f;
            for (const auto& ln : lines) maxW = std::max(maxW, c.Measure(ln, T(tk::kTextCaption, Weight::Medium, Font::Mono)).w);
            const Rect panel{12, 12, maxW + 24, 87};
            c.FillRound(panel, 10, Color{0, 0, 0, 0.68f});
            for (int i = 0; i < 4; ++i) {
                ui.Label({24, 18.0f + i * 19.0f, maxW, 18}, lines[i], T(tk::kTextCaption, Weight::Medium, Font::Mono), Color{1, 1, 1, 0.94f});
            }
        }
        ui.RequestRedrawIn(1000);
    }
    if (playing) {
        const auto info = DescribeInput(m);
        {
            const float tw = c.Measure(info.title, T(tk::kTextCaption, Weight::Semibold)).w + 44;
            const Rect chip{vp.w - tw - 12, 12, tw, 28};
            c.FillRound(chip, 14, Color{0, 0, 0, 0.6f});
            c.DrawIcon(Icon::Keyboard, {chip.x + 10, chip.y + 6, 16, 16}, info.ok ? p.success : p.warning);
            ui.Label({chip.x + 32, chip.y, chip.w - 40, chip.h}, info.title, T(tk::kTextCaption, Weight::Semibold), Color{1, 1, 1, 0.92f});
        }
        if (now < streamHintUntilUs_ && !overlayOpen_) {
            const std::wstring hint = std::format(L"{} {} · {} {}",
                                                  ShortcutLabel(settings_.overlayShortcut), L(L"menu", L"menu"),
                                                  FullscreenShortcutLabel(settings_.fullscreenShortcut), L(L"fullscreen", L"tela cheia"));
            const float tw = c.Measure(hint, T(tk::kTextSmall, Weight::Medium)).w + 32;
            const Rect h{(vp.w - tw) * 0.5f, vp.h - 64, tw, 34};
            c.FillRound(h, 17, Color{0, 0, 0, 0.6f});
            ui.Label(h, hint, T(tk::kTextSmall, Weight::Medium), Color{1, 1, 1, 0.95f}, {HAlign::Center});
            ui.RequestRedrawIn(static_cast<int>((streamHintUntilUs_ - now) / 1000 + 1));
        }
    }
    if (overlayOpen_ || !playing) {
        if (overlayOpen_) DrawOverlay(ui, m, out);
    }
    if (quickOpen_ && !overlayOpen_) DrawQuickOverlay(ui, m, out);  // R7.0
}

void ClientShell::DrawOverlay(ui::Ui& ui, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const ui::Size vp = ui.Viewport();
    const float w = std::min(vp.w - 24, 360.0f);
    c.FillRect({0, 0, vp.w - w, vp.h}, Color{0, 0, 0, 0.35f});
    const Rect panel{vp.w - w, 0, w, vp.h};
    c.FillRect(panel, p.surfaceRaised.WithAlpha(0.97f));
    c.FillRect({panel.x, 0, 1, vp.h}, p.border);
    const float off = ui.BeginScroll("overlay", panel);
    float y = 20 - off;
    const float x = panel.x + 20, iw = w - 40;
    ui.Label({x, y, iw - 40, 26}, L(L"Game menu", L"Menu do jogo"), T(tk::kTextTitle, Weight::Semibold, Font::Display), p.text);
    if (ui.IconButton("ov-close", {panel.Right() - 48, y - 2, 32, 32}, Icon::Close, L(L"Close menu", L"Fechar menu")) || ui.EscapePressed()) {
        ui.ConsumeEscape();
        overlayOpen_ = false;
        confirmCloseGame_ = false;
    }
    y += 30;
    ui.Label({x, y, iw, 18}, std::format(L"{} · {}", m.hostName, ShortcutLabel(settings_.overlayShortcut)), T(tk::kTextCaption), p.textMuted);
    y += 30;
    if (ui.Button("ov-back", {x, y, iw, tk::kControlH}, L(L"Back to game", L"Voltar ao jogo"), ui::ButtonKind::Primary, Icon::Play)) {
        overlayOpen_ = false;
        confirmCloseGame_ = false;
    }
    y += tk::kControlH + tk::kSpace2;
    if (ui.Button("ov-lib", {x, y, iw, tk::kControlH}, L(L"Return to library", L"Voltar à biblioteca"), ui::ButtonKind::Secondary, Icon::Library)) {
        out.stopGame = true;
        overlayOpen_ = false;
        confirmCloseGame_ = false;
    }
    y += tk::kControlH + tk::kSpace2;
    const float half = (iw - tk::kSpace2) * 0.5f;
    if (ui.Button("ov-fs", {x, y, half, tk::kControlH}, m.fullscreen ? L(L"Window", L"Janela") : L(L"Fullscreen", L"Tela cheia"),
                  ui::ButtonKind::Secondary, m.fullscreen ? Icon::ExitFullscreen : Icon::Fullscreen)) {
        autoEnteredFullscreen_ = false;
        out.requestedFullscreen = !m.fullscreen;
    }
    if (ui.Button("ov-disc", {x + half + tk::kSpace2, y, half, tk::kControlH}, L(L"Disconnect", L"Desconectar"), ui::ButtonKind::Secondary,
                  Icon::Disconnect)) {
        out.disconnect = true;
        overlayOpen_ = false;
        confirmCloseGame_ = false;
    }
    y += tk::kControlH + tk::kSpace2;
    if (!confirmCloseGame_) {
        if (ui.Button("ov-close-disc", {x, y, iw, tk::kControlH},
                      L(L"Disconnect & close game", L"Desconectar e fechar jogo"), ui::ButtonKind::Danger, Icon::Close)) {
            confirmCloseGame_ = true;
        }
    } else {
        if (ui.Button("ov-close-confirm", {x, y, half, tk::kControlH},
                      L(L"Confirm close", L"Confirmar fechar"), ui::ButtonKind::Danger, Icon::Close)) {
            out.closeGameAndDisconnect = true;
            overlayOpen_ = false;
            confirmCloseGame_ = false;
        }
        if (ui.Button("ov-close-cancel", {x + half + tk::kSpace2, y, half, tk::kControlH},
                      L(L"Cancel", L"Cancelar"), ui::ButtonKind::Secondary)) {
            confirmCloseGame_ = false;
        }
    }
    y += tk::kControlH + tk::kSpace4;
    {
        static std::wstring ovModes[3];
        ovModes[0] = L(L"Native fit", L"Ajuste nativo");
        ovModes[1] = L(L"Fill", L"Preencher");
        ovModes[2] = L(L"Stretch", L"Esticar");
        int pm = std::clamp(static_cast<int>(settings_.presentationMode), 0, 2);
        if (ui.Segmented("ov-pmode", {x, y, iw, tk::kControlSmallH}, ovModes, pm, L(L"Presentation mode", L"Modo de apresentação"))) {
            settings_.presentationMode = static_cast<PresentationMode>(pm);
            out.settingsChanged = true;
        }
        y += tk::kControlSmallH + tk::kSpace2;
        std::wstring aspectNote;
        if (m.metrics.letterboxOrigin == LetterboxOrigin::WindowedChromeAspectMismatch) {
            aspectNote = L(L"Black borders come from windowed mode (title bar/taskbar). Switch to Fullscreen to remove them.",
                           L"As bordas pretas vêm do modo janela (barra de título/tarefas). Ative Tela cheia para removê-las.");
        } else if (m.metrics.letterboxOrigin == LetterboxOrigin::HostAndClientAspectMismatch ||
                   m.metrics.letterboxOrigin == LetterboxOrigin::GameWindowAspectMismatch) {
            aspectNote = L(L"The game's aspect ratio differs from this display. Enable Host resolution matching, or choose Fill / Stretch above.",
                           L"A proporção do jogo difere deste monitor. Ative adaptação de resolução no Host ou escolha Preencher / Esticar acima.");
        }
        if (!aspectNote.empty()) {
            const float nh = c.Measure(aspectNote, T(tk::kTextCaption), iw, true).h;
            ui.Label({x, y, iw, nh}, aspectNote, T(tk::kTextCaption), p.warning, {HAlign::Left, VAlign::Top, true, false});
            y += nh + tk::kSpace3;
        } else {
            y += tk::kSpace3;
        }
    }

    ui.Label({x, y, iw, 20}, L(L"Audio", L"Áudio"), T(tk::kTextSmall, Weight::Semibold), p.textMuted);
    y += 26;
    if (ui.IconButton("ov-mute", {x, y, 36, 36}, settings_.muted ? Icon::VolumeMute : Icon::Volume,
                      settings_.muted ? L(L"Unmute", L"Ativar som") : L(L"Mute", L"Silenciar"))) {
        settings_.muted = !settings_.muted;
        out.settingsChanged = true;
    }
    float vol = static_cast<float>(settings_.volumePercent);
    if (ui.Slider("ov-vol", {x + 44, y, iw - 92, 36}, vol, 0, 100, L(L"Volume", L"Volume"))) {
        settings_.volumePercent = static_cast<int>(std::lround(vol));
        out.settingsChanged = true;
    }
    ui.Label({x + iw - 42, y, 42, 36}, std::format(L"{}%", settings_.volumePercent), T(tk::kTextSmall), p.text, {HAlign::Right});
    y += 42;
    c.DrawIcon(Icon::MicOff, {x + 2, y + 2, 18, 18}, p.textMuted);
    ui.Label({x + 30, y, iw - 30, 22}, L(L"Microphone: never transmitted", L"Microfone: nunca transmitido"), T(tk::kTextSmall), p.textMuted);
    y += 34;

    ui.Label({x, y, iw, 20}, L(L"Keyboard and mouse", L"Teclado e mouse"), T(tk::kTextSmall, Weight::Semibold), p.textMuted);
    y += 26;
    const auto info = DescribeInput(m);
    ui.StatusDot({x + 6, y + 10}, info.ok ? p.success : p.warning);
    ui.Label({x + 20, y, iw - 20, 22}, info.title, T(tk::kTextSmall, Weight::Semibold), p.text);
    y += 24;
    const float dh = c.Measure(info.detail, T(tk::kTextCaption), iw, true).h;
    ui.Label({x, y, iw, dh}, info.detail, T(tk::kTextCaption), p.textMuted, {HAlign::Left, VAlign::Top, true, false});
    y += dh + tk::kSpace3;
    const bool canCapture = m.inputEnabled && m.gameState == net::GameSessionState::Playing;
    if (ui.Button("ov-mouse", {x, y, iw, tk::kControlSmallH},
                  m.mouseCaptured ? L(L"Release mouse (Ctrl+Alt+M)", L"Liberar mouse (Ctrl+Alt+M)")
                                  : L(L"Capture mouse when I return", L"Capturar o mouse ao voltar"),
                  ui::ButtonKind::Ghost, Icon::Mouse, canCapture || m.mouseCaptured)) {
        out.mouseCapture = !m.mouseCaptured;
        if (!m.mouseCaptured) overlayOpen_ = false;
    }
    y += tk::kControlSmallH + tk::kSpace6;

    ui.Label({x, y, iw, 20}, L(L"Connection", L"Conexão"), T(tk::kTextSmall, Weight::Semibold), p.textMuted);
    y += 26;
    const auto& mt = m.metrics;
    const std::pair<std::wstring, std::wstring> rows[] = {
        {L(L"Resolution", L"Resolução"), mt.frameW ? std::format(L"{} × {}", mt.frameW, mt.frameH) : L"—"},
        {L"FPS", std::format(L"{:.0f}", mt.renderFps)},
        {L(L"Bitrate", L"Taxa de bits"), std::format(L"{:.1f} Mbps", mt.mbps)},
        {L"RTT", std::format(L"{:.1f} ms", mt.rttMs)},
        {L(L"Decode", L"Decodificação"), std::format(L"{:.2f} ms ({})", mt.decodeMs, m.softwareDecode ? L"CPU" : L"GPU")},
        {L(L"Dropped frames", L"Quadros descartados"), std::format(L"{}", mt.droppedFrames)},
        {L(L"Audio buffer", L"Buffer de áudio"), std::format(L"{:.0f} ms", mt.audioBufferMs)},
    };
    for (const auto& [k, v] : rows) {
        ui.Label({x, y, iw * 0.55f, 22}, k, T(tk::kTextSmall), p.textMuted);
        ui.Label({x + iw * 0.55f, y, iw * 0.45f, 22}, v, T(tk::kTextSmall, Weight::Semibold, Font::Mono), p.text, {HAlign::Right});
        y += 26;
    }
    ui.RequestRedrawIn(1000);
    y += tk::kSpace4;
    ui.EndScroll(y + off);
}

}  // namespace orbit::client

namespace orbit::client {

std::wstring ClientGamepadText(const ShellModel::GamepadView& g) {
    if (!g.enabled) return L(L"Off in Settings", L"Desativado nas configurações");
    if (!g.xinputAvailable) return L(L"XInput unavailable on this PC", L"XInput indisponível neste PC");
    if (g.detected == 0) return L(L"None detected", L"Nenhum detectado");
    return std::format(L"{} {} · {} {}", g.detected, L(L"detected", L"detectado(s)"), g.forwarded, L(L"forwarded", L"encaminhado(s)"));
}

std::wstring HostGamepadText(const ShellModel::GamepadView& g) {
    if (!g.host) return L(L"No status (Host older than R6.0 or not connected)", L"Sem status (Host anterior ao R6.0 ou desconectado)");
    int slots = 0;
    for (int i = 0; i < 4; ++i) slots += (g.host->connectedSlots >> i) & 1;
    switch (g.host->backend) {
        case net::GamepadBackendState::Unavailable:
            return L(L"ViGEmBus unavailable on the Host", L"ViGEmBus indisponível no Host");
        case net::GamepadBackendState::Disabled:
            return std::format(L"{} · {}", L(L"ViGEmBus ready", L"ViGEmBus pronto"), L(L"input paused", L"entrada pausada"));
        case net::GamepadBackendState::Ready:
            break;
    }
    return std::format(L"{} · {} {}", L(L"ViGEmBus ready", L"ViGEmBus pronto"), slots, L(L"connected", L"conectado(s)"));
}

}  // namespace orbit::client

namespace orbit::client {

// R7.0 Quick Overlay (Ctrl+Alt+O): compact, semi-transparent panel over the running stream. Remote input is
// paused while it is open (StreamInputMode() is false; the Client released held keys/buttons and neutralizes
// controllers), so every click and key here only drives the panel.
void ClientShell::DrawQuickOverlay(ui::Ui& ui, const ShellModel& m, ShellActions& out) {
    const auto& p = ui.P();
    auto& c = ui.Draw();
    const ui::Size vp = ui.Viewport();
    const float w = std::min(vp.w - 24, 600.0f);
    const float h = 360.0f;
    const Rect panel{(vp.w - w) * 0.5f, std::max(12.0f, vp.h * 0.08f), w, h};
    c.FillRound(panel, 14, p.surfaceRaised.WithAlpha(0.90f));
    c.StrokeRound(panel, 14, p.border, 1);
    const float x = panel.x + 18, iw = w - 36;
    float y = panel.y + 14;
    ui.Label({x, y, iw - 48, 24}, L(L"Quick menu", L"Menu rápido"), T(tk::kTextSubtitle, Weight::Semibold), p.text);
    ui.Label({x + 150, y + 3, 90, 20}, L"Ctrl+Alt+O", T(tk::kTextCaption), p.textMuted);
    if (m.decoderBacklog) {  // R8.1: the Client cannot keep up; the fix is one click away in Settings (lower FPS)
        ui.Label({x + 244, y + 3, iw - 294, 20}, L(L"Bottleneck decoder · try 60 FPS", L"Bottleneck decoder · tente 60 FPS"),
                 T(tk::kTextCaption, Weight::Semibold), p.warning);
    }
    if (ui.IconButton("qo-x", {panel.Right() - 46, y - 4, 32, 32}, Icon::Close, L(L"Close menu (Esc)", L"Fechar menu (Esc)")) ||
        ui.EscapePressed()) {
        ui.ConsumeEscape();
        quickOpen_ = false;
        quickConfirmClose_ = false;
    }
    y += 34;
    // Live pill: transport · FPS · RTT · UDP loss · codec (cut text shows its tooltip).
    const auto& mt = m.metrics;
    const std::wstring pill = std::format(L"{} · {:.0f} FPS · RTT {:.1f} ms · {} {:.2f}% · {}", W(mt.transport), mt.renderFps, mt.rttMs,
                                          L(L"UDP loss", L"perda UDP"), mt.udpLossPct, m.codecName);
    c.FillRound({x, y, iw, 30}, 15, Color{0, 0, 0, 0.35f});
    ui.Label({x + 14, y, iw - 28, 30}, pill, T(tk::kTextSmall, Weight::Medium, Font::Mono), p.text, {HAlign::Left, VAlign::Center});
    y += 42;
    // Bitrate presets: applied live by the Host (NVENC reconfigures without restarting capture).
    ui.Label({x, y, iw, 18}, std::format(L"{} · {} {:.1f} Mbps", L(L"Bitrate", L"Taxa de bits"), L(L"now", L"agora"), m.liveBitrateKbps / 1000.0),
             T(tk::kTextCaption, Weight::Semibold), p.textMuted);
    y += 22;
    {
        const auto& presets = QuickBitratePresets(m.streamConfig.fps);  // R8.1: 12-45 Mbps from 90 fps
        const float gap = 8, bw = (iw - gap * (presets.size() - 1)) / presets.size();
        for (std::size_t i = 0; i < presets.size(); ++i) {
            const auto kbps = presets[i];
            ui.PushId(i);
            const bool current = m.liveBitrateKbps == kbps;
            if (ui.Button("qo-br", {x + i * (bw + gap), y, bw, tk::kControlSmallH}, std::format(L"{} Mbps", kbps / 1000),
                          current ? ui::ButtonKind::Primary : ui::ButtonKind::Secondary)) {
                out.quickBitrateKbps = kbps;
            }
            ui.PopId();
        }
    }
    y += tk::kControlSmallH + 14;
    // Quick toggles (two columns).
    struct QuickToggle {
        const char* id;
        std::wstring label;
        bool value;
    };
    bool stats = settings_.showStatsOverlay, fs = m.fullscreen, pacing = settings_.lowLatencyPacing, abr = settings_.adaptiveBitrate;
    const QuickToggle toggles[] = {
        {"qo-stats", L(L"Statistics overlay", L"Overlay de estatísticas"), stats},
        {"qo-fs", L(L"Borderless fullscreen", L"Tela cheia sem borda"), fs},
        {"qo-pacing", L(L"Low-latency pacing", L"Pacing de baixa latência"), pacing},
        {"qo-abr", L(L"Adaptive bitrate (ABR)", L"Taxa de bits adaptativa (ABR)"), abr},
    };
    const float colW = (iw - 16) / 2;
    for (std::size_t i = 0; i < std::size(toggles); ++i) {
        const float tx = x + (i % 2) * (colW + 16), ty = y + (i / 2) * 34;
        ui.Label({tx, ty, colW - 54, tk::kControlH}, toggles[i].label, T(tk::kTextSmall), p.text, {HAlign::Left, VAlign::Center});
        bool v = toggles[i].value;
        if (ui.Toggle(toggles[i].id, {tx + colW - 44, ty, 44, tk::kControlH}, toggles[i].label, v)) {
            switch (i) {
                case 0: settings_.showStatsOverlay = v; out.settingsChanged = true; break;
                case 1: autoEnteredFullscreen_ = v; out.requestedFullscreen = v; break;  // entered here: restored when the session ends
                case 2: settings_.lowLatencyPacing = v; out.settingsChanged = true; break;
                default: settings_.adaptiveBitrate = v; out.settingsChanged = true; break;
            }
        }
    }
    y += 2 * 34 + 8;
    // R9.0: stream volume on this PC (the Host's own volume is not touched).
    if (ui.IconButton("qo-mute", {x, y, 32, 32}, settings_.muted ? Icon::VolumeMute : Icon::Volume,
                      L(L"Mute audio", L"Áudio mudo"))) {
        settings_.muted = !settings_.muted;
        out.settingsChanged = true;
    }
    ui.Label({x + 42, y, 150, 32}, L(L"Stream volume", L"Volume da transmissão"), T(tk::kTextSmall), p.text, {HAlign::Left, VAlign::Center});
    float vol = static_cast<float>(settings_.volumePercent);
    if (ui.Slider("qo-vol", {x + 200, y, iw - 256, 32}, vol, 0, 100, L(L"Stream volume", L"Volume da transmissão"))) {
        settings_.volumePercent = static_cast<int>(std::lround(vol));
        out.settingsChanged = true;
    }
    ui.Label({x + iw - 48, y, 48, 32}, std::format(L"{}%", settings_.volumePercent), T(tk::kTextSmall), p.text, {HAlign::Right, VAlign::Center});
    y += 42;
    // Quick actions: two per row (the pt-BR labels are long), then "Fechar menu (Esc)" full width.
    const float bw = (iw - 8) / 2;
    if (ui.Button("qo-disc", {x, y, bw, tk::kControlSmallH}, L(L"Disconnect", L"Desconectar"), ui::ButtonKind::Secondary, Icon::Disconnect)) {
        out.disconnect = true;
        quickOpen_ = false;
    }
    if (!quickConfirmClose_) {
        if (ui.Button("qo-close-game", {x + bw + 8, y, bw, tk::kControlSmallH}, L(L"Disconnect & close game", L"Desconectar e fechar jogo"),
                      ui::ButtonKind::Danger, Icon::Close)) {
            quickConfirmClose_ = true;
        }
    } else if (ui.Button("qo-close-confirm", {x + bw + 8, y, bw, tk::kControlSmallH}, L(L"Confirm close", L"Confirmar fechar"),
                         ui::ButtonKind::Danger, Icon::Close)) {
        out.closeGameAndDisconnect = true;
        quickOpen_ = false;
        quickConfirmClose_ = false;
    }
    y += tk::kControlSmallH + 8;
    if (ui.Button("qo-back", {x, y, iw, tk::kControlSmallH}, L(L"Close menu (Esc)", L"Fechar menu (Esc)"), ui::ButtonKind::Primary,
                  Icon::Play)) {
        quickOpen_ = false;
        quickConfirmClose_ = false;
    }
}

}  // namespace orbit::client

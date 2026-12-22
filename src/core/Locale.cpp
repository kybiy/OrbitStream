#include "core/Locale.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cctype>

namespace orbit {
namespace {

std::atomic<Language> g_language{DetectSystemLanguage()};

struct LocaleEntry {
    StrId id;
    std::string_view en;
    std::string_view ptBr;
};

constexpr std::array<LocaleEntry, static_cast<std::size_t>(StrId::Count)> kEntries{{
    {StrId::LanguageLabel, "Lang:", "Idioma:"},
    {StrId::CopyBtn, "Copy", "Copiar"},
    {StrId::CopiedBtn, "Copied!", "Copiado!"},
    {StrId::RemoveBtn, "Remove", "Remover"},
    {StrId::CloseBtn, "Close", "Fechar"},
    {StrId::SaveBtn, "Save", "Salvar"},
    {StrId::CancelBtn, "Cancel", "Cancelar"},
    {StrId::BrowseBtn, "Browse...", "Procurar..."},
    {StrId::PortLabel, "Port:", "Porta:"},

    {StrId::HostTitle, "OrbitStream Host — Game-Only Remote Play", "OrbitStream Host — Jogo Remoto"},
    {StrId::SectionPairing, "Connection & Security Pairing", "Conexao e Pareamento Seguro"},
    {StrId::InvitationLabel, "Pairing Invite:", "Convite:"},
    {StrId::CopyInviteBtn, "Copy Invite", "Copiar Convite"},
    {StrId::PairingCodeLabel, "Pairing Code:", "Codigo:"},
    {StrId::NewCodeBtn, "New Code", "Novo Codigo"},
    {StrId::CodeExpired, "expired", "expirado"},
    {StrId::TlsFpLabel, "TLS SHA-256:", "TLS SHA-256:"},
    {StrId::StatusLabel, "Status:", "Status:"},
    {StrId::StatusStopped, "Stopped — click Start Hosting to listen.", "Parado — clique em Iniciar Host."},
    {StrId::ResolutionLabel, "Resolution:", "Resolucao:"},
    {StrId::FpsLabel, "FPS:", "FPS:"},
    {StrId::BitrateLabel, "Bitrate:", "Bitrate:"},
    {StrId::AllowLanCheck, "Allow LAN (0.0.0.0 + TLS)", "Permitir LAN (0.0.0.0 + TLS)"},
    {StrId::EncryptTlsCheck, "Encrypt (TLS)", "Criptografar (TLS)"},
    {StrId::ConsentCheck, "Consent prompt", "Pedir confirmacao"},
    {StrId::DesktopDiagCheck, "Desktop diag", "Diag. desktop"},
    {StrId::AllowInputCheck, "Allow Remote Input (focused game only)", "Permitir Entrada Remota (apenas jogo focado)"},
    {StrId::EmergencyStopBtn, "Emergency Stop Input", "Parar Entrada (Emergencia)"},
    {StrId::SectionLibrary, "Authorized Games Library (client sees only enabled games & covers):",
     "Biblioteca de Jogos Autorizados (cliente ve apenas jogos e capas liberados):"},
    {StrId::AddGameBtn, "Add Game...", "Adicionar Jogo..."},
    {StrId::EditGameBtn, "Edit...", "Editar..."},
    {StrId::ArtworkBtn, "Cover...", "Capa..."},
    {StrId::ToggleRemoteBtn, "Toggle Remote", "Ativar / Pausar"},
    {StrId::SectionDevices, "Paired Devices (revoked devices cannot reconnect):",
     "Dispositivos Pareados (revogados nao reconectam):"},
    {StrId::RevokeRestoreBtn, "Revoke / Restore", "Revogar / Restaurar"},
    {StrId::StartHostingBtn, "Start Hosting", "Iniciar Host"},
    {StrId::StopHostingBtn, "Stop Hosting", "Parar Host"},
    {StrId::DisconnectClientBtn, "Disconnect Client", "Desconectar Cliente"},
    {StrId::StopGameBtn, "Stop Game", "Fechar Jogo"},
    {StrId::ForceKeyframeBtn, "Force Keyframe", "Forcar Keyframe"},
    {StrId::SectionStats, "Streaming Statistics:", "Estatisticas de Transmissao:"},
    {StrId::GameDlgTitleLabel, "Game Title:", "Titulo do Jogo:"},
    {StrId::GameDlgArgsLabel, "Launch Arguments (host-only, optional):", "Argumentos de Lancamento (somente host, opcional):"},
    {StrId::GameDlgSteamIdLabel, "Steam AppID (0 = direct executable):", "Steam AppID (0 = executavel direto):"},
    {StrId::GameDlgGameExeLabel, "Target Game Process EXE (optional override):", "Executavel Real do Jogo (opcional):"},
    {StrId::GameDlgTimeoutLabel, "Launch Timeout (seconds, 10..900):", "Tempo Limite de Lancamento (segundos, 10..900):"},
    {StrId::GameDlgSteamDetectedFmt, "Detected Steam appmanifest: AppID {} ({})", "Steam appmanifest detectado: AppID {} ({})"},

    {StrId::ConsentTitle, "OrbitStream — Allow connection?", "OrbitStream — Permitir conexao?"},
    {StrId::ConsentHeader, "A remote OrbitStream client authenticated with your pairing code.",
     "Um cliente OrbitStream autenticou com o seu codigo de pareamento."},
    {StrId::ConsentBodyFmt,
     "Client: {}\nAddress: {}\n\nAllow this device to view authorized games and pair for future connections?",
     "Cliente: {}\nEndereco: {}\n\nPermitir que este dispositivo veja jogos autorizados e fique pareado?"},
    {StrId::ConsentAllowBtn, "Allow streaming", "Permitir conexao"},
    {StrId::ConsentDenyBtn, "Deny", "Recusar"},

    {StrId::ClientTitle, "OrbitStream Client — Game-Only Remote Play", "OrbitStream Client — Jogo Remoto"},
    {StrId::HostLabel, "Host:", "Host:"},
    {StrId::CodeLabel, "Code:", "Codigo:"},
    {StrId::ConnectBtn, "Connect", "Conectar"},
    {StrId::DisconnectBtn, "Disconnect", "Desconectar"},
    {StrId::GameLabel, "Game:", "Jogo:"},
    {StrId::PlayBtn, "Play", "Jogar"},
    {StrId::ReturnLibraryBtn, "Return to Library", "Voltar a Biblioteca"},
    {StrId::MuteBtn, "Mute", "Silenciar"},
    {StrId::UnmuteBtn, "Unmute", "Ativar Som"},
    {StrId::VolLabel, "Vol:", "Vol:"},
    {StrId::FullscreenBtn, "Fullscreen", "Tela Cheia"},
    {StrId::ExitFullscreenBtn, "Windowed", "Janela"},
    {StrId::ClientIdleHint,
     "Paste the host pairing invite (orbit://...) into Host, enter the pairing code the first time, and click Connect.\n"
     "Paired hosts reconnect automatically without a code.\n\n"
     "[F11] fullscreen   [F2] toggle stats overlay   [Esc] leave fullscreen",
     "Cole o convite de pareamento do host (orbit://...) no campo Host, digite o codigo na primeira vez e clique em Conectar.\n"
     "Hosts ja pareados reconectam automaticamente sem codigo.\n\n"
     "[F11] tela cheia   [F2] alternar metricas   [Esc] sair da tela cheia"},
    {StrId::ClientLibraryHeader, "Authorized Games Library", "Biblioteca de Jogos Autorizados"},
    {StrId::ClientLibrarySubheader, "Click a game card or Play button to launch and stream only that game.",
     "Clique em um jogo ou no botao Jogar para iniciar e transmitir apenas esse jogo."},
    {StrId::ClientEmptyLibrary,
     "No enabled games on the host. Add a game on the host and ensure Remote Access is ON.",
     "Nenhum jogo habilitado no host. Adicione um jogo no host e ative o acesso remoto."},
    {StrId::ClientLaunchingTitle, "Starting game...", "Iniciando jogo..."},
    {StrId::ClientWaitingWindowTitle, "Waiting for game window...", "Aguardando janela do jogo..."},
    {StrId::ClientReturningTitle, "Returning safely to library...", "Retornando com seguranca a biblioteca..."},
    {StrId::ClientNoCover, "GAME", "JOGO"},

    {StrId::ErrLaunchFailed, "Game launch failed", "Falha ao iniciar o jogo"},
    {StrId::ErrWindowTimeout, "The game window did not appear", "Janela do jogo nao apareceu a tempo"},
    {StrId::ErrCaptureFailed, "Game capture could not start", "Falha ao iniciar a captura do jogo"},
    {StrId::ErrGameExited, "The game closed", "O jogo foi fechado"},
    {StrId::ErrGameCrashed, "The game crashed", "O jogo encerrou com falha"},
    {StrId::ErrAudioUnavailable, "Game audio unavailable", "Audio do jogo indisponivel"},
    {StrId::ErrNotAuthorized, "Game not authorised on the host", "Jogo nao autorizado no host"},
    {StrId::ErrHostError, "Host error", "Erro no host"},
    {StrId::ErrNotice, "Notice", "Aviso"},
}};

constexpr bool ValidateTableOrder() noexcept {
    for (std::size_t i = 0; i < kEntries.size(); ++i) {
        if (static_cast<std::size_t>(kEntries[i].id) != i) return false;
    }
    return true;
}
static_assert(ValidateTableOrder(), "Locale table entries must match StrId enum order");

}  // namespace

Language DetectSystemLanguage() noexcept {
    const LANGID langId = ::GetUserDefaultUILanguage();
    return PRIMARYLANGID(langId) == LANG_PORTUGUESE ? Language::PortugueseBr : Language::English;
}

std::optional<Language> ParseLanguage(std::string_view text) noexcept {
    std::string lower;
    lower.reserve(text.size());
    for (char c : text) {
        if (c == ' ' || c == '\t') continue;
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (lower == "en" || lower == "en-us" || lower == "en_us" || lower == "english") {
        return Language::English;
    }
    if (lower == "pt" || lower == "pt-br" || lower == "pt_br" || lower == "ptbr" || lower == "portuguese" ||
        lower == "portugues") {
        return Language::PortugueseBr;
    }
    return std::nullopt;
}

std::string_view LanguageCode(Language lang) noexcept {
    switch (lang) {
        case Language::English: return "en";
        case Language::PortugueseBr: return "pt-BR";
    }
    return "en";
}

Language CurrentLanguage() noexcept { return g_language.load(std::memory_order_acquire); }

void SetCurrentLanguage(Language lang) noexcept { g_language.store(lang, std::memory_order_release); }

std::string_view Tr(StrId id, Language lang) noexcept {
    const auto idx = static_cast<std::size_t>(id);
    if (idx >= kEntries.size()) return {};
    switch (lang) {
        case Language::English: return kEntries[idx].en;
        case Language::PortugueseBr: return kEntries[idx].ptBr;
    }
    return kEntries[idx].en;
}

std::wstring TrW(StrId id, Language lang) {
    const std::string_view utf8 = Tr(id, lang);
    if (utf8.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

}  // namespace orbit

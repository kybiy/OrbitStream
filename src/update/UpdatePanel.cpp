#include "update/UpdatePanel.h"

#include <algorithm>
#include <format>

#include "client/ClientShell.h"  // client::L
#include "platform/Win32.h"

namespace orbit::update {

namespace tk = ui::tokens;
using client::L;

namespace {
std::wstring W(std::string_view s) { return platform::Utf8ToWide(s); }
ui::TextStyle T(float size, ui::Weight w = ui::Weight::Regular) { return {size, w, ui::Font::Text}; }
}  // namespace

std::wstring StatusText(const UpdateView& v) {
    switch (v.state) {
        case UpdateState::Idle:
            if (v.lastResult.starts_with("ok")) return L(L"The update was installed.", L"A atualização foi instalada.");
            if (v.lastResult.starts_with("rolled back")) return L(L"The update failed; the previous version was put back.", L"A atualização falhou; a versão anterior foi restaurada.");
            if (!v.lastResult.empty()) return L(L"The update did not finish. See .backup in the program folder.", L"A atualização não terminou. Veja .backup na pasta do programa.");
            return v.configured ? L(L"Not checked yet", L"Ainda não verificado") : L(L"Enter the GitHub repository below", L"Informe o repositório do GitHub abaixo");
        case UpdateState::Checking: return L(L"Checking…", L"Verificando…");
        case UpdateState::UpToDate: return L(L"You have the latest version", L"Você já está na versão mais recente");
        case UpdateState::Available: return std::format(L"{}: {}", L(L"New version available", L"Nova versão disponível"), W(v.available));
        case UpdateState::Downloading:
            return v.progress >= 1.0f ? std::wstring(L(L"Verifying and unpacking…", L"Verificando e extraindo…"))
                                      : std::format(L"{} {} · {:.0f}%", L(L"Downloading", L"Baixando"), W(v.available), v.progress * 100);
        case UpdateState::Ready: return L(L"Verified. Restarting…", L"Verificada. Reiniciando…");
        case UpdateState::Failed: break;
    }
    switch (v.error) {
        case UpdateError::NotConfigured: return L(L"Enter the GitHub repository below", L"Informe o repositório do GitHub abaixo");
        case UpdateError::NoRelease: return L(L"No published version there (or the repository is private)", L"Nenhuma versão publicada (ou repositório privado)");
        case UpdateError::BadFeed: return L(L"The answer is not a valid release", L"A resposta não é uma versão válida");
        case UpdateError::MissingAssets: return L(L"The release lacks the .zip or its SHA256SUMS.txt", L"Falta o .zip ou o SHA256SUMS.txt na versão");
        case UpdateError::HashMismatch: return L(L"SHA-256 does not match: download deleted", L"SHA-256 não confere: download apagado");
        case UpdateError::UnsafePackage: return L(L"Unsafe package refused and deleted", L"Pacote inseguro recusado e apagado");
        case UpdateError::ExtractFailed: return L(L"The package could not be unpacked", L"Não foi possível extrair o pacote");
        case UpdateError::NotWritable: return L(L"No permission to write to the program folder", L"Sem permissão para gravar na pasta do programa");
        case UpdateError::Cancelled: return L(L"Cancelled", L"Cancelado");
        case UpdateError::SwapFailed: return L(L"The installer could not start", L"Não foi possível iniciar a instalação");
        default: return L(L"Could not reach the server", L"Não foi possível acessar o servidor");
    }
}

void DrawUpdatePanel(ui::Ui& ui, const ui::Rect& box, float labelW, const UpdateView& v, std::string& feed, bool& checkOnStart, bool busy, UpdatePanelActions& out) {
    const auto& p = ui.P();
    const float x = box.x + 20, ctrlX = box.x + 20 + labelW, ctrlW = box.w - labelW - 40;
    ui.Panel(box);
    ui.Label({x, box.y + 16, box.w - 40, 22}, L(L"Updates", L"Atualizações"), T(tk::kTextSubtitle, ui::Weight::Semibold), p.text);
    float y = box.y + 52;
    const auto label = [&](std::wstring_view t, std::wstring_view hint) {
        ui.Label({x, y, labelW - 12, 22}, t, T(tk::kTextBody), p.text);
        ui.Label({x, y + 20, labelW - 12, 18}, hint, T(tk::kTextCaption), p.textMuted);
    };
    const bool working = v.state == UpdateState::Checking || v.state == UpdateState::Downloading || v.state == UpdateState::Ready;
    const bool offer = v.state == UpdateState::Available || v.state == UpdateState::Downloading || v.state == UpdateState::Ready;
    const std::wstring status = StatusText(v);
    const ui::Color color = v.state == UpdateState::Failed ? p.danger : v.state == UpdateState::UpToDate ? p.success : offer ? p.accent : p.textMuted;

    ui.Label({x, y, labelW - 12, 22}, std::format(L"{}: {}", L(L"Installed version", L"Versão instalada"), W(v.current)), T(tk::kTextBody), p.text);
    if (ui.Button("up-check", {ctrlX + ctrlW - 190, y, 190, tk::kControlH}, L(L"Check for updates", L"Verificar atualizações"), ui::ButtonKind::Secondary,
                  ui::Icon::Refresh, !working && v.configured)) {
        out.check = true;
    }
    y += 44;
    ui.Label({x, y, box.w - 40 - (offer ? 210 : 0), 32}, status, T(tk::kTextBody, ui::Weight::Medium), color, {ui::HAlign::Left, ui::VAlign::Center});
    if (v.state == UpdateState::Available) {
        if (ui.Button("up-install", {ctrlX + ctrlW - 190, y, 190, tk::kControlH}, L(L"Update and restart", L"Atualizar e reiniciar"), ui::ButtonKind::Primary,
                      ui::Icon::Download, !busy)) {
            out.install = true;
        }
        if (busy) ui.Label({x, y + 28, box.w - 40, 16}, L(L"End the current session to update.", L"Encerre a sessão atual para atualizar."), T(tk::kTextCaption), p.warning);
    } else if (v.state == UpdateState::Downloading) {
        ui.ProgressBar({x, y + 32, box.w - 40, 5}, std::clamp(v.progress, 0.0f, 1.0f), p.accent);
        if (ui.Button("up-cancel", {ctrlX + ctrlW - 110, y - 2, 110, 30}, L(L"Cancel", L"Cancelar"), ui::ButtonKind::Secondary)) out.cancel = true;
    }
    y += 52;
    label(L(L"Check at start", L"Verificar ao iniciar"), L(L"Never installs by itself", L"Nunca instala sozinho"));
    if (ui.Toggle("up-start", {ctrlX + ctrlW - 44, y, 44, tk::kControlH}, L(L"Check at start", L"Verificar ao iniciar"), checkOnStart)) out.settingsChanged = true;
    y += 52;
    label(L(L"GitHub repository", L"Repositório do GitHub"), L(L"owner/repository or https URL", L"dono/repositório ou URL https"));
    std::wstring text = W(feed);
    ui::FieldOptions fo;
    fo.maxLength = 200;
    if (ui.TextField("up-feed", {ctrlX, y, ctrlW, tk::kControlH}, text, L(L"owner/repository", L"dono/repositorio"), L(L"GitHub repository", L"Repositório do GitHub"), fo)) {
        feed = platform::WideToUtf8(text);
        std::erase_if(feed, [](char c) { return static_cast<unsigned char>(c) <= 32; });
        out.settingsChanged = true;
    }
}

}  // namespace orbit::update

#include "host/ConsentPrompt.h"

#include <windows.h>
#include <commctrl.h>

#include <format>

#include "core/Locale.h"
#include "platform/Win32.h"

namespace orbit::host {
namespace {

struct PromptState {
    UINT timeoutMs;
};

HRESULT CALLBACK Callback(HWND hwnd, UINT msg, WPARAM wParam, LPARAM, LONG_PTR ref) {
    auto* state = reinterpret_cast<PromptState*>(ref);
    if (msg == TDN_CREATED) {
        ::SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        ::SetForegroundWindow(hwnd);
    } else if (msg == TDN_TIMER && static_cast<UINT>(wParam) >= state->timeoutMs) {
        ::SendMessageW(hwnd, TDM_CLICK_BUTTON, IDNO, 0);  // no answer = deny
    }
    return S_OK;
}

}  // namespace

bool AskLocalUserConsent(const std::string& clientName, const std::string& peer, std::uint32_t timeoutSeconds) {
    const std::wstring title = TrW(StrId::ConsentTitle);
    const std::wstring main = TrW(StrId::ConsentHeader);
    std::wstring body = platform::Utf8ToWide(std::vformat(
        Tr(StrId::ConsentBodyFmt), std::make_format_args(clientName, peer)));
    if (timeoutSeconds > 0) {
        body += platform::Utf8ToWide(CurrentLanguage() == Language::PortugueseBr
                                         ? std::format("\n\nSe nao responder em {} s, a conexao sera recusada.", timeoutSeconds)
                                         : std::format("\n\nAuto-denied if unanswered within {} s.", timeoutSeconds));
    }

    const std::wstring allowTxt = TrW(StrId::ConsentAllowBtn);
    const std::wstring denyTxt = TrW(StrId::ConsentDenyBtn);
    PromptState state{timeoutSeconds * 1000};
    TASKDIALOG_BUTTON buttons[] = {{IDYES, allowTxt.c_str()}, {IDNO, denyTxt.c_str()}};
    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.dwFlags = TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    cfg.pszWindowTitle = title.c_str();
    cfg.pszMainIcon = TD_SHIELD_ICON;
    cfg.pszMainInstruction = main.c_str();
    cfg.pszContent = body.c_str();
    cfg.pButtons = buttons;
    cfg.cButtons = static_cast<UINT>(std::size(buttons));
    cfg.nDefaultButton = IDNO;
    cfg.pfCallback = Callback;
    cfg.lpCallbackData = reinterpret_cast<LONG_PTR>(&state);
    int pressed = IDNO;
    if (FAILED(::TaskDialogIndirect(&cfg, &pressed, nullptr, nullptr))) return false;
    return pressed == IDYES;
}

}  // namespace orbit::host

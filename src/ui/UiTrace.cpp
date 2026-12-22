#include "ui/UiTrace.h"

#include <windows.h>

#include <cstdio>
#include <string>


namespace orbit::ui {

namespace {
std::string Utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
const std::wstring& TracePath() {
    static const std::wstring path = [] {
        wchar_t buf[MAX_PATH]{};
        const DWORD n = ::GetEnvironmentVariableW(L"ORBITSTREAM_UI_TRACE", buf, MAX_PATH);
        return n > 0 && n < MAX_PATH ? std::wstring(buf, n) : std::wstring();
    }();
    return path;
}
}  // namespace

void TraceFrame(const Ui& ui, float scale) {
    const auto& path = TracePath();
    if (path.empty()) return;
    const auto& els = ui.CurrentElements();
    if (const auto clicked = ui.ClickedId()) {
        for (const auto& e : els) {
            if (e.id != clicked) continue;
            FILE* f = nullptr;
            if (_wfopen_s(&f, path.c_str(), L"ab") == 0 && f) {
                const auto line = "click\t" + Utf8(e.name) + "\n";
                std::fwrite(line.data(), 1, line.size(), f);
                std::fclose(f);
            }
            break;
        }
    }
    std::string out;
    for (const auto& e : els) {
        if (!e.focusable || e.blocker || e.scrollArea || e.visible.w <= 0 || e.visible.h <= 0) continue;
        out += std::to_string(e.id) + "\t" + std::to_string(static_cast<int>(e.visible.x * scale)) + "\t" +
               std::to_string(static_cast<int>(e.visible.y * scale)) + "\t" + std::to_string(static_cast<int>(e.visible.w * scale)) +
               "\t" + std::to_string(static_cast<int>(e.visible.h * scale)) + "\t" + (e.disabled ? "1" : "0") + "\t" +
               Utf8(e.name) + "\n";
    }
    const std::wstring tmp = path + L".elements.tmp", dst = path + L".elements";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") == 0 && f) {
        std::fwrite(out.data(), 1, out.size(), f);
        std::fclose(f);
        ::MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

}  // namespace orbit::ui

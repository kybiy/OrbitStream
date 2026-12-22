#include "host/SteamLocator.h"

#include <windows.h>

#include <algorithm>
#include <charconv>
#include <iterator>
#include <vector>
#include <cwctype>
#include <format>
#include <fstream>
#include <sstream>

#include "platform/Win32.h"

namespace orbit::host {
namespace {

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

// Reads quoted tokens from Valve KeyValues text; returns false at end of input.
bool NextToken(std::string_view& text, std::string& out, bool& isBrace) {
    out.clear();
    isBrace = false;
    while (!text.empty()) {
        const char c = text.front();
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            text.remove_prefix(1);
        } else if (c == '/' && text.size() > 1 && text[1] == '/') {
            const auto nl = text.find('\n');
            text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        } else {
            break;
        }
    }
    if (text.empty()) return false;
    if (text.front() == '{' || text.front() == '}') {
        out.push_back(text.front());
        isBrace = true;
        text.remove_prefix(1);
        return true;
    }
    if (text.front() != '"') {
        const auto end = text.find_first_of(" \t\r\n{}\"");
        out.assign(text.substr(0, end));
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end);
        return true;
    }
    text.remove_prefix(1);
    while (!text.empty() && text.front() != '"') {
        if (text.front() == '\\' && text.size() > 1) {
            out.push_back(text[1]);
            text.remove_prefix(2);
        } else {
            out.push_back(text.front());
            text.remove_prefix(1);
        }
        if (out.size() > 4096) return false;
    }
    if (!text.empty()) text.remove_prefix(1);
    return true;
}

Result<std::string> ReadSmallFile(const std::filesystem::path& p) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    if (ec) return MakeError(ErrorCode::Unavailable, "Steam manifest not found");
    if (sz > 1024 * 1024) return MakeError(ErrorCode::InvalidArgument, "Steam manifest larger than 1 MiB");
    std::ifstream in(p, std::ios::binary);
    if (!in) return MakeError(ErrorCode::IoError, "cannot open Steam manifest");
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

Result<SteamAppManifest> ParseSteamAppManifest(std::string_view text) {
    SteamAppManifest m;
    std::string tok, key;
    bool brace = false;
    int depth = 0;
    bool haveKey = false;
    while (NextToken(text, tok, brace)) {
        if (brace) {
            depth += tok == "{" ? 1 : -1;
            haveKey = false;
            if (depth < 0) return MakeError(ErrorCode::InvalidArgument, "unbalanced braces in Steam manifest");
            continue;
        }
        if (!haveKey) {
            key = tok;
            haveKey = true;
            continue;
        }
        haveKey = false;
        if (depth != 1) continue;  // only AppState's direct children
        if (key == "appid") {
            std::uint32_t v = 0;
            const auto [p, err] = std::from_chars(tok.data(), tok.data() + tok.size(), v);
            if (err != std::errc{} || p != tok.data() + tok.size() || v == 0) {
                return MakeError(ErrorCode::InvalidArgument, "invalid appid in Steam manifest");
            }
            m.appId = v;
        } else if (key == "name") {
            m.name = tok;
        } else if (key == "installdir") {
            m.installDir = tok;
        } else if (key == "buildid") {
            m.buildId = tok;
        }
    }
    if (m.appId == 0 || m.installDir.empty()) {
        return MakeError(ErrorCode::InvalidArgument, "Steam manifest lacks appid or installdir");
    }
    if (m.installDir.find_first_of("\\/:") != std::string::npos || m.installDir == "." || m.installDir == "..") {
        return MakeError(ErrorCode::InvalidArgument, "Steam manifest installdir is not a plain folder name");
    }
    return m;
}

std::optional<SteamPathInfo> SplitSteamPath(const std::filesystem::path& exePath) {
    std::vector<std::filesystem::path> parts(exePath.begin(), exePath.end());
    for (std::size_t i = 0; i + 2 < parts.size(); ++i) {
        if (Lower(parts[i].wstring()) == L"steamapps" && Lower(parts[i + 1].wstring()) == L"common") {
            std::filesystem::path steamapps;
            for (std::size_t j = 0; j <= i; ++j) steamapps /= parts[j];
            return SteamPathInfo{steamapps, parts[i + 2].wstring()};
        }
    }
    return std::nullopt;
}

Result<SteamAppManifest> DetectSteamApp(const std::filesystem::path& exePath) {
    const auto info = SplitSteamPath(exePath);
    if (!info) return MakeError(ErrorCode::Unavailable, "executable is not inside a Steam library (steamapps\\common)");
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(info->steamappsDir, ec)) {
        const auto name = Lower(entry.path().filename().wstring());
        if (!name.starts_with(L"appmanifest_") || !name.ends_with(L".acf")) continue;
        auto text = ReadSmallFile(entry.path());
        if (!text) continue;
        auto m = ParseSteamAppManifest(*text);
        if (!m) continue;
        if (Lower(platform::Utf8ToWide(m->installDir)) == Lower(info->installDir)) return *m;
    }
    return MakeError(ErrorCode::Unavailable, "no Steam app manifest owns this install folder");
}

Result<SteamAppManifest> VerifySteamAppForExecutable(std::uint32_t appId, const std::filesystem::path& exePath) {
    const auto info = SplitSteamPath(exePath);
    if (!info) {
        return MakeError(ErrorCode::InvalidArgument,
                         "Steam launch requires the game executable to be inside <library>\\steamapps\\common");
    }
    auto text = ReadSmallFile(info->steamappsDir / std::format(L"appmanifest_{}.acf", appId));
    if (!text) {
        return MakeError(ErrorCode::Unavailable, std::format("Steam AppID {} is not installed in this Steam library", appId));
    }
    auto m = ParseSteamAppManifest(*text);
    if (!m) return std::unexpected(m.error());
    if (m->appId != appId || Lower(platform::Utf8ToWide(m->installDir)) != Lower(info->installDir)) {
        return MakeError(ErrorCode::PermissionDenied,
                         std::format("Steam AppID {} does not own the configured game folder", appId));
    }
    return *m;
}

Result<std::filesystem::path> FindSteamExecutable() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD size = sizeof(buf);
    LSTATUS st = ::RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe", RRF_RT_REG_SZ, nullptr, buf, &size);
    std::filesystem::path exe;
    if (st == ERROR_SUCCESS) {
        exe = buf;
    } else {
        size = sizeof(buf);
        st = ::RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &size);
        if (st != ERROR_SUCCESS) return MakeError(ErrorCode::Unavailable, "Steam is not installed for this Windows user");
        exe = std::filesystem::path(buf) / L"steam.exe";
    }
    exe.make_preferred();
    std::error_code ec;
    if (Lower(exe.filename().wstring()) != L"steam.exe" || !std::filesystem::is_regular_file(exe, ec)) {
        return MakeError(ErrorCode::Unavailable, "steam.exe registered for this user was not found");
    }
    return exe;
}

}  // namespace orbit::host

namespace orbit::host {
namespace {

std::wstring Lower(std::wstring_view s) {
    std::wstring o(s);
    for (auto& ch : o) ch = static_cast<wchar_t>(std::towlower(ch));
    return o;
}

}  // namespace

std::vector<std::filesystem::path> ParseSteamLibraryFolders(std::string_view text) {
    std::vector<std::filesystem::path> out;
    std::size_t pos = 0;
    while ((pos = text.find("\"path\"", pos)) != std::string_view::npos) {
        pos += 6;
        const auto q1 = text.find('"', pos);
        if (q1 == std::string_view::npos) break;
        // Only whitespace may separate the key from its value.
        if (text.substr(pos, q1 - pos).find_first_not_of(" \t\r\n") != std::string_view::npos) continue;
        std::string value;
        std::size_t i = q1 + 1;
        for (; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) ++i;  // VDF escapes: "\\\\" -> "\\"
            value.push_back(text[i]);
        }
        pos = i + 1;
        if (!value.empty() && value.size() < 1024) out.emplace_back(platform::Utf8ToWide(value));
    }
    return out;
}

bool IsHelperExecutableName(std::wstring_view fileName) {
    static constexpr std::wstring_view kHelpers[] = {
        L"crash",  L"unins",   L"setup",      L"redist",     L"vc_",       L"vcredist",  L"dxsetup",  L"dotnet",
        L"ue4prereq", L"prereq", L"easyanticheat", L"beservice", L"battleye", L"launcherhelper", L"cefprocess",
        L"cef",    L"report",  L"helper",     L"updater",    L"installer", L"touchup",   L"cleanup",  L"diagnostic",
        L"webview", L"unitycrash", L"sentry",  L"benchmark",  L"server",    L"editor",    L"mod_tool", L"sdk"};
    const std::wstring name = Lower(fileName);
    for (auto h : kHelpers) {
        if (name.find(h) != std::wstring::npos) return true;
    }
    return false;
}

std::vector<InstalledSteamApp> ListInstalledSteamApps() {
    std::vector<InstalledSteamApp> out;
    auto steamExe = FindSteamExecutable();
    if (!steamExe) return out;
    const auto steamRoot = steamExe->parent_path();
    std::vector<std::filesystem::path> libraries{steamRoot};
    {
        std::ifstream in(steamRoot / L"steamapps" / L"libraryfolders.vdf", std::ios::binary);
        if (in) {
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (text.size() < 1024 * 1024) {
                for (auto& p : ParseSteamLibraryFolders(text)) {
                    bool dup = false;
                    std::error_code ec;
                    for (const auto& l : libraries) dup = dup || std::filesystem::equivalent(l, p, ec);
                    if (!dup) libraries.push_back(p);
                }
            }
        }
    }
    static constexpr std::uint32_t kSkip[] = {228980, 1070560, 1391110, 1628350, 1493710, 250820, 1826330};
    for (const auto& lib : libraries) {
        std::error_code ec;
        const auto steamapps = lib / L"steamapps";
        for (const auto& e : std::filesystem::directory_iterator(steamapps, ec)) {
            const auto name = e.path().filename().wstring();
            if (!name.starts_with(L"appmanifest_") || e.path().extension() != L".acf") continue;
            std::ifstream in(e.path(), std::ios::binary);
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (text.size() > 512 * 1024) continue;
            auto m = ParseSteamAppManifest(text);
            if (!m || m->installDir.empty()) continue;
            if (std::find(std::begin(kSkip), std::end(kSkip), m->appId) != std::end(kSkip)) continue;
            if (m->name.starts_with("Proton") || m->name.starts_with("Steam Linux Runtime")) continue;
            InstalledSteamApp app;
            app.installPath = steamapps / L"common" / platform::Utf8ToWide(m->installDir);
            if (!std::filesystem::is_directory(app.installPath, ec)) continue;
            app.manifest = std::move(*m);
            out.push_back(std::move(app));
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.manifest.name < b.manifest.name; });
    return out;
}

std::vector<std::filesystem::path> SuggestGameExecutables(const std::filesystem::path& installPath, std::size_t maxResults) {
    struct Candidate {
        std::filesystem::path path;
        std::uintmax_t size;
        int depth;
    };
    std::vector<Candidate> found;
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(installPath, std::filesystem::directory_options::skip_permission_denied, ec);
    std::size_t visited = 0;
    for (; !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (++visited > 20000) break;  // very large installs: stop scanning, keep what was found
        if (it.depth() > 3) {
            it.disable_recursion_pending();
            continue;
        }
        const auto& p = it->path();
        if (!it->is_regular_file(ec) || p.extension() != L".exe") continue;
        if (IsHelperExecutableName(p.filename().wstring())) continue;
        found.push_back({p, it->file_size(ec), it.depth()});
    }
    // Large executables near the top of the folder are most likely the game.
    std::sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) {
        const double sa = static_cast<double>(a.size) / (1.0 + 0.5 * a.depth), sb = static_cast<double>(b.size) / (1.0 + 0.5 * b.depth);
        return sa > sb;
    });
    std::vector<std::filesystem::path> out;
    for (const auto& c : found) {
        if (out.size() >= maxResults) break;
        out.push_back(c.path);
    }
    return out;
}

}  // namespace orbit::host

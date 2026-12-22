#include "library/GameLibrary.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cctype>
#include <cwctype>
#include <format>
#include <fstream>
#include <sstream>

#include "platform/ImageWic.h"
#include "platform/Win32.h"
#include "security/Crypto.h"

namespace orbit::library {
namespace {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

bool EndsWithExe(const std::filesystem::path& p) {
    std::wstring ext = p.extension().wstring();
    for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return ext == L".exe";
}

bool ContainsParentTraversal(const std::filesystem::path& p) {
    for (const auto& comp : p) {
        if (comp == L"..") return true;
    }
    return false;
}

std::string SanitizeSingleLine(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\r' || c == '\n') continue;
        out.push_back(c);
    }
    return out;
}

std::vector<std::uint8_t> LoadBoundedArtwork(const std::wstring& path) {
    if (path.empty()) return {};
    auto png = platform::LoadAndNormalizeCoverPng(std::filesystem::path(path), kMaxPublicArtworkBytes);
    if (!png) return {};
    return std::move(*png);
}

}  // namespace

bool IsValidGameId(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

std::string GenerateGameId(std::string_view title) {
    std::string slug;
    slug.reserve(32);
    bool lastDash = false;
    for (unsigned char uc : title) {
        if (slug.size() >= 24) break;
        const char c = static_cast<char>(std::tolower(uc));
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            slug.push_back(c);
            lastDash = false;
        } else if (!slug.empty() && !lastDash) {
            slug.push_back('-');
            lastDash = true;
        }
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    if (slug.empty()) slug = "game";

    std::array<std::uint8_t, 2> rnd{};
    if (!security::RandomBytes(rnd)) {
        static std::atomic<std::uint16_t> seq{1};
        const auto v = seq++;
        rnd[0] = static_cast<std::uint8_t>(v >> 8);
        rnd[1] = static_cast<std::uint8_t>(v & 0xFF);
    }
    return std::format("{}-{:02x}{:02x}", slug, rnd[0], rnd[1]);
}

Status ValidateExecutablePath(const std::wstring& path) {
    if (path.empty()) return MakeError(ErrorCode::InvalidArgument, "executable path must not be empty");
    if (path.size() > 1024) return MakeError(ErrorCode::InvalidArgument, "executable path is too long");
    const std::filesystem::path p(path);
    if (!p.is_absolute()) return MakeError(ErrorCode::InvalidArgument, "executable path must be absolute");
    if (ContainsParentTraversal(p)) return MakeError(ErrorCode::PermissionDenied, "parent directory traversal ('..') is forbidden");
    if (!EndsWithExe(p)) return MakeError(ErrorCode::InvalidArgument, "authorized game must be an .exe file");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) {
        return MakeError(ErrorCode::Unavailable, "game executable file does not exist on host");
    }
    return Ok();
}

Status ValidateGameEntry(const GameEntry& entry) {
    if (!IsValidGameId(entry.id)) {
        return MakeError(ErrorCode::InvalidArgument, "game id must be 1..64 lowercase alphanumeric, '-' or '_' characters");
    }
    if (entry.title.empty() || entry.title.size() > 128) {
        return MakeError(ErrorCode::InvalidArgument, "game title must be 1..128 bytes");
    }
    for (unsigned char c : entry.title) {
        if (c < 0x20 && c != '\t') return MakeError(ErrorCode::InvalidArgument, "game title contains control characters");
    }
    ORBIT_TRY(ValidateExecutablePath(entry.executablePath));
    if (!entry.workingDirectory.empty()) {
        const std::filesystem::path wd(entry.workingDirectory);
        if (!wd.is_absolute() || ContainsParentTraversal(wd)) {
            return MakeError(ErrorCode::InvalidArgument, "working directory must be an absolute path without '..'");
        }
    }
    if (!entry.gameExecutablePath.empty()) {
        ORBIT_TRY(ValidateExecutablePath(entry.gameExecutablePath));
    }
    if (entry.launchTimeoutSec < kMinLaunchTimeoutSec || entry.launchTimeoutSec > kMaxLaunchTimeoutSec) {
        return MakeError(ErrorCode::InvalidArgument,
                         std::format("launch timeout must be {}..{} seconds", kMinLaunchTimeoutSec, kMaxLaunchTimeoutSec));
    }
    if (!entry.artworkPath.empty()) {
        const std::filesystem::path art(entry.artworkPath);
        if (!art.is_absolute() || ContainsParentTraversal(art)) {
            return MakeError(ErrorCode::InvalidArgument, "artwork path must be an absolute path without '..'");
        }
    }
    return Ok();
}

Result<std::filesystem::path> GameLibrary::DefaultPath() {
    auto dir = platform::AppDataDirectory();
    if (!dir) return std::unexpected(dir.error());
    return *dir / L"games.conf";
}

Status GameLibrary::Load(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        games_.clear();
        return Ok();
    }
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz > 1024 * 1024) return MakeError(ErrorCode::InvalidArgument, "games library file unreadable or > 1 MiB");

    std::ifstream in(path, std::ios::binary);
    if (!in) return MakeError(ErrorCode::IoError, "cannot open games library file");
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string textOwned = ss.str();
    std::string_view text = textOwned;
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);  // strip optional UTF-8 BOM

    std::vector<GameEntry> loaded;
    std::optional<GameEntry> current;
    auto flushCurrent = [&]() -> Status {
        if (!current) return Ok();
        if (!IsValidGameId(current->id)) return MakeError(ErrorCode::InvalidArgument, "invalid game id in library");
        if (current->title.empty() || current->executablePath.empty()) {
            return MakeError(ErrorCode::InvalidArgument, std::format("game '{}' is missing title or exe", current->id));
        }
        for (const auto& existing : loaded) {
            if (existing.id == current->id) {
                return MakeError(ErrorCode::InvalidArgument, std::format("duplicate game id '{}'", current->id));
            }
        }
        loaded.push_back(std::move(*current));
        current.reset();
        return Ok();
    };

    std::size_t lineNo = 0;
    while (!text.empty()) {
        ++lineNo;
        const auto nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        line = Trim(line);
        if (line.empty() || line.front() == '#') continue;

        if (line.front() == '[' && line.back() == ']') {
            ORBIT_TRY(flushCurrent());
            const std::string_view sec = Trim(line.substr(1, line.size() - 2));
            if (!sec.starts_with("game:")) {
                return MakeError(ErrorCode::InvalidArgument, std::format("line {}: expected [game:<id>]", lineNo));
            }
            GameEntry g;
            g.id = std::string(sec.substr(5));
            if (!IsValidGameId(g.id)) {
                return MakeError(ErrorCode::InvalidArgument, std::format("line {}: invalid game id", lineNo));
            }
            current = std::move(g);
            continue;
        }
        if (!current) return MakeError(ErrorCode::InvalidArgument, std::format("line {}: key outside [game:...] section", lineNo));
        const auto eq = line.find('=');
        if (eq == std::string_view::npos) {
            return MakeError(ErrorCode::InvalidArgument, std::format("line {}: expected key = value", lineNo));
        }
        const auto key = Trim(line.substr(0, eq));
        const auto val = Trim(line.substr(eq + 1));
        if (key == "title") current->title = std::string(val);
        else if (key == "exe") current->executablePath = platform::Utf8ToWide(val);
        else if (key == "workdir") current->workingDirectory = platform::Utf8ToWide(val);
        else if (key == "args") current->launchArgs = platform::Utf8ToWide(val);
        else if (key == "artwork") current->artworkPath = platform::Utf8ToWide(val);
        else if (key == "game_exe") current->gameExecutablePath = platform::Utf8ToWide(val);
        else if (key == "steam_appid") {
            std::uint32_t v = 0;
            const auto [p, perr] = std::from_chars(val.data(), val.data() + val.size(), v);
            if (perr != std::errc{} || p != val.data() + val.size() || v == 0) {
                return MakeError(ErrorCode::InvalidArgument, std::format("line {}: steam_appid must be a positive integer", lineNo));
            }
            current->steamAppId = v;
        } else if (key == "launch_timeout") {
            std::uint32_t v = 0;
            const auto [p, perr] = std::from_chars(val.data(), val.data() + val.size(), v);
            if (perr != std::errc{} || p != val.data() + val.size() || v < kMinLaunchTimeoutSec || v > kMaxLaunchTimeoutSec) {
                return MakeError(ErrorCode::InvalidArgument, std::format("line {}: launch_timeout must be {}..{} seconds",
                                                                         lineNo, kMinLaunchTimeoutSec, kMaxLaunchTimeoutSec));
            }
            current->launchTimeoutSec = v;
        } else if (key == "attach_if_running") {
            if (val == "true" || val == "1") current->attachIfRunning = true;
            else if (val == "false" || val == "0") current->attachIfRunning = false;
            else return MakeError(ErrorCode::InvalidArgument, std::format("line {}: invalid boolean", lineNo));
        } else if (key == "remote_enabled") {
            if (val == "true" || val == "1") current->remoteEnabled = true;
            else if (val == "false" || val == "0") current->remoteEnabled = false;
            else return MakeError(ErrorCode::InvalidArgument, std::format("line {}: invalid boolean", lineNo));
        } else {
            return MakeError(ErrorCode::InvalidArgument, std::format("line {}: unknown key '{}'", lineNo, key));
        }
    }
    ORBIT_TRY(flushCurrent());
    games_ = std::move(loaded);
    return Ok();
}

Status GameLibrary::Save(const std::filesystem::path& path) const {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return MakeError(ErrorCode::IoError, "cannot write games library file");
    out << "# OrbitStream authorized games library (host-managed)\n";
    for (const auto& g : games_) {
        out << "\n[game:" << g.id << "]\n";
        out << "title = " << SanitizeSingleLine(g.title) << "\n";
        out << "exe = " << SanitizeSingleLine(platform::WideToUtf8(g.executablePath)) << "\n";
        if (!g.workingDirectory.empty()) {
            out << "workdir = " << SanitizeSingleLine(platform::WideToUtf8(g.workingDirectory)) << "\n";
        }
        if (!g.launchArgs.empty()) {
            out << "args = " << SanitizeSingleLine(platform::WideToUtf8(g.launchArgs)) << "\n";
        }
        if (!g.artworkPath.empty()) {
            out << "artwork = " << SanitizeSingleLine(platform::WideToUtf8(g.artworkPath)) << "\n";
        }
        if (!g.gameExecutablePath.empty()) {
            out << "game_exe = " << SanitizeSingleLine(platform::WideToUtf8(g.gameExecutablePath)) << "\n";
        }
        if (g.steamAppId != 0) out << "steam_appid = " << g.steamAppId << "\n";
        if (g.launchTimeoutSec != kDefaultLaunchTimeoutSec) out << "launch_timeout = " << g.launchTimeoutSec << "\n";
        if (!g.attachIfRunning) out << "attach_if_running = false\n";
        out << "remote_enabled = " << (g.remoteEnabled ? "true" : "false") << "\n";
    }
    if (!out) return MakeError(ErrorCode::IoError, "failed while flushing games library file");
    return Ok();
}

std::vector<GameEntry> GameLibrary::ListAll() const { return games_; }

std::vector<PublicGameInfo> GameLibrary::ListAuthorizedPublic() const {
    std::vector<PublicGameInfo> out;
    for (const auto& g : games_) {
        if (!g.remoteEnabled) continue;
        if (!ValidateExecutablePath(g.executablePath)) continue;
        PublicGameInfo p;
        p.id = g.id;
        p.title = g.title;
        p.artworkPng = LoadBoundedArtwork(g.artworkPath);
        out.push_back(std::move(p));
    }
    return out;
}

std::optional<GameEntry> GameLibrary::FindById(std::string_view id) const {
    for (const auto& g : games_) {
        if (g.id == id) return g;
    }
    return std::nullopt;
}

std::optional<GameEntry> GameLibrary::FindAuthorized(std::string_view id) const {
    for (const auto& g : games_) {
        if (g.id == id && g.remoteEnabled) return g;
    }
    return std::nullopt;
}

Status GameLibrary::AddGame(GameEntry entry) {
    ORBIT_TRY(ValidateGameEntry(entry));
    if (FindById(entry.id)) {
        return MakeError(ErrorCode::InvalidArgument, std::format("game id '{}' already exists", entry.id));
    }
    games_.push_back(std::move(entry));
    return Ok();
}

Status GameLibrary::UpdateGame(GameEntry entry) {
    ORBIT_TRY(ValidateGameEntry(entry));
    for (auto& g : games_) {
        if (g.id == entry.id) {
            g = std::move(entry);
            return Ok();
        }
    }
    return MakeError(ErrorCode::InvalidArgument, std::format("game '{}' not found", entry.id));
}

Status GameLibrary::RemoveGame(std::string_view id) {
    const auto it = std::find_if(games_.begin(), games_.end(), [&](const GameEntry& g) { return g.id == id; });
    if (it == games_.end()) return MakeError(ErrorCode::InvalidArgument, "game not found");
    games_.erase(it);
    return Ok();
}

Status GameLibrary::SetRemoteEnabled(std::string_view id, bool enabled) {
    for (auto& g : games_) {
        if (g.id == id) {
            g.remoteEnabled = enabled;
            return Ok();
        }
    }
    return MakeError(ErrorCode::InvalidArgument, "game not found");
}

Result<GameEntry> GameLibrary::ValidateLaunchRequest(std::string_view id) const {
    if (!IsValidGameId(id)) return MakeError(ErrorCode::InvalidArgument, "invalid game id");
    const auto entry = FindById(id);
    if (!entry) return MakeError(ErrorCode::PermissionDenied, "requested game is not in the host library");
    if (!entry->remoteEnabled) return MakeError(ErrorCode::PermissionDenied, "remote access is disabled for this game");
    ORBIT_TRY(ValidateExecutablePath(entry->executablePath));
    return *entry;
}

}  // namespace orbit::library

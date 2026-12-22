#include "update/AutoUpdater.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <memory>
#include <set>

#include <bcrypt.h>

#include "core/Log.h"
#include "platform/Win32.h"

#ifndef ORBIT_UPDATE_FEED
#define ORBIT_UPDATE_FEED ""
#endif

namespace orbit::update {
namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kMaxFeed = 1024 * 1024, kMaxSums = 64 * 1024, kMaxZip = 300ull * 1024 * 1024, kMaxUnpacked = 1024ull * 1024 * 1024;
constexpr std::size_t kMaxEntries = 2000;

std::string Lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

// ---- JSON (read only, bounded) -------------------------------------------------------------------------------

struct Json {
    enum class Kind { Null, Bool, Number, String, Array, Object } kind = Kind::Null;
    bool b = false;
    std::string s;  // string or number text
    std::vector<Json> items;
    std::map<std::string, Json> members;
    [[nodiscard]] const Json* Get(const char* k) const {
        const auto it = members.find(k);
        return it == members.end() ? nullptr : &it->second;
    }
    [[nodiscard]] std::string Str(const char* k) const {
        const auto* v = Get(k);
        return v && v->kind == Kind::String ? v->s : std::string{};
    }
};

class JsonReader {
public:
    explicit JsonReader(std::string_view t) : t_(t) {}
    std::optional<Json> Read() {
        Json v;
        if (!Value(v, 0)) return std::nullopt;
        Space();
        if (i_ != t_.size()) return std::nullopt;
        return v;
    }

private:
    void Space() {
        while (i_ < t_.size() && (t_[i_] == ' ' || t_[i_] == '\n' || t_[i_] == '\r' || t_[i_] == '\t')) ++i_;
    }
    bool Eat(char c) {
        Space();
        if (i_ >= t_.size() || t_[i_] != c) return false;
        ++i_;
        return true;
    }
    bool Word(std::string_view w) {
        if (t_.substr(i_, w.size()) != w) return false;
        i_ += w.size();
        return true;
    }
    bool String(std::string& out) {
        if (!Eat('"')) return false;
        while (i_ < t_.size()) {
            const char c = t_[i_++];
            if (c == '"') return true;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i_ >= t_.size()) return false;
            switch (const char e = t_[i_++]) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': case 'b': case 'f': break;
                case 'u': {
                    if (i_ + 4 > t_.size()) return false;
                    unsigned v = 0;
                    for (int k = 0; k < 4; ++k) {
                        const char h = t_[i_++];
                        if (!std::isxdigit(static_cast<unsigned char>(h))) return false;
                        v = v * 16 + static_cast<unsigned>(h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                    }
                    out += v < 0x80 ? static_cast<char>(v) : '?';  // names, tags and addresses used here are ASCII
                    break;
                }
                default: out += e; break;
            }
        }
        return false;
    }
    bool Value(Json& v, int depth) {
        if (depth > 32) return false;
        Space();
        if (i_ >= t_.size()) return false;
        const char c = t_[i_];
        if (c == '"') {
            v.kind = Json::Kind::String;
            return String(v.s);
        }
        if (c == '{') {
            ++i_;
            v.kind = Json::Kind::Object;
            if (Eat('}')) return true;
            do {
                std::string k;
                Json m;
                if (!String(k) || !Eat(':') || !Value(m, depth + 1)) return false;
                v.members[k] = std::move(m);
            } while (Eat(','));
            return Eat('}');
        }
        if (c == '[') {
            ++i_;
            v.kind = Json::Kind::Array;
            if (Eat(']')) return true;
            do {
                Json m;
                if (!Value(m, depth + 1)) return false;
                v.items.push_back(std::move(m));
            } while (Eat(','));
            return Eat(']');
        }
        if (Word("true")) {
            v.kind = Json::Kind::Bool;
            v.b = true;
            return true;
        }
        if (Word("false")) {
            v.kind = Json::Kind::Bool;
            return true;
        }
        if (Word("null")) return true;
        const std::size_t from = i_;
        while (i_ < t_.size() && (std::isdigit(static_cast<unsigned char>(t_[i_])) || std::string_view("+-.eE").contains(t_[i_]))) ++i_;
        v.kind = Json::Kind::Number;
        v.s = std::string(t_.substr(from, i_ - from));
        return i_ > from;
    }
    std::string_view t_;
    std::size_t i_ = 0;
};

// ---- HTTP ----------------------------------------------------------------------------------------------------

struct Handle {
    HINTERNET h = nullptr;
    explicit Handle(HINTERNET x) : h(x) {}
    ~Handle() { if (h) ::WinHttpCloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

struct Url {
    std::wstring host, path;
    INTERNET_PORT port = 0;
    bool https = false;
};
std::optional<Url> Crack(std::string_view url) {
    if (url.empty() || url.size() > 2000) return std::nullopt;
    for (char c : url) if (static_cast<unsigned char>(c) <= 32 || static_cast<unsigned char>(c) >= 127) return std::nullopt;
    const std::wstring w(url.begin(), url.end());
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = uc.dwUserNameLength = static_cast<DWORD>(-1);
    if (!::WinHttpCrackUrl(w.c_str(), 0, 0, &uc) || uc.dwUserNameLength > 0) return std::nullopt;
    Url u;
    u.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    u.path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.lpszExtraInfo) u.path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    u.port = uc.nPort;
    u.https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    if (u.host.empty()) return std::nullopt;
    if (!u.https && u.host != L"127.0.0.1" && u.host != L"localhost") return std::nullopt;
    return u;
}

// Streams the body to `sink`. WinHTTP follows redirects but never from https to http (its default policy).
Outcome<void> Get(const std::string& url, std::uint64_t limit, std::stop_token stop, const std::function<bool(const char*, std::size_t)>& sink,
                  const std::function<void(float)>& progress = {}) {
    const auto u = Crack(url);
    if (!u) return std::unexpected(UpdateError::BadFeed);
    Handle session(::WinHttpOpen(L"OrbitStream-Updater/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h) return std::unexpected(UpdateError::Network);
    ::WinHttpSetTimeouts(session.h, 5000, 5000, 8000, 8000);
    Handle conn(::WinHttpConnect(session.h, u->host.c_str(), u->port, 0));
    if (!conn.h) return std::unexpected(UpdateError::Network);
    Handle req(::WinHttpOpenRequest(conn.h, L"GET", u->path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, u->https ? WINHTTP_FLAG_SECURE : 0));
    if (!req.h || !::WinHttpSendRequest(req.h, L"Accept: application/vnd.github+json, */*\r\n", static_cast<DWORD>(-1), nullptr, 0, 0, 0) ||
        !::WinHttpReceiveResponse(req.h, nullptr)) {
        ORBIT_LOG_WARN("update", "request failed ({})", ::GetLastError());
        return std::unexpected(UpdateError::Network);
    }
    DWORD code = 0, sz = sizeof(code);
    ::WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
    if (code != 200) {
        ORBIT_LOG_WARN("update", "server answered HTTP {}", code);
        return std::unexpected(code == 404 ? UpdateError::NoRelease : UpdateError::Network);
    }
    DWORD length = 0;
    sz = sizeof(length);
    const bool known = ::WinHttpQueryHeaders(req.h, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &length, &sz,
                                             WINHTTP_NO_HEADER_INDEX) != FALSE;
    if (known && length > limit) return std::unexpected(UpdateError::BadFeed);
    std::vector<char> buf(64 * 1024);
    std::uint64_t total = 0;
    for (;;) {
        if (stop.stop_requested()) return std::unexpected(UpdateError::Cancelled);
        DWORD got = 0;
        if (!::WinHttpReadData(req.h, buf.data(), static_cast<DWORD>(buf.size()), &got)) return std::unexpected(UpdateError::Network);
        if (got == 0) break;
        total += got;
        if (total > limit) return std::unexpected(UpdateError::BadFeed);
        if (!sink(buf.data(), got)) return std::unexpected(UpdateError::NotWritable);
        if (progress && known && length) progress(static_cast<float>(total) / static_cast<float>(length));
    }
    if (known && total != length) return std::unexpected(UpdateError::Network);  // cut short
    return {};
}

Outcome<std::string> GetText(const std::string& url, std::uint64_t limit, std::stop_token stop) {
    std::string body;
    if (auto r = Get(url, limit, stop, [&](const char* p, std::size_t n) { body.append(p, n); return true; }); !r) return std::unexpected(r.error());
    return body;
}

// ---- hashing -------------------------------------------------------------------------------------------------

std::optional<std::string> FileSha256(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    BCRYPT_HASH_HANDLE h = nullptr;
    if (!in || ::BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &h, nullptr, 0, nullptr, 0, 0) < 0) return std::nullopt;
    std::vector<char> buf(256 * 1024);
    bool ok = true;
    while (ok && in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = in.gcount();
        if (n > 0) ok = ::BCryptHashData(h, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(n), 0) >= 0;
    }
    ok = ok && in.eof();
    std::array<UCHAR, 32> d{};
    ok = ok && ::BCryptFinishHash(h, d.data(), 32, 0) >= 0;
    ::BCryptDestroyHash(h);
    if (!ok) return std::nullopt;
    std::string s;
    for (auto b : d) s += std::format("{:02x}", b);
    return s;
}

// ---- processes -----------------------------------------------------------------------------------------------

std::wstring SystemPath(const wchar_t* sub) {
    wchar_t dir[MAX_PATH]{};
    ::GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + sub;
}

HANDLE Start(const std::wstring& exe, const std::wstring& args, const fs::path& cwd) {
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi)) return nullptr;
    ::CloseHandle(pi.hThread);
    return pi.hProcess;
}

bool SafeComponent(std::string_view c) {
    if (c.empty() || c == "." || c == ".." || c.back() == '.' || c.back() == ' ') return false;
    for (char ch : c) if (static_cast<unsigned char>(ch) < 32 || std::string_view("<>:\"|?*").contains(ch)) return false;
    static const std::set<std::string> kDevices{"con", "prn", "aux", "nul", "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
                                                "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    return !kDevices.contains(Lower(c.substr(0, c.find('.'))));
}

std::uint16_t U16(const std::vector<std::uint8_t>& b, std::size_t i) { return static_cast<std::uint16_t>(b[i] | (b[i + 1] << 8)); }
std::uint32_t U32(const std::vector<std::uint8_t>& b, std::size_t i) { return U16(b, i) | (static_cast<std::uint32_t>(U16(b, i + 2)) << 16); }

std::vector<std::uint8_t> ReadAt(std::ifstream& in, std::uint64_t at, std::size_t n) {
    std::vector<std::uint8_t> b(n);
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    in.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(n));
    b.resize(static_cast<std::size_t>(std::max<std::streamsize>(0, in.gcount())));
    return b;
}

constexpr char kSwapScript[] = R"PS(param([int]$WaitPid,[string]$Source,[string]$Target,[string]$Exe,[string]$Previous,[string]$Result,[switch]$NoLaunch)
# OrbitStream updater: replaces the program files after the application closed; puts everything back if any step fails.
$ErrorActionPreference = 'Stop'
$done = New-Object System.Collections.ArrayList
$code = 0
function Say([string]$s) { try { [IO.File]::WriteAllText($Result, $s) } catch {} }
function Sha([string]$p) {
    $h = [Security.Cryptography.SHA256]::Create(); $f = [IO.File]::OpenRead($p)
    try { [BitConverter]::ToString($h.ComputeHash($f)) } finally { $f.Dispose(); $h.Dispose() }
}
function Again([scriptblock]$b) {
    for ($i = 0; ; $i++) { try { & $b; return } catch { if ($i -ge 9) { throw }; Start-Sleep -Milliseconds 200 } }
}
try {
    if ($WaitPid -gt 0) {
        $p = Get-Process -Id $WaitPid -ErrorAction SilentlyContinue
        if ($p -and -not $p.WaitForExit(60000)) { Say 'failed: the application did not close'; exit 2 }
    }
    $Source = $Source.TrimEnd('\')
    $backup = [IO.Path]::Combine($Target, '.backup', $Previous + '-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
    [void][IO.Directory]::CreateDirectory($backup)
    foreach ($f in [IO.Directory]::GetFiles($Source, '*', 'AllDirectories')) {
        $rel = $f.Substring($Source.Length + 1)
        $dst = [IO.Path]::Combine($Target, $rel); $bak = [IO.Path]::Combine($backup, $rel)
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dst))
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($bak))
        $had = [IO.File]::Exists($dst)
        [void]$done.Add(@($dst, $bak, $had))
        if ($had) { Again { [IO.File]::Move($dst, $bak) } }
        Again { [IO.File]::Copy($f, $dst, $true) }
        if ((Sha $f) -ne (Sha $dst)) { throw 'a copied file is different' }
    }
    Say 'ok'
    # One backup is enough: older ones made by this script go away.
    foreach ($d in [IO.Directory]::GetDirectories([IO.Path]::Combine($Target, '.backup'))) {
        if ($d -ne $backup -and [IO.Path]::GetFileName($d) -match '^R[0-9.]+-\d{8}-\d{6}$') { try { [IO.Directory]::Delete($d, $true) } catch {} }
    }
} catch {
    $why = $_.Exception.Message
    $code = 1; $clean = $true
    for ($i = $done.Count - 1; $i -ge 0; $i--) {
        $dst = $done[$i][0]; $bak = $done[$i][1]
        try {
            if ([IO.File]::Exists($bak)) { if ([IO.File]::Exists($dst)) { [IO.File]::Delete($dst) }; [IO.File]::Move($bak, $dst) }
            elseif (-not $done[$i][2] -and [IO.File]::Exists($dst)) { [IO.File]::Delete($dst) }
        } catch { $clean = $false }
    }
    if ($clean) { Say ('rolled back: ' + $why) } else { Say ('failed: ' + $why + ' (previous files in .backup)') }
}
if (-not $NoLaunch) { Start-Process -FilePath ([IO.Path]::Combine($Target, $Exe)) -WorkingDirectory $Target }
exit $code
)PS";

}  // namespace

std::optional<Version> ParseVersion(std::string_view text) {
    // The numeric run that follows the last letter: "OrbitStream-dev-r9.0" -> "9.0".
    std::size_t i = text.size();
    while (i > 0 && (std::isdigit(static_cast<unsigned char>(text[i - 1])) || text[i - 1] == '.')) --i;
    const char prefix = i > 0 ? static_cast<char>(std::tolower(static_cast<unsigned char>(text[i - 1]))) : '\0';
    if (prefix != '\0' && prefix != 'r' && prefix != 'v' && prefix != '-') return std::nullopt;
    std::vector<int> parts;
    int value = 0, digits = 0;
    for (std::size_t k = i; k <= text.size(); ++k) {
        if (k < text.size() && text[k] != '.') {
            value = value * 10 + (text[k] - '0');
            if (++digits > 5) return std::nullopt;
            continue;
        }
        if (digits == 0) return std::nullopt;
        parts.push_back(value);
        value = digits = 0;
    }
    if (parts.size() >= 3 && parts[0] == 0) parts.erase(parts.begin());  // v0.9.0 = R9.0
    if (parts.size() > 4) return std::nullopt;
    if (parts.size() < 2 && prefix != 'r' && prefix != 'v') return std::nullopt;  // e.g. a date
    Version v{};
    std::copy(parts.begin(), parts.end(), v.begin());
    return v;
}

std::string VersionLabel(const Version& v) {
    std::string s = std::format("R{}.{}", v[0], v[1]);
    if (v[2] || v[3]) s += std::format(".{}", v[2]);
    if (v[3]) s += std::format(".{}", v[3]);
    return s;
}

bool UrlAllowed(std::string_view url) { return Crack(url).has_value(); }

std::string ResolveFeedUrl(std::string_view setting) {
    std::string s(setting.empty() ? std::string_view(ORBIT_UPDATE_FEED) : setting);
    for (std::string_view web : {"https://github.com/", "github.com/"}) {  // the page address people copy
        if (s.starts_with(web)) {
            s.erase(0, web.size());
            while (s.ends_with('/')) s.pop_back();
            if (s.ends_with("/releases")) s.resize(s.size() - 9);
            if (s.ends_with(".git")) s.resize(s.size() - 4);
            break;
        }
    }
    if (s.starts_with("https://") || s.starts_with("http://")) return UrlAllowed(s) ? s : std::string{};
    const auto slash = s.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 == s.size() || s.find('/', slash + 1) != std::string::npos) return {};
    for (char c : s) if (!std::isalnum(static_cast<unsigned char>(c)) && !std::string_view("-_./").contains(c)) return {};
    if (s.find("..") != std::string::npos) return {};
    return "https://api.github.com/repos/" + s + "/releases/latest";
}

Outcome<Release> ParseRelease(std::string_view json) {
    const auto j = JsonReader(json).Read();
    if (!j || j->kind != Json::Kind::Object) return std::unexpected(UpdateError::BadFeed);
    const auto v = ParseVersion(j->Str("tag_name"));
    if (!v) return std::unexpected(UpdateError::BadFeed);
    if (const auto* d = j->Get("draft"); d && d->b) return std::unexpected(UpdateError::NoRelease);
    Release r;
    r.version = *v;
    r.label = VersionLabel(*v);
    if (const auto* assets = j->Get("assets")) {
        for (const auto& a : assets->items) {
            const std::string name = a.Str("name"), url = a.Str("browser_download_url"), low = Lower(name);
            if (!UrlAllowed(url)) continue;
            if (low == "sha256sums.txt") r.sumsUrl = url;
            if (r.zipUrl.empty() && low.ends_with(".zip") && low.starts_with("orbitstream")) {
                r.zipName = name;
                r.zipUrl = url;
            }
        }
    }
    return r;
}

Outcome<Release> FetchLatest(const std::string& feedUrl, std::stop_token stop) {
    if (feedUrl.empty()) return std::unexpected(UpdateError::NotConfigured);
    const auto body = GetText(feedUrl, kMaxFeed, stop);
    if (!body) return std::unexpected(body.error());
    return ParseRelease(*body);
}

std::optional<std::string> HashFor(std::string_view sums, std::string_view file) {
    std::optional<std::string> found;
    while (!sums.empty()) {
        const auto nl = sums.find('\n');
        std::string_view line = sums.substr(0, nl);
        sums = nl == std::string_view::npos ? std::string_view{} : sums.substr(nl + 1);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        if (line.size() < 67 || line[64] != ' ' || (line[65] != ' ' && line[65] != '*') || line.substr(66) != file) continue;
        const std::string hex = Lower(line.substr(0, 64));
        if (hex.find_first_not_of("0123456789abcdef") != std::string::npos) return std::nullopt;
        if (found && *found != hex) return std::nullopt;  // contradictory list
        found = hex;
    }
    return found;
}

Outcome<std::vector<ZipEntry>> ReadZipEntries(const fs::path& zip) {
    const auto bad = std::unexpected(UpdateError::UnsafePackage);
    std::ifstream in(zip, std::ios::binary);
    std::error_code ec;
    const std::uint64_t size = fs::file_size(zip, ec);
    if (!in || ec || size < 22 || size > kMaxZip) return bad;
    const std::size_t tailLen = static_cast<std::size_t>(std::min<std::uint64_t>(size, 22 + 65535));
    const auto tail = ReadAt(in, size - tailLen, tailLen);
    if (tail.size() != tailLen) return bad;
    std::size_t e = tailLen - 22;
    while (U32(tail, e) != 0x06054b50u) {
        if (e == 0) return bad;
        --e;
    }
    const std::uint32_t count = U16(tail, e + 10), dirSize = U32(tail, e + 12), dirAt = U32(tail, e + 16);
    // One disk, no zip64, and the directory really ends where the end record starts (no data hidden in between).
    if (U16(tail, e + 4) || U16(tail, e + 6) || U16(tail, e + 8) != count || count == 0 || count > kMaxEntries) return bad;
    if (static_cast<std::uint64_t>(dirAt) + dirSize != size - tailLen + e) return bad;
    const auto dir = ReadAt(in, dirAt, dirSize);
    if (dir.size() != dirSize) return bad;
    std::vector<ZipEntry> out;
    std::set<std::string> seen;
    std::uint64_t total = 0;
    std::size_t i = 0;
    for (std::uint32_t n = 0; n < count; ++n) {
        if (i + 46 > dir.size() || U32(dir, i) != 0x02014b50u) return bad;
        const std::uint16_t flags = U16(dir, i + 8), method = U16(dir, i + 10), nameLen = U16(dir, i + 28);
        const std::uint32_t usize = U32(dir, i + 24), attrs = U32(dir, i + 38), at = U32(dir, i + 42);
        const std::size_t next = i + 46 + nameLen + U16(dir, i + 30) + U16(dir, i + 32);
        if (next > dir.size() || (flags & 1) || (method != 0 && method != 8) || usize == 0xFFFFFFFFu) return bad;
        if (dir[i + 5] == 3 && ((attrs >> 28) & 0xF) == 0xA) return bad;  // Unix symbolic link
        ZipEntry z;
        z.name.assign(reinterpret_cast<const char*>(dir.data()) + i + 46, nameLen);
        // The extractor may read the name from the local header: it must be the same one.
        const auto local = ReadAt(in, at, 30u + nameLen);
        if (local.size() != 30u + nameLen || U32(local, 0) != 0x04034b50u || U16(local, 26) != nameLen ||
            !std::equal(z.name.begin(), z.name.end(), local.begin() + 30, [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; })) {
            return bad;
        }
        std::replace(z.name.begin(), z.name.end(), '\\', '/');
        if (z.name.ends_with('/')) {
            z.directory = true;
            z.name.pop_back();
        }
        if (z.name.empty() || z.name.size() > 200) return bad;
        std::string_view rest = z.name;
        for (;;) {
            const auto s = rest.find('/');
            if (!SafeComponent(rest.substr(0, s))) return bad;  // also "/abs", "C:/x", "a//b"
            if (s == std::string_view::npos) break;
            rest.remove_prefix(s + 1);
        }
        if (!seen.insert(Lower(z.name)).second) return bad;
        z.size = usize;
        total += usize;
        if (total > kMaxUnpacked) return bad;
        out.push_back(std::move(z));
        i = next;
    }
    return out;
}

Outcome<fs::path> DownloadAndStage(const Release& r, const fs::path& versionDir, const std::string& requiredFile, std::stop_token stop,
                                   const std::function<void(float)>& progress) {
    std::error_code ec;
    struct Cleanup {
        const fs::path& dir;
        bool keep = false;
        ~Cleanup() {
            std::error_code e;
            if (!keep) fs::remove_all(dir, e);
        }
    } cleanup{versionDir};
    fs::remove_all(versionDir, ec);  // leftovers of an interrupted attempt
    fs::create_directories(versionDir, ec);
    if (ec) return std::unexpected(UpdateError::NotWritable);
    if (r.zipUrl.empty() || r.sumsUrl.empty()) return std::unexpected(UpdateError::MissingAssets);
    const auto sums = GetText(r.sumsUrl, kMaxSums, stop);
    if (!sums) return std::unexpected(sums.error());
    const auto want = HashFor(*sums, r.zipName);
    if (!want) return std::unexpected(UpdateError::MissingAssets);

    const fs::path zip = versionDir / L"package.zip";
    {
        std::ofstream out(zip, std::ios::binary | std::ios::trunc);
        if (!out) return std::unexpected(UpdateError::NotWritable);
        if (auto g = Get(r.zipUrl, kMaxZip, stop, [&](const char* p, std::size_t n) { return static_cast<bool>(out.write(p, static_cast<std::streamsize>(n))); }, progress); !g) {
            out.close();
            return std::unexpected(g.error());
        }
        out.close();
        if (!out) return std::unexpected(UpdateError::NotWritable);
    }
    if (FileSha256(zip) != want) {
        ORBIT_LOG_ERROR("update", "SHA-256 mismatch: the download was deleted");
        return std::unexpected(UpdateError::HashMismatch);
    }
    const auto entries = ReadZipEntries(zip);
    if (!entries) {
        ORBIT_LOG_ERROR("update", "the package has unsafe or unreadable entries: deleted");
        return std::unexpected(entries.error());
    }

    const fs::path staging = versionDir / L"staging";
    fs::create_directories(staging, ec);
    const HANDLE tar = Start(SystemPath(L"\\tar.exe"), L"-xf \"" + zip.wstring() + L"\" -C \"" + staging.wstring() + L"\"", versionDir);
    if (!tar) return std::unexpected(UpdateError::ExtractFailed);
    DWORD code = 1;
    if (::WaitForSingleObject(tar, 120'000) != WAIT_OBJECT_0) {
        ::TerminateProcess(tar, 1);
        ::WaitForSingleObject(tar, 5000);
    }
    ::GetExitCodeProcess(tar, &code);
    ::CloseHandle(tar);
    if (code != 0) return std::unexpected(UpdateError::ExtractFailed);

    // What is on the disk is exactly what was validated.
    std::map<std::string, std::uint64_t> files;
    std::string root;  // releases may keep everything inside one folder
    const std::string needed = Lower(requiredFile);
    bool found = false;
    for (const auto& z : *entries) {
        if (z.directory) continue;
        files[Lower(z.name)] = z.size;
        const auto slash = z.name.rfind('/');
        if (Lower(slash == std::string::npos ? z.name : z.name.substr(slash + 1)) == needed && std::ranges::count(z.name, '/') <= 1 && !found) {
            found = true;
            root = slash == std::string::npos ? std::string{} : z.name.substr(0, slash);
        }
    }
    if (!found) return std::unexpected(UpdateError::UnsafePackage);
    std::size_t onDisk = 0;
    for (auto it = fs::recursive_directory_iterator(staging, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const DWORD a = ::GetFileAttributesW(it->path().c_str());
        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return std::unexpected(UpdateError::UnsafePackage);
        if (a & FILE_ATTRIBUTE_DIRECTORY) continue;
        const auto f = files.find(Lower(platform::WideToUtf8(it->path().lexically_relative(staging).generic_wstring())));
        if (f == files.end() || f->second != it->file_size(ec)) return std::unexpected(UpdateError::ExtractFailed);
        ++onDisk;
    }
    if (ec || onDisk != files.size()) return std::unexpected(UpdateError::ExtractFailed);
    fs::remove(zip, ec);
    cleanup.keep = true;
    ORBIT_LOG_INFO("update", "{} downloaded, SHA-256 verified, {} files staged", r.label, onDisk);
    return root.empty() ? staging : staging / platform::Utf8ToWide(root);
}

bool FolderWritable(const fs::path& dir) {
    const fs::path probe = dir / (L".orbit-write-test-" + std::to_wstring(::GetCurrentProcessId()));
    const HANDLE h = ::CreateFileW(probe.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    ::CloseHandle(h);
    return true;
}

Result<void*> StartSwap(const SwapPlan& plan) {
    // The user's data folder is never a swap target.
    if (auto data = platform::AppDataDirectory()) {
        std::error_code ec;
        const auto rel = fs::weakly_canonical(plan.target, ec).lexically_relative(fs::weakly_canonical(*data, ec));
        if (!rel.empty() && *rel.begin() != L"..") return MakeError(ErrorCode::InvalidArgument, "the program folder is inside the data folder");
    }
    if (!ParseVersion(plan.previousLabel) || plan.previousLabel.find_first_not_of("R.0123456789") != std::string::npos) return MakeError(ErrorCode::InvalidArgument, "bad version label");
    const fs::path script = plan.package.parent_path() / L"apply_update.ps1";
    {
        std::ofstream out(script, std::ios::binary | std::ios::trunc);
        out << kSwapScript;
        if (!out) return MakeError(ErrorCode::IoError, "cannot write the update helper");
    }
    const auto q = [](const std::wstring& s) { return L"\"" + s + L"\""; };
    std::wstring args = L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + q(script.wstring()) + L" -WaitPid " + std::to_wstring(plan.waitPid) +
                        L" -Source " + q(plan.package.wstring()) + L" -Target " + q(plan.target.wstring()) + L" -Exe " + q(platform::Utf8ToWide(plan.exe)) +
                        L" -Previous " + platform::Utf8ToWide(plan.previousLabel) + L" -Result " + q(plan.resultFile.wstring());
    if (!plan.launch) args += L" -NoLaunch";
    const HANDLE h = Start(SystemPath(L"\\WindowsPowerShell\\v1.0\\powershell.exe"), args, plan.target);
    if (!h) return MakeError(ErrorCode::IoError, "cannot start the update helper", static_cast<long>(::GetLastError()));
    return static_cast<void*>(h);
}

AutoUpdater::AutoUpdater(std::string currentLabel, fs::path updatesRoot, fs::path exePath)
    : currentLabel_(std::move(currentLabel)), root_(std::move(updatesRoot)), exe_(std::move(exePath)) {
    view_.current = currentLabel_;
    SetFeed({});
}

AutoUpdater::~AutoUpdater() {
    Cancel();
    if (worker_.joinable()) worker_.join();
}

void AutoUpdater::SetFeed(std::string_view setting) {
    std::lock_guard lock(mutex_);
    auto url = ResolveFeedUrl(setting);
    if (url == feed_ && view_.configured == !url.empty()) return;
    feed_ = std::move(url);
    view_.configured = !feed_.empty();
    if (view_.state != UpdateState::Downloading && view_.state != UpdateState::Ready) {  // an answer from another address is void
        view_.state = UpdateState::Idle;
        view_.error = UpdateError::None;
        view_.available.clear();
        release_.reset();
    }
}

void AutoUpdater::Set(UpdateState s, UpdateError e) {
    {
        std::lock_guard lock(mutex_);
        view_.state = s;
        view_.error = e;
    }
    Changed();
}

void AutoUpdater::Cancel() { worker_.request_stop(); }  // the worker reports Cancelled itself

void AutoUpdater::Check() {
    std::string url;
    {
        std::lock_guard lock(mutex_);
        if (view_.state == UpdateState::Checking || view_.state == UpdateState::Downloading || view_.state == UpdateState::Ready) return;
        view_.state = UpdateState::Checking;
        view_.error = UpdateError::None;
        view_.available.clear();
        release_.reset();
        url = feed_;
    }
    worker_ = std::jthread([this, url](std::stop_token stop) {
        auto r = FetchLatest(url, stop);
        struct Notify { const AutoUpdater* u; ~Notify() { u->Changed(); } } notify{this};  // after the lock is released
        std::lock_guard lock(mutex_);
        if (feed_ != url) {
            view_.state = UpdateState::Idle;
            return;
        }
        if (!r) {
            view_.state = UpdateState::Failed;
            view_.error = r.error();
            return;
        }
        const auto mine = ParseVersion(currentLabel_);
        if (!mine || r->version <= *mine) {
            view_.state = UpdateState::UpToDate;
            return;
        }
        ORBIT_LOG_INFO("update", "{} is available (this is {})", r->label, currentLabel_);
        view_.available = r->label;
        view_.state = UpdateState::Available;
        release_ = std::move(*r);
    });
}

void AutoUpdater::Install() {
    Release r;
    {
        std::lock_guard lock(mutex_);
        if (!release_ || view_.state == UpdateState::Checking || view_.state == UpdateState::Downloading || view_.state == UpdateState::Ready) return;
        r = *release_;
        view_.state = UpdateState::Downloading;
        view_.error = UpdateError::None;
    }
    progress_ = 0;
    worker_ = std::jthread([this, r](std::stop_token stop) {
        if (!FolderWritable(exe_.parent_path())) return Set(UpdateState::Failed, UpdateError::NotWritable);
        auto pkg = DownloadAndStage(r, root_ / platform::Utf8ToWide(r.label), platform::WideToUtf8(exe_.filename().wstring()), stop,
                                    [this](float p) {
                                        const int before = static_cast<int>(progress_.exchange(p) * 100);
                                        if (before != static_cast<int>(p * 100)) Changed();
                                    });
        if (!pkg) return Set(UpdateState::Failed, pkg.error());
        {
            std::lock_guard lock(mutex_);
            package_ = std::move(*pkg);
        }
        Set(UpdateState::Ready);
    });
}

Status AutoUpdater::SwapAndRestart() {
    SwapPlan plan;
    {
        std::lock_guard lock(mutex_);
        if (view_.state != UpdateState::Ready) return MakeError(ErrorCode::InvalidArgument, "no verified update is staged");
        plan.package = package_;
    }
    plan.target = exe_.parent_path();
    plan.exe = platform::WideToUtf8(exe_.filename().wstring());
    plan.previousLabel = currentLabel_;
    plan.resultFile = root_ / L"last_result.txt";
    plan.waitPid = ::GetCurrentProcessId();
    auto h = StartSwap(plan);
    if (!h) {
        Set(UpdateState::Failed, UpdateError::SwapFailed);
        return std::unexpected(h.error());
    }
    ::CloseHandle(static_cast<HANDLE>(*h));
    return Ok();
}

UpdateView AutoUpdater::View() const {
    std::lock_guard lock(mutex_);
    auto v = view_;
    v.progress = progress_.load();
    return v;
}

std::string AutoUpdater::TakeLastResult() {
    std::error_code ec;
    std::string text;
    {
        std::ifstream in(root_ / L"last_result.txt", std::ios::binary);
        if (!in) return {};
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    fs::remove(root_ / L"last_result.txt", ec);
    // Staged copies this updater made (folders named like a version).
    for (const auto& d : fs::directory_iterator(root_, ec)) {
        const auto name = platform::WideToUtf8(d.path().filename().wstring());
        const auto v = ParseVersion(name);
        std::error_code e;
        if (v && VersionLabel(*v) == name && d.is_directory(e)) fs::remove_all(d.path(), e);
    }
    ORBIT_LOG_INFO("update", "last update: {}", text.substr(0, 300));
    std::lock_guard lock(mutex_);
    view_.lastResult = text;
    return text;
}

}  // namespace orbit::update

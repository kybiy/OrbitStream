#include "host/GameLauncher.h"

#include <dwmapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <thread>
#include <vector>

#include "core/Log.h"
#include "host/SteamLocator.h"

namespace orbit::host {
namespace {

std::uint64_t FileTimeToU64(const FILETIME& ft) noexcept {
    return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

std::uint64_t NowFileTime() noexcept {
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    return FileTimeToU64(ft);
}

std::optional<std::uint64_t> ProcessCreateTime(HANDLE h) {
    FILETIME c{}, e{}, k{}, u{};
    if (!::GetProcessTimes(h, &c, &e, &k, &u)) return std::nullopt;
    return FileTimeToU64(c);
}

std::optional<std::wstring> ProcessImagePath(HANDLE h) {
    std::wstring buf(1024, L'\0');
    DWORD size = static_cast<DWORD>(buf.size());
    if (!::QueryFullProcessImageNameW(h, 0, buf.data(), &size)) return std::nullopt;
    buf.resize(size);
    return buf;
}

std::optional<ProcessDetails> ResolveProcess(std::uint32_t pid) {
    platform::UniqueHandle h(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!h) return std::nullopt;
    auto ct = ProcessCreateTime(h.Get());
    auto img = ProcessImagePath(h.Get());
    if (!ct || !img) return std::nullopt;
    return ProcessDetails{*ct, std::move(*img)};
}

std::vector<ProcessSnapshotEntry> SnapshotProcesses() {
    std::vector<ProcessSnapshotEntry> out;
    platform::UniqueHandle snap(::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(snap.Get(), &pe)) {
        do {
            out.push_back({pe.th32ProcessID, pe.th32ParentProcessID, pe.szExeFile});
        } while (::Process32NextW(snap.Get(), &pe));
    }
    return out;
}

// The configured path as the OS reports it for running processes (long names, real case).
std::wstring CanonicalExecutable(const std::wstring& path) {
    if (path.empty()) return {};
    std::wstring buf(1024, L'\0');
    const DWORD n = ::GetLongPathNameW(path.c_str(), buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0 || n >= buf.size()) return path;
    buf.resize(n);
    return buf;
}

}  // namespace

std::string_view ToString(GameLaunchMode m) noexcept {
    switch (m) {
        case GameLaunchMode::Executable: return "executable";
        case GameLaunchMode::Steam: return "steam";
        case GameLaunchMode::Attached: return "attached";
    }
    return "?";
}

bool IsCrashExitCode(std::uint32_t code) noexcept { return code >= 0xC0000000u && code != 0xC000013Au; }  // not Ctrl+C

GameSessionProcess::GameSessionProcess(const library::GameEntry& game, ProcessModelOptions options)
    : gameId_(game.id), gameTitle_(game.title), model_(std::move(options)) {}

GameSessionProcess::~GameSessionProcess() = default;

Result<std::unique_ptr<GameSessionProcess>> GameSessionProcess::Start(const library::GameEntry& game) {
    ORBIT_TRY(library::ValidateGameEntry(game));

    ProcessModelOptions opts;
    opts.gameImagePaths.push_back(CanonicalExecutable(game.executablePath));
    if (!game.gameExecutablePath.empty()) opts.gameImagePaths.push_back(CanonicalExecutable(game.gameExecutablePath));
    opts.launchTime = NowFileTime();
    opts.adoptAlreadyRunning = game.attachIfRunning;

    std::unique_ptr<GameSessionProcess> proc(new GameSessionProcess(game, opts));

    if (game.attachIfRunning) {
        std::lock_guard lock(proc->mutex_);
        proc->RefreshLocked();
        if (proc->model_.HasGameImage()) {
            proc->mode_ = GameLaunchMode::Attached;
            proc->rootPid_ = proc->model_.GameImagePids().rbegin()->first;
            ORBIT_LOG_INFO("launcher", "attached to running '{}' (id={}, pid={}); it will be left running afterwards",
                           game.title, game.id, proc->rootPid_);
            return proc;
        }
    }

    std::wstring workDir = game.workingDirectory;
    if (workDir.empty()) workDir = std::filesystem::path(game.executablePath).parent_path().wstring();

    std::wstring appName, cmdLine;
    if (game.UsesSteam()) {
        auto manifest = VerifySteamAppForExecutable(game.steamAppId, game.executablePath);
        if (!manifest) return std::unexpected(manifest.error());
        auto steam = FindSteamExecutable();
        if (!steam) return std::unexpected(steam.error());
        appName = steam->wstring();
        cmdLine = std::format(L"\"{}\" -applaunch {}", appName, game.steamAppId);
        if (!game.launchArgs.empty()) cmdLine += L" " + game.launchArgs;
        workDir = steam->parent_path().wstring();
        proc->mode_ = GameLaunchMode::Steam;
        ORBIT_LOG_INFO("launcher", "launching '{}' through Steam (appid={}, manifest '{}', buildid {})", game.title,
                       game.steamAppId, manifest->name, manifest->buildId);
    } else {
        appName = game.executablePath;
        cmdLine = L"\"" + game.executablePath + L"\"";
        if (!game.launchArgs.empty()) cmdLine += L" " + game.launchArgs;
        proc->mode_ = GameLaunchMode::Executable;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(appName.c_str(), cmdLine.data(), nullptr, nullptr, FALSE, CREATE_NEW_PROCESS_GROUP, nullptr,
                          workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_ELEVATION_REQUIRED) {
            return MakeError(ErrorCode::PermissionDenied,
                             "this game requires local administrator privileges (Windows UAC); OrbitStream Host does not bypass UAC or auto-elevate",
                             static_cast<long>(err));
        }
        if (err == ERROR_CANCELLED) {
            return MakeError(ErrorCode::PermissionDenied,
                             "local administrator authorization was cancelled or refused",
                             static_cast<long>(err));
        }
        return MakeError(ErrorCode::IoError,
                         std::format("could not start {} (Windows error {})",
                                     game.UsesSteam() ? "Steam" : "the game executable", err),
                         static_cast<long>(err));
    }
    ::CloseHandle(pi.hThread);
    platform::UniqueHandle process(pi.hProcess);
    proc->rootPid_ = pi.dwProcessId;

    std::lock_guard lock(proc->mutex_);
    if (proc->mode_ == GameLaunchMode::Steam) {
        // steam.exe -applaunch forwards to the running Steam client and exits (or *becomes* the
        // client). Neither it nor its children are the game: never adopt the Steam tree.
        proc->launcherHandle_ = std::move(process);
        ORBIT_LOG_INFO("launcher", "Steam launch request sent for '{}' (forwarder pid={}); waiting for {}", game.title,
                       pi.dwProcessId, platform::WideToUtf8(std::filesystem::path(game.executablePath).filename().wstring()));
    } else {
        const auto ct = ProcessCreateTime(process.Get());
        const auto img = ProcessImagePath(process.Get());
        const ProcessKey key{pi.dwProcessId, ct.value_or(0)};
        proc->model_.AddLaunched(key, img.value_or(game.executablePath));
        proc->images_[key] = img.value_or(game.executablePath);
        proc->handles_[key] = std::move(process);
        ORBIT_LOG_INFO("launcher", "started game '{}' (id={}, pid={})", game.title, game.id, pi.dwProcessId);
    }
    return proc;
}

void GameSessionProcess::OnAdoptedLocked(const TrackedProcess& t) {
    platform::UniqueHandle h(::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, t.key.pid));
    if (h) {
        const auto ct = ProcessCreateTime(h.Get());
        if (!ct || *ct != t.key.createTime) {
            model_.Remove(t.key);  // exited and reused between snapshot and open
            return;
        }
        handles_[t.key] = std::move(h);
    }
    images_[t.key] = t.imagePath;
    ORBIT_LOG_INFO("launcher", "game '{}': tracking pid={} ({}, parent={}{}) {}", gameTitle_, t.key.pid, ToString(t.reason),
                   t.parentPid, t.isGameImage ? ", verified game image" : "", platform::WideToUtf8(ImageFileName(t.imagePath)));
}

void GameSessionProcess::RefreshLocked() {
    // Collect exit codes of tracked processes that ended since the last poll.
    for (auto it = handles_.begin(); it != handles_.end();) {
        if (::WaitForSingleObject(it->second.Get(), 0) != WAIT_OBJECT_0) {
            ++it;
            continue;
        }
        DWORD code = 0;
        const bool known = ::GetExitCodeProcess(it->second.Get(), &code) != FALSE;
        const std::wstring image = images_.contains(it->first) ? images_[it->first] : L"";
        const bool isGame = model_.IsGameImage(image);
        if (isGame || !lastExit_) lastExit_ = GameExitInfo{it->first.pid, image, code, known};
        ORBIT_LOG_INFO("launcher", "game '{}': pid={} {} exited with code 0x{:08X}{}", gameTitle_, it->first.pid,
                       platform::WideToUtf8(ImageFileName(image)), code, IsCrashExitCode(code) ? " (crash)" : "");
        model_.Remove(it->first);
        images_.erase(it->first);
        it = handles_.erase(it);
    }

    const auto snapshot = SnapshotProcesses();
    const auto adopted = model_.Update(snapshot, ResolveProcess);
    for (const auto& t : adopted) OnAdoptedLocked(t);

    // Drop handles of processes the model discarded (PID reuse or vanished without a handle signal).
    for (auto it = handles_.begin(); it != handles_.end();) {
        const bool stillTracked = std::any_of(model_.Tracked().begin(), model_.Tracked().end(),
                                              [&](const TrackedProcess& t) { return t.key == it->first; });
        if (stillTracked) {
            ++it;
        } else {
            images_.erase(it->first);
            it = handles_.erase(it);
        }
    }
}

void GameSessionProcess::Refresh() {
    std::lock_guard lock(mutex_);
    RefreshLocked();
}

bool GameSessionProcess::IsAlive() {
    std::lock_guard lock(mutex_);
    return !model_.Empty();
}

bool GameSessionProcess::HasGameImage() {
    std::lock_guard lock(mutex_);
    return model_.HasGameImage();
}

std::size_t GameSessionProcess::TrackedCount() {
    std::lock_guard lock(mutex_);
    return model_.Tracked().size();
}

std::optional<GameExitInfo> GameSessionProcess::LastExit() {
    std::lock_guard lock(mutex_);
    return lastExit_;
}

bool GameSessionProcess::IsPidInTree(DWORD pid) {
    std::lock_guard lock(mutex_);
    return model_.Pids().contains(pid);
}

DWORD GameSessionProcess::AudioRootPid() {
    std::lock_guard lock(mutex_);
    const auto games = model_.GameImagePids();
    if (!games.empty()) {
        const auto newest = std::max_element(games.begin(), games.end(),
                                             [](const auto& a, const auto& b) { return a.second < b.second; });
        return newest->first;
    }
    for (const auto& t : model_.Tracked()) {
        if (t.reason == AdoptReason::Launched) return t.key.pid;
    }
    return model_.Tracked().empty() ? 0 : model_.Tracked().front().key.pid;
}

std::vector<WindowInfo> GameSessionProcess::EnumerateTreeWindowsLocked() const {
    struct Ctx {
        std::set<std::uint32_t> pids;
        std::vector<WindowInfo> out;
    } ctx{model_.Pids(), {}};
    if (ctx.pids.empty()) return {};
    ::EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            if (!c->pids.contains(pid)) return TRUE;
            WindowInfo w;
            w.handle = reinterpret_cast<std::uintptr_t>(hwnd);
            w.pid = pid;
            w.visible = ::IsWindowVisible(hwnd) != FALSE;
            w.owned = ::GetWindow(hwnd, GW_OWNER) != nullptr;
            w.toolWindow = (::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0;
            w.iconic = ::IsIconic(hwnd) != FALSE;
            DWORD cloaked = 0;
            w.cloaked = SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
            RECT rc{};
            if (::GetClientRect(hwnd, &rc)) {
                w.clientWidth = rc.right - rc.left;
                w.clientHeight = rc.bottom - rc.top;
            }
            wchar_t cls[128]{};
            ::GetClassNameW(hwnd, cls, 128);
            w.className = cls;
            c->out.push_back(std::move(w));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return std::move(ctx.out);
}

HWND GameSessionProcess::SelectWindow(HWND current) {
    std::lock_guard lock(mutex_);
    const auto windows = EnumerateTreeWindowsLocked();
    const auto pick = SelectGameWindow(windows, model_.GameImagePids(), model_.Pids(),
                                       reinterpret_cast<std::uintptr_t>(current));
    return pick ? reinterpret_cast<HWND>(pick->handle) : nullptr;
}

bool GameSessionProcess::IsTargetWindowForeground(HWND target) {
    if (!target || !::IsWindow(target)) return false;
    const HWND fg = ::GetForegroundWindow();
    if (!fg) return false;
    DWORD targetPid = 0;
    ::GetWindowThreadProcessId(target, &targetPid);
    return fg == target && IsPidInTree(targetPid);
}

void GameSessionProcess::CloseGame(std::uint32_t gracefulWaitMs) {
    if (!LaunchedByOrbit()) {
        ORBIT_LOG_INFO("launcher", "game '{}' was already running before the session; leaving it running", gameTitle_);
        return;
    }
    std::vector<HWND> windows;
    {
        std::lock_guard lock(mutex_);
        RefreshLocked();
        if (model_.Empty()) return;
        const auto games = model_.GameImagePids();
        for (const auto& w : EnumerateTreeWindowsLocked()) {
            if (!w.visible || w.owned) continue;
            if (!games.empty() && !games.contains(w.pid)) continue;
            windows.push_back(reinterpret_cast<HWND>(w.handle));
        }
    }
    for (HWND h : windows) ::PostMessageW(h, WM_CLOSE, 0, 0);
    ORBIT_LOG_INFO("launcher", "asked '{}' to close ({} window(s)); waiting up to {} ms", gameTitle_, windows.size(),
                   gracefulWaitMs);

    const auto deadline = ::GetTickCount64() + gracefulWaitMs;
    while (::GetTickCount64() < deadline) {
        {
            std::lock_guard lock(mutex_);
            RefreshLocked();
            if (model_.Empty()) {
                ORBIT_LOG_INFO("launcher", "game '{}' closed gracefully", gameTitle_);
                return;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::lock_guard lock(mutex_);
    RefreshLocked();
    for (const auto& t : model_.Tracked()) {
        platform::UniqueHandle h(::OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, t.key.pid));
        if (!h) continue;
        const auto ct = ProcessCreateTime(h.Get());
        if (!ct || *ct != t.key.createTime) continue;  // PID now belongs to someone else
        ::TerminateProcess(h.Get(), 1);
        ORBIT_LOG_WARN("launcher", "game '{}': terminated pid={} after graceful close timeout", gameTitle_, t.key.pid);
    }
}

}  // namespace orbit::host

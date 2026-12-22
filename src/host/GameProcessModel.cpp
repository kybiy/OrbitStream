#include "host/GameProcessModel.h"

#include <algorithm>
#include <cwctype>
#include <tuple>

namespace orbit::host {

std::wstring NormalizeImagePath(std::wstring_view path) {
    std::wstring out;
    out.reserve(path.size());
    for (wchar_t c : path) {
        if (c == L'/') c = L'\\';
        out.push_back(static_cast<wchar_t>(std::towlower(c)));
    }
    // "\\?\C:\..." (extended-length prefix) compares equal to "C:\...".
    if (out.starts_with(L"\\\\?\\")) out.erase(0, 4);
    return out;
}

std::wstring ImageFileName(std::wstring_view normalizedPath) {
    const auto slash = normalizedPath.find_last_of(L'\\');
    return std::wstring(slash == std::wstring_view::npos ? normalizedPath : normalizedPath.substr(slash + 1));
}

bool IsCrashReporterExecutable(std::wstring_view normalizedFileName) noexcept {
    static constexpr std::wstring_view kCrashReporters[] = {
        L"crashreportclient.exe",
        L"werfault.exe",
        L"werfaultsecure.exe",
        L"dwwin.exe",
        L"bsndrpt.exe",
        L"bugsplat.exe",
        L"bugsplat64.exe",
        L"ue4prereqsetup_x64.exe",
    };
    return std::find(std::begin(kCrashReporters), std::end(kCrashReporters), normalizedFileName) != std::end(kCrashReporters);
}

std::string_view ToString(AdoptReason r) noexcept {
    switch (r) {
        case AdoptReason::Launched: return "launched";
        case AdoptReason::Child: return "child";
        case AdoptReason::ExecutableIdentity: return "executable-identity";
        case AdoptReason::AlreadyRunning: return "already-running";
    }
    return "?";
}

ProcessTreeModel::ProcessTreeModel(ProcessModelOptions options) : options_(std::move(options)) {
    for (const auto& p : options_.gameImagePaths) {
        if (p.empty()) continue;
        auto n = NormalizeImagePath(p);
        gameFileNames_.insert(ImageFileName(n));
        gameImages_.insert(std::move(n));
    }
}

bool ProcessTreeModel::IsGameImage(std::wstring_view path) const {
    return gameImages_.contains(NormalizeImagePath(path));
}

void ProcessTreeModel::AddLaunched(ProcessKey key, std::wstring_view imagePath) {
    if (FindByPid(key.pid)) return;
    TrackedProcess t;
    t.key = key;
    t.imagePath = NormalizeImagePath(imagePath);
    t.reason = AdoptReason::Launched;
    t.isGameImage = gameImages_.contains(t.imagePath);
    tracked_.push_back(std::move(t));
}

const TrackedProcess* ProcessTreeModel::FindByPid(std::uint32_t pid) const {
    for (const auto& t : tracked_) {
        if (t.key.pid == pid) return &t;
    }
    return nullptr;
}

void ProcessTreeModel::Remove(const ProcessKey& key) {
    std::erase_if(tracked_, [&](const TrackedProcess& t) { return t.key == key; });
}

bool ProcessTreeModel::HasGameImage() const noexcept {
    return std::any_of(tracked_.begin(), tracked_.end(), [](const TrackedProcess& t) { return t.isGameImage; });
}

std::set<std::uint32_t> ProcessTreeModel::Pids() const {
    std::set<std::uint32_t> out;
    for (const auto& t : tracked_) out.insert(t.key.pid);
    return out;
}

std::map<std::uint32_t, std::uint64_t> ProcessTreeModel::GameImagePids() const {
    std::map<std::uint32_t, std::uint64_t> out;
    for (const auto& t : tracked_) {
        if (t.isGameImage) out[t.key.pid] = t.key.createTime;
    }
    return out;
}

std::vector<TrackedProcess> ProcessTreeModel::Update(std::span<const ProcessSnapshotEntry> snapshot, const Resolver& resolve) {
    std::map<std::uint32_t, const ProcessSnapshotEntry*> byPid;
    for (const auto& e : snapshot) byPid[e.pid] = &e;

    // 1. Drop processes that exited or whose PID now belongs to another process.
    std::erase_if(tracked_, [&](const TrackedProcess& t) {
        if (!byPid.contains(t.key.pid)) return true;
        const auto d = resolve(t.key.pid);
        return !d || d->createTime != t.key.createTime;
    });
    std::erase_if(rejected_, [&](const auto& kv) {
        const auto it = byPid.find(kv.first);
        return it == byPid.end() || it->second->parentPid != kv.second.parentPid || it->second->exeName != kv.second.exeName;
    });

    // 2. Adopt verified children and verified game images until nothing changes.
    std::vector<TrackedProcess> adopted;
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto& e : snapshot) {
            if (e.pid == 0 || FindByPid(e.pid) || rejected_.contains(e.pid)) continue;
            const TrackedProcess* parent = FindByPid(e.parentPid);
            const bool nameMatch = gameFileNames_.contains(NormalizeImagePath(e.exeName));
            if (!parent && !nameMatch) continue;

            const auto d = resolve(e.pid);
            if (!d || d->createTime == 0) {
                rejected_[e.pid] = Rejected{e.parentPid, e.exeName};
                continue;
            }
            TrackedProcess t;
            t.key = ProcessKey{e.pid, d->createTime};
            t.parentPid = e.parentPid;
            t.imagePath = NormalizeImagePath(d->imagePath);
            t.isGameImage = gameImages_.contains(t.imagePath);

            // Never adopt crash-reporter / bug-dialog children (e.g. Unreal CrashReportClient.exe
            // spawned when a game crashes), so the host detects GameCrashed cleanly instead of
            // switching capture and audio to the crash dialog.
            if (!t.isGameImage && IsCrashReporterExecutable(ImageFileName(t.imagePath))) {
                rejected_[e.pid] = Rejected{e.parentPid, e.exeName};
                continue;
            }

            if (parent && d->createTime >= parent->key.createTime) {
                t.reason = AdoptReason::Child;
            } else if (t.isGameImage && d->createTime + options_.launchSlack >= options_.launchTime) {
                t.reason = AdoptReason::ExecutableIdentity;
            } else if (t.isGameImage && options_.adoptAlreadyRunning) {
                t.reason = AdoptReason::AlreadyRunning;
            } else {
                // Same file name but another path, a PID-reused "parent", or an old instance.
                rejected_[e.pid] = Rejected{e.parentPid, e.exeName};
                continue;
            }
            adopted.push_back(t);
            tracked_.push_back(std::move(t));
            changed = true;
        }
    }
    return adopted;
}

// ---- windows -----------------------------------------------------------------

bool IsExcludedWindowClass(std::wstring_view className) noexcept {
    static constexpr std::wstring_view kExcluded[] = {
        L"IME", L"MSCTFIME UI", L"ConsoleWindowClass", L"#32770", L"tooltips_class32", L"Shell_TrayWnd",
        L"Progman", L"WorkerW", L"CASCADIA_HOSTING_WINDOW_CLASS", L"PseudoConsoleWindow",
    };
    return std::find(std::begin(kExcluded), std::end(kExcluded), className) != std::end(kExcluded);
}

std::optional<WindowInfo> SelectGameWindow(std::span<const WindowInfo> windows,
                                           const std::map<std::uint32_t, std::uint64_t>& gameImagePids,
                                           const std::set<std::uint32_t>& treePids, std::uintptr_t currentHandle) {
    const WindowInfo* best = nullptr;
    std::tuple<int, std::uint64_t, int, long long> bestRank{};
    for (const auto& w : windows) {
        if (!treePids.contains(w.pid)) continue;
        if (!w.visible || w.cloaked || w.owned || w.toolWindow) continue;
        if (IsExcludedWindowClass(w.className)) continue;
        if (w.iconic) {
            if (w.handle != currentHandle) continue;
        } else if (w.clientWidth < kMinGameClientWidth || w.clientHeight < kMinGameClientHeight) {
            continue;
        }
        const auto g = gameImagePids.find(w.pid);
        const bool isGame = g != gameImagePids.end();
        const std::tuple<int, std::uint64_t, int, long long> rank{
            isGame ? 1 : 0, isGame ? g->second : 0, w.handle == currentHandle ? 1 : 0,
            static_cast<long long>(w.clientWidth) * w.clientHeight};
        if (!best || rank > bestRank) {
            best = &w;
            bestRank = rank;
        }
    }
    if (!best) return std::nullopt;
    return *best;
}

std::optional<std::uintptr_t> WindowStabilityGate::Observe(std::optional<std::uintptr_t> candidate, std::int64_t nowUs) {
    if (!candidate || *candidate == 0) {
        Reset();
        return std::nullopt;
    }
    if (*candidate != current_) {
        current_ = *candidate;
        sinceUs_ = nowUs;
    }
    if (nowUs - sinceUs_ >= stableUs_) return current_;
    return std::nullopt;
}

}  // namespace orbit::host

#include "core/Log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <thread>

namespace orbit::log {
namespace {

struct LoggerState {
    std::mutex mutex;
    std::ofstream file;
    bool toStderr = true;
};

LoggerState& State() {
    static LoggerState state;
    return state;
}

std::atomic<Level> g_level{Level::Info};

constexpr std::string_view LevelName(Level level) {
    switch (level) {
        case Level::Trace: return "TRACE";
        case Level::Debug: return "DEBUG";
        case Level::Info: return "INFO ";
        case Level::Warn: return "WARN ";
        case Level::Error: return "ERROR";
        case Level::Off: return "OFF  ";
    }
    return "?";
}

}  // namespace

void Configure(Level minLevel, const std::filesystem::path& file, bool toStderr) {
    auto& s = State();
    std::lock_guard lock(s.mutex);
    g_level = minLevel;
    s.toStderr = toStderr;
    if (s.file.is_open()) s.file.close();
    if (!file.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        s.file.open(file, std::ios::out | std::ios::app);
    }
}

void SetLevel(Level minLevel) { g_level = minLevel; }
Level GetLevel() noexcept { return g_level.load(std::memory_order_relaxed); }

bool ParseLevel(std::string_view text, Level& out) {
    if (text == "trace") out = Level::Trace;
    else if (text == "debug") out = Level::Debug;
    else if (text == "info") out = Level::Info;
    else if (text == "warn") out = Level::Warn;
    else if (text == "error") out = Level::Error;
    else if (text == "off") out = Level::Off;
    else return false;
    return true;
}

void Shutdown() {
    auto& s = State();
    std::lock_guard lock(s.mutex);
    if (s.file.is_open()) s.file.close();
}

void Write(Level level, std::string_view component, std::string_view message) {
    if (level < GetLevel() || level == Level::Off) return;
    const auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
    const auto tid = std::hash<std::thread::id>{}(std::this_thread::get_id()) % 100000;
    const std::string line =
        std::format("{:%Y-%m-%dT%H:%M:%S}Z {} [{}] tid={} {}\n", now, LevelName(level), component, tid, message);

    auto& s = State();
    std::lock_guard lock(s.mutex);
    if (s.toStderr) {
        std::fwrite(line.data(), 1, line.size(), stderr);
    }
    if (s.file.is_open()) {
        // R5.4.4: flush every line. R5.4.3 flushed only WARN+ and a few components, so the INFO lines written
        // before a hang or kill ([server] session ended, [launcher], [udp] ...) never reached host.log.
        s.file << line;
        s.file.flush();
    }
}

}  // namespace orbit::log

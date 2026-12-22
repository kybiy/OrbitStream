#pragma once

#include <filesystem>
#include <format>
#include <string>
#include <string_view>

namespace orbit::log {

enum class Level { Trace = 0, Debug, Info, Warn, Error, Off };

// Process-wide logging configuration. Called once from main() before threads
// start; afterwards the logger is only read (writes are serialised internally).
void Configure(Level minLevel, const std::filesystem::path& file = {}, bool toStderr = true);
void SetLevel(Level minLevel);
[[nodiscard]] Level GetLevel() noexcept;
[[nodiscard]] bool ParseLevel(std::string_view text, Level& out);
void Shutdown();

// Writes one line: "<utc-time> <LEVEL> [component] tid=<id> message".
// Messages use "key=value" fields so logs stay grep/parse friendly.
// NEVER pass secrets (pairing codes, session tokens, keys) to the logger.
void Write(Level level, std::string_view component, std::string_view message);

template <class... Args>
void Logf(Level level, std::string_view component, std::format_string<Args...> fmt, Args&&... args) {
    if (level < GetLevel()) return;
    Write(level, component, std::format(fmt, std::forward<Args>(args)...));
}

}  // namespace orbit::log

#define ORBIT_LOG_TRACE(comp, ...) ::orbit::log::Logf(::orbit::log::Level::Trace, comp, __VA_ARGS__)
#define ORBIT_LOG_DEBUG(comp, ...) ::orbit::log::Logf(::orbit::log::Level::Debug, comp, __VA_ARGS__)
#define ORBIT_LOG_INFO(comp, ...) ::orbit::log::Logf(::orbit::log::Level::Info, comp, __VA_ARGS__)
#define ORBIT_LOG_WARN(comp, ...) ::orbit::log::Logf(::orbit::log::Level::Warn, comp, __VA_ARGS__)
#define ORBIT_LOG_ERROR(comp, ...) ::orbit::log::Logf(::orbit::log::Level::Error, comp, __VA_ARGS__)

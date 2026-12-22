#include "core/CommandLine.h"

#include <windows.h>

#include <format>

namespace orbit {

Status CommandLine::Parse(const std::vector<std::string>& args) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (!a.starts_with("--") || a.size() < 3) {
            return MakeError(ErrorCode::InvalidArgument, std::format("unexpected argument '{}'", a));
        }
        const std::string name = a.substr(2);
        if (flags_.contains(name)) {
            seenFlags_.insert(name);
            continue;
        }
        if (!options_.contains(name)) return MakeError(ErrorCode::InvalidArgument, std::format("unknown option '{}'", a));
        if (i + 1 >= args.size()) return MakeError(ErrorCode::InvalidArgument, std::format("option '{}' needs a value", a));
        values_.emplace_back(name, args[++i]);
    }
    return Ok();
}

bool CommandLine::Has(std::string_view name) const {
    if (seenFlags_.contains(name)) return true;
    for (const auto& [k, v] : values_) {
        if (k == name) return true;
    }
    return false;
}

std::optional<std::string> CommandLine::Get(std::string_view name) const {
    std::optional<std::string> last;
    for (const auto& [k, v] : values_) {
        if (k == name) last = v;
    }
    return last;
}

std::vector<std::string> CommandLine::FromWide(int argc, wchar_t** argv) {
    std::vector<std::string> out;
    for (int i = 1; i < argc; ++i) {
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? static_cast<std::size_t>(n - 1) : 0, '\0');
        if (n > 1) ::WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, s.data(), n, nullptr, nullptr);
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace orbit

#pragma once

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"

namespace orbit {

// Parses "--name value" options and "--flag" switches. Every option a program
// accepts must be declared, so misspelled options are rejected, not ignored.
class CommandLine {
public:
    CommandLine& Option(std::string name) { options_.insert(std::move(name)); return *this; }
    CommandLine& Flag(std::string name) { flags_.insert(std::move(name)); return *this; }

    [[nodiscard]] Status Parse(const std::vector<std::string>& args);

    [[nodiscard]] bool Has(std::string_view name) const;
    [[nodiscard]] std::optional<std::string> Get(std::string_view name) const;
    // All parsed "--option value" pairs in command-line order.
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& Values() const { return values_; }

    static std::vector<std::string> FromWide(int argc, wchar_t** argv);

private:
    std::set<std::string, std::less<>> options_;
    std::set<std::string, std::less<>> flags_;
    std::set<std::string, std::less<>> seenFlags_;
    std::vector<std::pair<std::string, std::string>> values_;
};

}  // namespace orbit

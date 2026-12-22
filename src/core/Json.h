#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace orbit {

// Minimal streaming JSON writer (output only) used for diagnostics reports and
// the future IPC interface. Produces compact, valid UTF-8 JSON.
class JsonWriter {
public:
    JsonWriter& BeginObject();
    JsonWriter& EndObject();
    JsonWriter& BeginArray();
    JsonWriter& EndArray();
    JsonWriter& Key(std::string_view key);
    JsonWriter& Value(std::string_view v);
    JsonWriter& Value(const char* v) { return Value(std::string_view(v)); }
    JsonWriter& Value(bool v);
    JsonWriter& Value(std::int64_t v);
    JsonWriter& Value(std::uint64_t v);
    JsonWriter& Value(int v) { return Value(static_cast<std::int64_t>(v)); }
    JsonWriter& Value(unsigned v) { return Value(static_cast<std::uint64_t>(v)); }
    JsonWriter& Value(double v);
    JsonWriter& Null();

    template <class T>
    JsonWriter& Field(std::string_view key, const T& v) {
        Key(key);
        return Value(v);
    }

    [[nodiscard]] const std::string& Str() const noexcept { return out_; }

    static std::string Escape(std::string_view s);

private:
    void Separator();
    std::string out_;
    std::vector<bool> first_;  // per nesting level: no element written yet
    bool afterKey_ = false;
};

}  // namespace orbit

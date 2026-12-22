#include "core/Json.h"

#include <cmath>
#include <format>

namespace orbit {

std::string JsonWriter::Escape(std::string_view s) {
    std::string r;
    r.reserve(s.size() + 2);
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': r += "\\\""; break;
            case '\\': r += "\\\\"; break;
            case '\n': r += "\\n"; break;
            case '\r': r += "\\r"; break;
            case '\t': r += "\\t"; break;
            case '\b': r += "\\b"; break;
            case '\f': r += "\\f"; break;
            default:
                if (c < 0x20) r += std::format("\\u{:04x}", c);
                else r += ch;
        }
    }
    return r;
}

void JsonWriter::Separator() {
    if (afterKey_) {
        afterKey_ = false;
        return;
    }
    if (!first_.empty()) {
        if (!first_.back()) out_ += ',';
        first_.back() = false;
    }
}

JsonWriter& JsonWriter::BeginObject() {
    Separator();
    out_ += '{';
    first_.push_back(true);
    return *this;
}
JsonWriter& JsonWriter::EndObject() {
    out_ += '}';
    first_.pop_back();
    return *this;
}
JsonWriter& JsonWriter::BeginArray() {
    Separator();
    out_ += '[';
    first_.push_back(true);
    return *this;
}
JsonWriter& JsonWriter::EndArray() {
    out_ += ']';
    first_.pop_back();
    return *this;
}
JsonWriter& JsonWriter::Key(std::string_view key) {
    Separator();
    out_ += '"';
    out_ += Escape(key);
    out_ += "\":";
    afterKey_ = true;
    return *this;
}
JsonWriter& JsonWriter::Value(std::string_view v) {
    Separator();
    out_ += '"';
    out_ += Escape(v);
    out_ += '"';
    return *this;
}
JsonWriter& JsonWriter::Value(bool v) {
    Separator();
    out_ += v ? "true" : "false";
    return *this;
}
JsonWriter& JsonWriter::Value(std::int64_t v) {
    Separator();
    out_ += std::to_string(v);
    return *this;
}
JsonWriter& JsonWriter::Value(std::uint64_t v) {
    Separator();
    out_ += std::to_string(v);
    return *this;
}
JsonWriter& JsonWriter::Value(double v) {
    Separator();
    if (!std::isfinite(v)) out_ += "null";
    else out_ += std::format("{:.3f}", v);
    return *this;
}
JsonWriter& JsonWriter::Null() {
    Separator();
    out_ += "null";
    return *this;
}

}  // namespace orbit

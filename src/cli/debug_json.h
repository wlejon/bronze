#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

// JSON text written, for the Debug Adapter Protocol.
namespace bronze::cli {

inline std::string jsonQuoted(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char code[16];
                    std::snprintf(code, sizeof(code), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += code;
                } else {
                    out += c;
                }
        }
    }
    return out + "\"";
}

class JsonObject {
public:
    // `value` is JSON already.
    JsonObject& raw(std::string_view key, std::string_view value) {
        text_ += text_.size() == 1 ? "" : ",";
        text_ += jsonQuoted(key) + ":";
        text_ += value;
        return *this;
    }
    JsonObject& text(std::string_view key, std::string_view value) { return raw(key, jsonQuoted(value)); }
    JsonObject& number(std::string_view key, uint64_t value) { return raw(key, std::to_string(value)); }
    JsonObject& flag(std::string_view key, bool value) { return raw(key, value ? "true" : "false"); }
    std::string str() const { return text_ + "}"; }

private:
    std::string text_ = "{";
};

inline std::string jsonArray(const std::vector<std::string>& items) {
    std::string out = "[";
    for (size_t i = 0; i < items.size(); ++i) out += (i == 0 ? "" : ",") + items[i];
    return out + "]";
}

}  // namespace bronze::cli

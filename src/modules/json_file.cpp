#include "modules/json_file.h"

#include <cstdint>
#include <fstream>
#include <sstream>

namespace bronze::modules {

json::Units jsonUnits(std::string_view utf8) {
    json::Units out;
    out.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = c;
        size_t extra = 0;
        if (c >= 0xF0 && c < 0xF8) {
            cp = c & 0x07u;
            extra = 3;
        } else if (c >= 0xE0 && c < 0xF0) {
            cp = c & 0x0Fu;
            extra = 2;
        } else if (c >= 0xC0 && c < 0xE0) {
            cp = c & 0x1Fu;
            extra = 1;
        } else if (c >= 0x80) {
            cp = 0xFFFD;
        }
        bool ok = i + extra < utf8.size();
        for (size_t k = 1; ok && k <= extra; ++k) {
            const unsigned char cc = static_cast<unsigned char>(utf8[i + k]);
            ok = (cc & 0xC0) == 0x80;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (!ok || cp > 0x10FFFF) {
            cp = 0xFFFD;
            extra = 0;
        }
        i += extra + 1;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::string jsonUtf8(const json::Units& units) {
    std::string out;
    out.reserve(units.size());
    for (size_t i = 0; i < units.size(); ++i) {
        uint32_t cp = units[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < units.size() && units[i + 1] >= 0xDC00 &&
            units[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (units[++i] - 0xDC00u);
        }
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    return out;
}

const json::Value* jsonMember(const json::Value& object, std::string_view key) {
    if (object.kind != json::Value::Kind::Object) return nullptr;
    const json::Units wanted = jsonUnits(key);
    const json::Value* found = nullptr;
    for (const auto& m : object.members) {
        if (m.key == wanted) found = m.value.get();
    }
    return found;
}

std::string jsonText(const json::Value* value) {
    return value && value->kind == json::Value::Kind::String ? jsonUtf8(value->text)
                                                             : std::string();
}

const char* jsonKindName(const json::Value& value) {
    switch (value.kind) {
        case json::Value::Kind::Null: return "null";
        case json::Value::Kind::Bool: return "a boolean";
        case json::Value::Kind::Number: return "a number";
        case json::Value::Kind::String: return "a string";
        case json::Value::Kind::Array: return "an array";
        case json::Value::Kind::Object: return "an object";
    }
    return "a value";
}

bool readTextFile(const std::filesystem::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

std::string blankJsonComments(std::string_view text) {
    std::string out(text);
    const auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    if (out.rfind("\xEF\xBB\xBF", 0) == 0) out.replace(0, 3, "   ");
    size_t comma = std::string::npos;  // a ',' with only space and comments after it
    for (size_t i = 0; i < out.size(); ++i) {
        const char c = out[i];
        if (c == '"') {
            for (++i; i < out.size() && out[i] != '"'; ++i) {
                if (out[i] == '\\') ++i;
            }
            comma = std::string::npos;
        } else if (c == '/' && i + 1 < out.size() && out[i + 1] == '/') {
            for (; i < out.size() && out[i] != '\n'; ++i) out[i] = ' ';
        } else if (c == '/' && i + 1 < out.size() && out[i + 1] == '*') {
            size_t end = out.find("*/", i + 2);
            end = end == std::string::npos ? out.size() : end + 2;
            for (; i < end; ++i) {
                if (out[i] != '\n') out[i] = ' ';
            }
            --i;
        } else if (c == ',') {
            comma = i;
        } else if ((c == '}' || c == ']') && comma != std::string::npos) {
            out[comma] = ' ';
            comma = std::string::npos;
        } else if (!isSpace(c)) {
            comma = std::string::npos;
        }
    }
    return out;
}

}  // namespace bronze::modules

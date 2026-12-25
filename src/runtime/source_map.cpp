// Reading a source map: the comment that names it, its JSON, and the Base64
// VLQ segments, kept as one sorted list per generated line.

#include "runtime/source_map.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "json/json.h"

namespace bronze::runtime {

namespace {

namespace fs = std::filesystem;

struct Segment {
    uint32_t column = 0;  // generated, 0-based
    int32_t source = -1;  // into `sources`; -1 maps to nothing
    uint32_t line = 0;    // original, 0-based
    uint32_t sourceColumn = 0;
};

struct SourceMap {
    std::vector<std::string> sources;
    std::vector<std::vector<Segment>> lines;  // by generated line, 0-based
    // The generated lines holding anything but ASCII. Bronze counts columns in
    // bytes and a source map in UTF-16 units, which differ only there.
    std::unordered_map<uint32_t, std::string> wideLines;
};

bool readFile(const fs::path& path, std::string& out) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

int base64Digit(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

std::string decodeBase64(std::string_view text) {
    std::string out;
    uint32_t bits = 0;
    int have = 0;
    for (const char c : text) {
        const int digit = base64Digit(c);
        if (digit < 0) break;
        bits = (bits << 6) | static_cast<uint32_t>(digit);
        have += 6;
        if (have >= 8) {
            have -= 8;
            out += static_cast<char>((bits >> have) & 0xFF);
        }
    }
    return out;
}

std::string decodePercent(std::string_view text) {
    const auto hex = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && hex(text[i + 1]) >= 0 &&
            hex(text[i + 2]) >= 0) {
            out += static_cast<char>(hex(text[i + 1]) * 16 + hex(text[i + 2]));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

// A `file:` URL as a path; any other text unchanged.
std::string pathOfUrl(const std::string& text) {
    if (text.rfind("file://", 0) != 0) return text;
    std::string path = decodePercent(std::string_view(text).substr(7));
    // `file:///C:/x`: the slash before the drive letter is not the path's.
    if (path.size() > 2 && path[0] == '/' && path[2] == ':') path.erase(0, 1);
    return path;
}

bool hasScheme(std::string_view text) {
    const size_t colon = text.find(':');
    // One letter before the colon is a Windows drive.
    return colon != std::string_view::npos && colon > 1 && text.find('/') > colon;
}

// The JSON reader takes UTF-16 units. Bytes go in as units of the same value
// and come back as they were, so a UTF-8 file name survives; a unit above 0xFF
// was a \u escape and becomes UTF-8.
std::u16string bytesAsUnits(std::string_view bytes) {
    std::u16string out;
    out.reserve(bytes.size());
    for (const char c : bytes) out.push_back(static_cast<unsigned char>(c));
    return out;
}

std::string unitsAsBytes(const std::u16string& units) {
    std::string out;
    for (const char16_t u : units) {
        if (u < 0x100) {
            out += static_cast<char>(u);
        } else if (u < 0x800) {
            out += static_cast<char>(0xC0 | (u >> 6));
            out += static_cast<char>(0x80 | (u & 0x3F));
        } else {
            out += static_cast<char>(0xE0 | (u >> 12));
            out += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (u & 0x3F));
        }
    }
    return out;
}

const json::Value* member(const json::Value& object, std::u16string_view key) {
    for (const auto& m : object.members) {
        if (m.key == key) return m.value.get();
    }
    return nullptr;
}

std::string textOf(const json::Value* value) {
    return value && value->kind == json::Value::Kind::String ? unitsAsBytes(value->text)
                                                             : std::string();
}

uint32_t numberOf(const json::Value* value) {
    if (!value || value->kind != json::Value::Kind::Number || !(value->number >= 0) ||
        value->number > 1e9) {
        return 0;
    }
    return static_cast<uint32_t>(value->number);
}

// One Base64 VLQ number at `i`. False at the end of a segment or on a digit
// that is none.
bool readVlq(const std::u16string& text, size_t& i, int64_t& out) {
    uint64_t value = 0;
    int shift = 0;
    for (; i < text.size() && shift < 60; shift += 5) {
        const int digit = text[i] < 0x80 ? base64Digit(static_cast<char>(text[i])) : -1;
        if (digit < 0) return false;
        ++i;
        value |= static_cast<uint64_t>(digit & 31) << shift;
        if ((digit & 32) == 0) {
            const auto magnitude = static_cast<int64_t>(value >> 1);
            out = (value & 1) ? -magnitude : magnitude;
            return true;
        }
    }
    return false;
}

void readMappings(const std::u16string& text, uint32_t firstLine, uint32_t firstColumn,
                  int32_t firstSource, size_t sourceCount, SourceMap& map) {
    int64_t source = 0;
    int64_t line = 0;
    int64_t sourceColumn = 0;
    int64_t column = 0;
    size_t at = firstLine;
    const auto wanted = [&](size_t n) {
        if (map.lines.size() <= n) map.lines.resize(n + 1);
    };
    wanted(at);
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == u';') {
            ++i;
            ++at;
            column = 0;
            wanted(at);
            continue;
        }
        if (text[i] == u',') {
            ++i;
            continue;
        }
        int64_t delta = 0;
        if (!readVlq(text, i, delta)) return;
        column += delta;
        Segment segment;
        segment.column = static_cast<uint32_t>(std::max<int64_t>(column, 0));
        // A section's offset shifts the columns of its first line only.
        if (at == firstLine) segment.column += firstColumn;
        if (i < text.size() && text[i] != u',' && text[i] != u';') {
            int64_t name = 0;
            if (!readVlq(text, i, delta)) return;
            source += delta;
            if (!readVlq(text, i, delta)) return;
            line += delta;
            if (!readVlq(text, i, delta)) return;
            sourceColumn += delta;
            if (i < text.size() && text[i] != u',' && text[i] != u';' && !readVlq(text, i, name)) {
                return;
            }
            if (source >= 0 && static_cast<uint64_t>(source) < sourceCount && line >= 0 &&
                sourceColumn >= 0) {
                segment.source = firstSource + static_cast<int32_t>(source);
                segment.line = static_cast<uint32_t>(line);
                segment.sourceColumn = static_cast<uint32_t>(sourceColumn);
            }
        }
        map.lines[at].push_back(segment);
    }
}

// A name in `sources`, as a path when it is one: relative to the map, or to
// the script for an inline map.
std::string sourceName(const std::string& root, std::string name, const fs::path& dir) {
    if (!root.empty() && !hasScheme(name) && (name.empty() || name[0] != '/')) {
        name = root + (root.back() == '/' ? "" : "/") + name;
    }
    if (name.rfind("file://", 0) == 0) return pathOfUrl(name);
    if (hasScheme(name)) return name;
    const fs::path path(name);
    return (path.is_absolute() ? path : dir / path).lexically_normal().generic_string();
}

bool readMap(const json::Value& root, const fs::path& dir, uint32_t line, uint32_t column,
             int depth, SourceMap& map) {
    if (root.kind != json::Value::Kind::Object || depth > 4) return false;
    if (const json::Value* sections = member(root, u"sections")) {
        for (const auto& section : sections->elements) {
            const json::Value* offset = member(*section, u"offset");
            const json::Value* inner = member(*section, u"map");
            if (!offset || !inner) continue;
            const uint32_t down = numberOf(member(*offset, u"line"));
            const uint32_t right = numberOf(member(*offset, u"column"));
            readMap(*inner, dir, line + down, down == 0 ? column + right : right, depth + 1, map);
        }
        return true;
    }
    const json::Value* mappings = member(root, u"mappings");
    const json::Value* sources = member(root, u"sources");
    if (!mappings || mappings->kind != json::Value::Kind::String || !sources) return false;
    const auto first = static_cast<int32_t>(map.sources.size());
    const std::string sourceRoot = textOf(member(root, u"sourceRoot"));
    for (const auto& s : sources->elements) {
        map.sources.push_back(sourceName(sourceRoot, textOf(s.get()), dir));
    }
    readMappings(mappings->text, line, column, first, sources->elements.size(), map);
    return true;
}

// The URL of the last `//# sourceMappingURL=` comment.
std::string_view mappingUrl(std::string_view text) {
    static constexpr std::string_view kComment = "sourceMappingURL=";
    size_t at = text.rfind(kComment);
    while (at != std::string_view::npos) {
        if (at >= 4 && text[at - 4] == '/' && text[at - 3] == '/' &&
            (text[at - 2] == '#' || text[at - 2] == '@') &&
            (text[at - 1] == ' ' || text[at - 1] == '\t')) {
            const std::string_view rest = text.substr(at + kComment.size());
            return rest.substr(0, rest.find_first_of(" \t\r\n\"'`"));
        }
        if (at == 0) break;
        at = text.rfind(kComment, at - 1);
    }
    return {};
}

void keepWideLines(std::string_view text, SourceMap& map) {
    uint32_t line = 0;
    while (!text.empty()) {
        const size_t end = text.find('\n');
        const std::string_view one = text.substr(0, end);
        if (std::any_of(one.begin(), one.end(),
                        [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
            map.wideLines.emplace(line, std::string(one));
        }
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
        ++line;
    }
}

std::shared_ptr<const SourceMap> loadFor(const fs::path& script) {
    std::string text;
    if (!readFile(script, text)) return nullptr;
    const std::string_view url = mappingUrl(text);
    if (url.empty()) return nullptr;
    std::string mapText;
    fs::path dir = script.parent_path();
    if (url.substr(0, 5) == "data:") {
        const size_t comma = url.find(',');
        if (comma == std::string_view::npos) return nullptr;
        const std::string_view head = url.substr(0, comma);
        const std::string_view body = url.substr(comma + 1);
        mapText = head.find(";base64") != std::string_view::npos ? decodeBase64(decodePercent(body))
                                                                 : decodePercent(body);
    } else {
        const std::string named(url);
        if (hasScheme(named) && named.rfind("file://", 0) != 0) return nullptr;
        fs::path path(named.rfind("file://", 0) == 0 ? pathOfUrl(named) : decodePercent(named));
        if (!path.is_absolute()) path = dir / path;
        if (!readFile(path, mapText)) return nullptr;
        dir = path.parent_path();
    }
    if (mapText.rfind("\xEF\xBB\xBF", 0) == 0) mapText.erase(0, 3);
    // A map served with an XSSI guard has `)]}'` on a line of its own first.
    if (mapText.rfind(")]}", 0) == 0) mapText.erase(0, std::min(mapText.find('\n'), mapText.size()));
    std::string error;
    const json::ValuePtr root = json::parse(bytesAsUnits(mapText), error);
    if (!root) return nullptr;
    auto map = std::make_shared<SourceMap>();
    if (!readMap(*root, dir, 0, 0, 0, *map)) return nullptr;
    for (auto& line : map->lines) {
        std::stable_sort(line.begin(), line.end(), [](const Segment& a, const Segment& b) {
            return a.column < b.column;
        });
    }
    keepWideLines(text, *map);
    return map;
}

struct Cached {
    std::shared_ptr<const SourceMap> map;
    fs::file_time_type written{};
    std::chrono::steady_clock::time_point checked;
};

// The script's map as of now: a script rewritten since (a hot reload) is read
// again, looked for at most once a second.
std::shared_ptr<const SourceMap> mapOf(const std::string& file) {
    static std::mutex mutex;
    static auto* cache = new std::unordered_map<std::string, Cached>();
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard lock(mutex);
    const auto known = cache->find(file);
    if (known != cache->end() && now - known->second.checked < std::chrono::seconds(1)) {
        return known->second.map;
    }
    const fs::path path(pathOfUrl(file));
    std::error_code ec;
    const fs::file_time_type written = fs::last_write_time(path, ec);
    if (known != cache->end() && (ec || written == known->second.written)) {
        known->second.checked = now;
        return known->second.map;
    }
    Cached entry;
    entry.checked = now;
    if (!ec) {
        entry.written = written;
        entry.map = loadFor(path);
    }
    std::shared_ptr<const SourceMap> map = entry.map;
    (*cache)[file] = std::move(entry);
    return map;
}

// The 0-based UTF-16 column of a 0-based byte column.
uint32_t unitColumn(const std::string& line, uint32_t bytes) {
    uint32_t units = 0;
    for (size_t i = 0; i < line.size() && i < bytes; ++i) {
        const auto c = static_cast<unsigned char>(line[i]);
        if ((c & 0xC0) == 0x80) continue;
        units += c >= 0xF0 ? 2 : 1;
    }
    return units;
}

}  // namespace

bool toOriginalPosition(std::string& file, uint32_t& line, uint32_t& col) {
    if (file.empty() || file[0] == '<' || line == 0) return false;
    const std::shared_ptr<const SourceMap> map = mapOf(file);
    if (!map || line > map->lines.size()) return false;
    uint32_t column = col == 0 ? 0 : col - 1;
    const auto wide = map->wideLines.find(line - 1);
    if (wide != map->wideLines.end()) column = unitColumn(wide->second, column);
    const std::vector<Segment>& segments = map->lines[line - 1];
    auto after = std::upper_bound(segments.begin(), segments.end(), column,
                                  [](uint32_t c, const Segment& s) { return c < s.column; });
    // A line without a column is the first thing on it.
    if (after == segments.begin() && col == 0 && after != segments.end()) ++after;
    if (after == segments.begin()) return false;
    const Segment& segment = *--after;
    if (segment.source < 0) return false;
    file = map->sources[static_cast<size_t>(segment.source)];
    line = segment.line + 1;
    col = segment.sourceColumn + 1;
    return true;
}

}  // namespace bronze::runtime

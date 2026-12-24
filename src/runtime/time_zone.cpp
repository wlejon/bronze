// The system's time zone database (time_zone.h).

#include "runtime/time_zone.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "runtime/date.h"

#if defined(_WIN32)
#include <chrono>
#else
#include <dirent.h>
#include <unistd.h>

#include <fstream>
#include <iterator>
#include <sstream>
#endif

namespace bronze::runtime::datetime {

namespace {

bool sameName(std::string_view a, std::string_view b) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return lower(x) == lower(y); });
}

}  // namespace

#if defined(_WIN32)

bool systemZoneName(std::string_view input, std::string& name) {
    try {
        const auto& tzdb = std::chrono::get_tzdb();
        for (const auto& z : tzdb.zones) {
            if (sameName(input, z.name())) return name = std::string(z.name()), true;
        }
        for (const auto& link : tzdb.links) {
            if (sameName(input, link.name())) return name = std::string(link.name()), true;
        }
    } catch (...) {  // no database
    }
    return false;
}

std::string systemZoneTarget(const std::string& name) {
    try {
        for (const auto& link : std::chrono::get_tzdb().links) {
            if (link.name() == name) return std::string(link.target());
        }
    } catch (...) {  // no database
    }
    return name;
}

bool systemZoneOffset(std::string_view zone, double tUtc, double& offsetMs, std::string* letters) {
    // What the database's own arithmetic takes: 1900 to 2100, the ends' offsets
    // beyond it.
    const double secs = std::clamp(std::floor(tUtc / 1000.0), -2208988800.0, 4102444800.0);
    try {
        const auto info = std::chrono::locate_zone(zone)->get_info(
            std::chrono::sys_seconds{std::chrono::seconds{static_cast<int64_t>(secs)}});
        offsetMs = static_cast<double>(info.offset.count()) * 1000.0;
        if (letters) *letters = info.abbrev;
        return true;
    } catch (...) {
        return false;
    }
}

std::string systemDefaultZone() {
    try {
        return std::string(std::chrono::current_zone()->name());
    } catch (...) {
        return {};
    }
}

#else

namespace {

constexpr const char* kRoots[] = {"/usr/share/zoneinfo", "/usr/lib/zoneinfo", "/usr/share/lib/zoneinfo",
                                  "/etc/zoneinfo"};

// A file's footer: what goes on after its last change, a POSIX TZ string.
struct Rule {
    // The day it changes on: 'M' month/week/weekday, 'J' day 1..365 without
    // the 29th of February, 'D' day 0..365 with it.
    struct Day {
        char form = 'M';
        int month = 0, week = 0, day = 0;
        int32_t seconds = 7200;  // after that day's midnight, by the clock until then
    };
    int32_t standard = 0;  // east of UTC, in seconds
    int32_t daylight = 0;
    std::string standardName, daylightName;
    bool changes = false;
    Day start, end;
};

struct Zone {
    std::vector<int64_t> at;       // when each change was, ascending
    std::vector<int32_t> offset;   // from it on; one more, before the first, in front
    std::vector<std::string> letters;  // the same times' names
    bool hasRule = false;
    Rule rule;
};

class RuleReader {
public:
    explicit RuleReader(std::string_view text) : s_(text) {}

    bool read(Rule& out) {
        int32_t west = 0;
        if (!name(out.standardName) || !time(west)) return false;
        out.standard = -west;
        if (i_ == s_.size()) return true;
        if (!name(out.daylightName)) return false;
        out.daylight = out.standard + 3600;
        if (i_ < s_.size() && s_[i_] != ',') {
            if (!time(west)) return false;
            out.daylight = -west;
        }
        out.changes = day(out.start) && day(out.end);
        return out.changes && i_ == s_.size();
    }

private:
    bool take(char c) { return i_ < s_.size() && s_[i_] == c && (++i_, true); }
    bool name(std::string& out) {
        if (take('<')) {
            const size_t open = i_;
            while (i_ < s_.size() && s_[i_] != '>') ++i_;
            out = s_.substr(open, i_ - open);
            return take('>');
        }
        const size_t from = i_;
        while (i_ < s_.size() && ((s_[i_] >= 'A' && s_[i_] <= 'Z') || (s_[i_] >= 'a' && s_[i_] <= 'z'))) ++i_;
        out = s_.substr(from, i_ - from);
        return i_ - from >= 3;
    }
    bool number(int& out) {
        const size_t from = i_;
        out = 0;
        while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9' && i_ - from < 6) out = out * 10 + (s_[i_++] - '0');
        return i_ > from;
    }
    // [+-]hh[:mm[:ss]]
    bool time(int32_t& out) {
        const bool negative = take('-');
        if (!negative) take('+');
        int h = 0, m = 0, sec = 0;
        if (!number(h) || (take(':') && !number(m)) || (take(':') && !number(sec))) return false;
        out = h * 3600 + m * 60 + sec;
        if (negative) out = -out;
        return true;
    }
    bool day(Rule::Day& out) {
        if (!take(',')) return false;
        if (take('M')) {
            if (!number(out.month) || !take('.') || !number(out.week) || !take('.') || !number(out.day)) return false;
            if (out.month < 1 || out.month > 12 || out.week < 1 || out.week > 5 || out.day > 6) return false;
        } else {
            out.form = take('J') ? 'J' : 'D';
            if (!number(out.day)) return false;
        }
        return !take('/') || time(out.seconds);
    }

    std::string_view s_;
    size_t i_ = 0;
};

// When, in seconds since 1970 by the clocks until then, a rule's day is in `year`.
double changeOf(const Rule::Day& rule, double year) {
    const double newYear = dayFromYear(year);
    const bool leap = daysInYear(year) == 366.0;
    double day = 0;
    if (rule.form == 'M') {
        const double first = makeDay(year, rule.month - 1, 1);
        day = first + modulo(rule.day - weekDay(first * 86400000.0), 7.0) + 7.0 * (rule.week - 1);
        const double next = makeDay(year, rule.month, 1);
        while (day >= next) day -= 7.0;  // the fifth is the last there is
    } else if (rule.form == 'J') {
        day = newYear + rule.day - 1 + (leap && rule.day >= 60 ? 1 : 0);
    } else {
        day = newYear + rule.day;
    }
    return day * 86400.0 + rule.seconds;
}

bool daylightByRule(const Rule& rule, double t) {
    if (!rule.changes) return false;
    const double year = yearFromTime((t + rule.standard) * 1000.0);
    const double start = changeOf(rule.start, year) - rule.standard;
    const double end = changeOf(rule.end, year) - rule.daylight;
    return start < end ? t >= start && t < end : t >= start || t < end;
}

int64_t big(const uint8_t* p, size_t bytes) {
    uint64_t v = p[0] & 0x80 ? ~uint64_t{0} : 0;
    for (size_t i = 0; i < bytes; ++i) v = v << 8 | p[i];
    return static_cast<int64_t>(v);
}

// RFC 9636: a header and data with 32-bit times, then both again with 64-bit
// ones, which is the part read, then the footer. (A file of version 1 has only
// the first.)
std::unique_ptr<Zone> parseZone(const std::vector<uint8_t>& file) {
    struct Header {
        size_t utc, standard, leaps, times, types, chars;
    };
    constexpr size_t kHeader = 44;
    const auto header = [&](size_t at, Header& h) {
        if (file.size() < at + kHeader || std::memcmp(file.data() + at, "TZif", 4) != 0) return false;
        size_t* const fields[] = {&h.utc, &h.standard, &h.leaps, &h.times, &h.types, &h.chars};
        for (size_t i = 0; i < 6; ++i) {
            const int64_t n = big(file.data() + at + 20 + i * 4, 4);
            if (n < 0 || n > 1 << 20) return false;
            *fields[i] = static_cast<size_t>(n);
        }
        return h.types != 0;
    };
    const auto length = [](const Header& h, size_t word) {
        return h.times * (word + 1) + h.types * 6 + h.chars + h.leaps * (word + 4) + h.standard + h.utc;
    };
    Header h{};
    if (!header(0, h)) return nullptr;
    size_t at = kHeader, word = 4;
    if (file[4] >= '2') {
        const size_t second = kHeader + length(h, 4);
        if (!header(second, h)) return nullptr;
        at = second + kHeader;
        word = 8;
    }
    if (file.size() < at + length(h, word)) return nullptr;
    const uint8_t* const times = file.data() + at;
    const uint8_t* const index = times + h.times * word;
    const uint8_t* const types = index + h.times;

    auto zone = std::make_unique<Zone>();
    const auto offsetOfType = [&](size_t type) { return static_cast<int32_t>(big(types + type * 6, 4)); };
    const char* const chars = reinterpret_cast<const char*>(types) + h.types * 6;
    const auto lettersOfType = [&](size_t type) {
        const size_t from = types[type * 6 + 5];
        if (from >= h.chars) return std::string();
        return std::string(chars + from, std::find(chars + from, chars + h.chars, '\0'));
    };
    zone->offset.push_back(offsetOfType(0));
    zone->letters.push_back(lettersOfType(0));
    for (size_t i = 0; i < h.times; ++i) {
        const int64_t t = big(times + i * word, word);
        if (index[i] >= h.types || (!zone->at.empty() && t <= zone->at.back())) return nullptr;
        zone->at.push_back(t);
        zone->offset.push_back(offsetOfType(index[i]));
        zone->letters.push_back(lettersOfType(index[i]));
    }
    if (word == 8) {
        const char* const footer = reinterpret_cast<const char*>(file.data()) + at + length(h, word);
        const char* const end = reinterpret_cast<const char*>(file.data()) + file.size();
        if (footer < end && *footer == '\n') {
            const char* const close = std::find(footer + 1, end, '\n');
            if (close != footer + 1 && close != end) {
                zone->hasRule = RuleReader(std::string_view(footer + 1, static_cast<size_t>(close - footer - 1))).read(zone->rule);
            }
        }
    }
    return zone;
}

std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The entry of a directory called `name`, whatever its case.
bool findEntry(const std::string& dir, std::string_view name, std::string& found) {
    DIR* const d = opendir(dir.c_str());
    if (!d) return false;
    bool any = false;
    while (const dirent* e = readdir(d)) {
        if (!sameName(e->d_name, name)) continue;
        any = true;
        found = e->d_name;
        if (found == name) break;
    }
    closedir(d);
    return any;
}

// Zones as they are asked for, for the process: null for a name there is none
// of. Every thread that shows a date reads them.
struct Zones {
    std::mutex mutex;
    std::map<std::string, std::unique_ptr<Zone>, std::less<>> read;
    std::map<std::string, std::string, std::less<>> names;  // lowercase -> the database's; "" for none
};

Zones& zones() {
    static auto* const z = new Zones();
    return *z;
}

const Zone* zoneOf(std::string_view name) {
    Zones& z = zones();
    std::lock_guard<std::mutex> lock(z.mutex);
    if (const auto it = z.read.find(name); it != z.read.end()) return it->second.get();
    std::unique_ptr<Zone> zone;
    for (const char* root : kRoots) {
        zone = parseZone(readFile(std::string(root) + "/" + std::string(name)));
        if (zone) break;
    }
    return z.read.emplace(std::string(name), std::move(zone)).first->second.get();
}

// The name in a path into a zoneinfo directory ("/usr/share/zoneinfo/Asia/Tokyo").
std::string nameInPath(std::string_view path) {
    const auto at = path.rfind("zoneinfo/");
    return at == std::string_view::npos ? std::string() : std::string(path.substr(at + 9));
}

}  // namespace

bool systemZoneName(std::string_view input, std::string& name) {
    std::string key(input);
    for (char& c : key) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        // Names only: no path out of the database's directory.
        if (c == '.' || c == '\\' || c == '\0') return false;
    }
    if (key.empty() || key.front() == '/' || key.back() == '/' || key.find("//") != std::string::npos) return false;
    // Copies of the whole database, and what are no zones of it.
    for (const char* other : {"posix/", "right/", "localtime", "posixrules"}) {
        if (key.starts_with(other)) return false;
    }
    {
        Zones& z = zones();
        std::lock_guard<std::mutex> lock(z.mutex);
        if (const auto it = z.names.find(key); it != z.names.end()) {
            name = it->second;
            return !name.empty();
        }
    }
    std::string found;
    for (const char* root : kRoots) {
        std::string dir = root, whole;
        std::string_view rest = input;
        bool ok = true;
        while (ok && !rest.empty()) {
            const auto slash = rest.find('/');
            std::string entry;
            ok = findEntry(dir, rest.substr(0, slash), entry);
            dir += "/" + entry;
            whole += (whole.empty() ? "" : "/") + entry;
            rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
        }
        if (ok && zoneOf(whole)) {
            found = whole;
            break;
        }
    }
    Zones& z = zones();
    std::lock_guard<std::mutex> lock(z.mutex);
    // (A bound, for a program that asks for names it makes up.)
    if (!found.empty() || z.names.size() < 4096) z.names.emplace(std::move(key), found);
    name = found;
    return !found.empty();
}

bool systemZoneOffset(std::string_view name, double tUtc, double& offsetMs, std::string* letters) {
    const Zone* const zone = zoneOf(name);
    if (!zone) return false;
    const double t = std::floor(tUtc / 1000.0);
    int32_t offset = 0;
    if (zone->hasRule && (zone->at.empty() || t >= static_cast<double>(zone->at.back()))) {
        const bool daylight = daylightByRule(zone->rule, t);
        offset = daylight ? zone->rule.daylight : zone->rule.standard;
        if (letters) *letters = daylight ? zone->rule.daylightName : zone->rule.standardName;
    } else {
        const auto it = std::upper_bound(zone->at.begin(), zone->at.end(), static_cast<int64_t>(t));
        const auto i = static_cast<size_t>(it - zone->at.begin());
        offset = zone->offset[i];
        if (letters) *letters = zone->letters[i];
    }
    offsetMs = offset * 1000.0;
    return true;
}

std::string systemDefaultZone() {
    std::string name;
    if (const char* tz = std::getenv("TZ"); tz && *tz) {
        std::string_view text = tz[0] == ':' ? tz + 1 : tz;
        const std::string inPath = nameInPath(text);
        if (systemZoneName(inPath.empty() ? text : std::string_view(inPath), name)) return name;
    }
    char link[1024];
    const ssize_t n = readlink("/etc/localtime", link, sizeof link);
    if (n > 0 && systemZoneName(nameInPath(std::string_view(link, static_cast<size_t>(n))), name)) return name;
    std::ifstream in("/etc/timezone");
    std::string line;
    if (std::getline(in, line) && systemZoneName(line, name)) return name;
    return {};
}

std::string systemZoneTarget(const std::string& name) {
    // The database's text, whose lines "L <target> <link>" are its links.
    static const std::unordered_map<std::string, std::string> kLinks = [] {
        std::unordered_map<std::string, std::string> links;
        for (const char* root : kRoots) {
            std::ifstream in(std::string(root) + "/tzdata.zi");
            for (std::string line; std::getline(in, line);) {
                if (!line.starts_with("L ")) continue;
                std::istringstream words(line.substr(2));
                std::string target, link;
                if (words >> target >> link) links.emplace(link, target);
            }
            if (!links.empty()) break;
        }
        return links;
    }();
    const auto it = kLinks.find(name);
    return it == kLinks.end() ? name : it->second;
}

#endif

}  // namespace bronze::runtime::datetime

#include "parse/jsx_text.h"

#include <algorithm>
#include <cstdint>
#include <iterator>

#include "parse/source_options.h"

namespace bronze {

namespace {

struct Entity {
    std::string_view name;
    uint32_t codePoint;
};

// The HTML 4 entities, which is the set the reference transforms accept.
// Sorted by name in byte order for the binary search below.
constexpr Entity kEntities[] = {
    {"AElig", 0xC6},     {"Aacute", 0xC1},    {"Acirc", 0xC2},     {"Agrave", 0xC0},
    {"Alpha", 0x391},    {"Aring", 0xC5},     {"Atilde", 0xC3},    {"Auml", 0xC4},
    {"Beta", 0x392},     {"Ccedil", 0xC7},    {"Chi", 0x3A7},      {"Dagger", 0x2021},
    {"Delta", 0x394},    {"ETH", 0xD0},       {"Eacute", 0xC9},    {"Ecirc", 0xCA},
    {"Egrave", 0xC8},    {"Epsilon", 0x395},  {"Eta", 0x397},      {"Euml", 0xCB},
    {"Gamma", 0x393},    {"Iacute", 0xCD},    {"Icirc", 0xCE},     {"Igrave", 0xCC},
    {"Iota", 0x399},     {"Iuml", 0xCF},      {"Kappa", 0x39A},    {"Lambda", 0x39B},
    {"Mu", 0x39C},       {"Ntilde", 0xD1},    {"Nu", 0x39D},       {"OElig", 0x152},
    {"Oacute", 0xD3},    {"Ocirc", 0xD4},     {"Ograve", 0xD2},    {"Omega", 0x3A9},
    {"Omicron", 0x39F},  {"Oslash", 0xD8},    {"Otilde", 0xD5},    {"Ouml", 0xD6},
    {"Phi", 0x3A6},      {"Pi", 0x3A0},       {"Prime", 0x2033},   {"Psi", 0x3A8},
    {"Rho", 0x3A1},      {"Scaron", 0x160},   {"Sigma", 0x3A3},    {"THORN", 0xDE},
    {"Tau", 0x3A4},      {"Theta", 0x398},    {"Uacute", 0xDA},    {"Ucirc", 0xDB},
    {"Ugrave", 0xD9},    {"Upsilon", 0x3A5},  {"Uuml", 0xDC},      {"Xi", 0x39E},
    {"Yacute", 0xDD},    {"Yuml", 0x178},     {"Zeta", 0x396},     {"aacute", 0xE1},
    {"acirc", 0xE2},     {"acute", 0xB4},     {"aelig", 0xE6},     {"agrave", 0xE0},
    {"alefsym", 0x2135}, {"alpha", 0x3B1},    {"amp", 0x26},       {"and", 0x2227},
    {"ang", 0x2220},     {"apos", 0x27},      {"aring", 0xE5},     {"asymp", 0x2248},
    {"atilde", 0xE3},    {"auml", 0xE4},      {"bdquo", 0x201E},   {"beta", 0x3B2},
    {"brvbar", 0xA6},    {"bull", 0x2022},    {"cap", 0x2229},     {"ccedil", 0xE7},
    {"cedil", 0xB8},     {"cent", 0xA2},      {"chi", 0x3C7},      {"circ", 0x2C6},
    {"clubs", 0x2663},   {"cong", 0x2245},    {"copy", 0xA9},      {"crarr", 0x21B5},
    {"cup", 0x222A},     {"curren", 0xA4},    {"dArr", 0x21D3},    {"dagger", 0x2020},
    {"darr", 0x2193},    {"deg", 0xB0},       {"delta", 0x3B4},    {"diams", 0x2666},
    {"divide", 0xF7},    {"eacute", 0xE9},    {"ecirc", 0xEA},     {"egrave", 0xE8},
    {"empty", 0x2205},   {"emsp", 0x2003},    {"ensp", 0x2002},    {"epsilon", 0x3B5},
    {"equiv", 0x2261},   {"eta", 0x3B7},      {"eth", 0xF0},       {"euml", 0xEB},
    {"euro", 0x20AC},    {"exist", 0x2203},   {"fnof", 0x192},     {"forall", 0x2200},
    {"frac12", 0xBD},    {"frac14", 0xBC},    {"frac34", 0xBE},    {"frasl", 0x2044},
    {"gamma", 0x3B3},    {"ge", 0x2265},      {"gt", 0x3E},        {"hArr", 0x21D4},
    {"harr", 0x2194},    {"hearts", 0x2665},  {"hellip", 0x2026},  {"iacute", 0xED},
    {"icirc", 0xEE},     {"iexcl", 0xA1},     {"igrave", 0xEC},    {"image", 0x2111},
    {"infin", 0x221E},   {"int", 0x222B},     {"iota", 0x3B9},     {"iquest", 0xBF},
    {"isin", 0x2208},    {"iuml", 0xEF},      {"kappa", 0x3BA},    {"lArr", 0x21D0},
    {"lambda", 0x3BB},   {"lang", 0x2329},    {"laquo", 0xAB},     {"larr", 0x2190},
    {"lceil", 0x2308},   {"ldquo", 0x201C},   {"le", 0x2264},      {"lfloor", 0x230A},
    {"lowast", 0x2217},  {"loz", 0x25CA},     {"lrm", 0x200E},     {"lsaquo", 0x2039},
    {"lsquo", 0x2018},   {"lt", 0x3C},        {"macr", 0xAF},      {"mdash", 0x2014},
    {"micro", 0xB5},     {"middot", 0xB7},    {"minus", 0x2212},   {"mu", 0x3BC},
    {"nabla", 0x2207},   {"nbsp", 0xA0},      {"ndash", 0x2013},   {"ne", 0x2260},
    {"ni", 0x220B},      {"not", 0xAC},       {"notin", 0x2209},   {"nsub", 0x2284},
    {"ntilde", 0xF1},    {"nu", 0x3BD},       {"oacute", 0xF3},    {"ocirc", 0xF4},
    {"oelig", 0x153},    {"ograve", 0xF2},    {"oline", 0x203E},   {"omega", 0x3C9},
    {"omicron", 0x3BF},  {"oplus", 0x2295},   {"or", 0x2228},      {"ordf", 0xAA},
    {"ordm", 0xBA},      {"oslash", 0xF8},    {"otilde", 0xF5},    {"otimes", 0x2297},
    {"ouml", 0xF6},      {"para", 0xB6},      {"part", 0x2202},    {"permil", 0x2030},
    {"perp", 0x22A5},    {"phi", 0x3C6},      {"pi", 0x3C0},       {"piv", 0x3D6},
    {"plusmn", 0xB1},    {"pound", 0xA3},     {"prime", 0x2032},   {"prod", 0x220F},
    {"prop", 0x221D},    {"psi", 0x3C8},      {"quot", 0x22},      {"rArr", 0x21D2},
    {"radic", 0x221A},   {"rang", 0x232A},    {"raquo", 0xBB},     {"rarr", 0x2192},
    {"rceil", 0x2309},   {"rdquo", 0x201D},   {"real", 0x211C},    {"reg", 0xAE},
    {"rfloor", 0x230B},  {"rho", 0x3C1},      {"rlm", 0x200F},     {"rsaquo", 0x203A},
    {"rsquo", 0x2019},   {"sbquo", 0x201A},   {"scaron", 0x161},   {"sdot", 0x22C5},
    {"sect", 0xA7},      {"shy", 0xAD},       {"sigma", 0x3C3},    {"sigmaf", 0x3C2},
    {"sim", 0x223C},     {"spades", 0x2660},  {"sub", 0x2282},     {"sube", 0x2286},
    {"sum", 0x2211},     {"sup", 0x2283},     {"sup1", 0xB9},      {"sup2", 0xB2},
    {"sup3", 0xB3},      {"supe", 0x2287},    {"szlig", 0xDF},     {"tau", 0x3C4},
    {"there4", 0x2234},  {"theta", 0x3B8},    {"thetasym", 0x3D1}, {"thinsp", 0x2009},
    {"thorn", 0xFE},     {"tilde", 0x2DC},    {"times", 0xD7},     {"trade", 0x2122},
    {"uArr", 0x21D1},    {"uacute", 0xFA},    {"uarr", 0x2191},    {"ucirc", 0xFB},
    {"ugrave", 0xF9},    {"uml", 0xA8},       {"upsih", 0x3D2},    {"upsilon", 0x3C5},
    {"uuml", 0xFC},      {"weierp", 0x2118},  {"xi", 0x3BE},       {"yacute", 0xFD},
    {"yen", 0xA5},       {"yuml", 0xFF},      {"zeta", 0x3B6},     {"zwj", 0x200D},
    {"zwnj", 0x200C},
};

static_assert(std::is_sorted(std::begin(kEntities), std::end(kEntities),
                             [](const Entity& a, const Entity& b) { return a.name < b.name; }));

void appendCodePoint(std::string& out, uint32_t cp) {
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

// The code point a reference's body names (`amp`, `#38`, `#x26`), or false.
bool entityCodePoint(std::string_view body, uint32_t& out) {
    if (body.size() > 1 && body[0] == '#') {
        const bool hex = body[1] == 'x' || body[1] == 'X';
        const std::string_view digits = body.substr(hex ? 2 : 1);
        if (digits.empty()) return false;
        uint32_t value = 0;
        for (const char c : digits) {
            uint32_t digit = 0;
            if (c >= '0' && c <= '9') digit = static_cast<uint32_t>(c - '0');
            else if (hex && c >= 'a' && c <= 'f') digit = static_cast<uint32_t>(c - 'a') + 10;
            else if (hex && c >= 'A' && c <= 'F') digit = static_cast<uint32_t>(c - 'A') + 10;
            else return false;
            value = value * (hex ? 16 : 10) + digit;
            if (value > 0x10FFFF) return false;
        }
        out = value;
        return true;
    }
    const auto* end = std::end(kEntities);
    const auto* it = std::lower_bound(
        std::begin(kEntities), end, body,
        [](const Entity& e, std::string_view name) { return e.name < name; });
    if (it == end || it->name != body) return false;
    out = it->codePoint;
    return true;
}

bool isLineSpace(char c) { return c == ' ' || c == '\t'; }

bool startsWith(std::string_view text, std::string_view prefix) {
    return text.substr(0, prefix.size()) == prefix;
}

// The word after `tag` in a comment, or empty. `@jsx` must not match the
// front of `@jsxRuntime`, so a space has to follow the tag.
std::string_view pragmaValue(std::string_view comment, std::string_view tag) {
    for (size_t at = comment.find(tag); at != std::string_view::npos;
         at = comment.find(tag, at + 1)) {
        size_t begin = at + tag.size();
        if (begin >= comment.size() || !isLineSpace(comment[begin])) continue;
        while (begin < comment.size() && isLineSpace(comment[begin])) ++begin;
        size_t end = begin;
        while (end < comment.size() && !isLineSpace(comment[end]) && comment[end] != '\n' &&
               comment[end] != '\r' && comment[end] != '*') {
            ++end;
        }
        return comment.substr(begin, end - begin);
    }
    return {};
}

}  // namespace

std::string decodeJsxEntities(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '&') {
            const size_t semi = raw.find(';', i + 1);
            uint32_t cp = 0;
            if (semi != std::string_view::npos && semi - i <= 12 &&
                entityCodePoint(raw.substr(i + 1, semi - i - 1), cp)) {
                appendCodePoint(out, cp);
                i = semi;
                continue;
            }
        }
        out += raw[i];
    }
    return out;
}

std::string cleanJsxText(std::string_view raw) {
    std::string out;
    bool any = false;
    size_t begin = 0;
    for (;;) {
        const size_t newline = raw.find_first_of("\r\n", begin);
        const bool last = newline == std::string_view::npos;
        std::string_view line = raw.substr(begin, last ? raw.size() - begin : newline - begin);
        if (begin != 0) {
            while (!line.empty() && isLineSpace(line.front())) line.remove_prefix(1);
        }
        if (!last) {
            while (!line.empty() && isLineSpace(line.back())) line.remove_suffix(1);
        }
        if (!line.empty()) {
            if (any) out += ' ';
            // Resolved after trimming, so that `&#32;` keeps a space.
            out += decodeJsxEntities(line);
            any = true;
        }
        if (last) return out;
        begin = newline + 1;
    }
}

std::string cleanJsxAttribute(std::string_view raw) {
    std::string joined;
    joined.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '\n' && raw[i] != '\r') {
            joined += raw[i];
            continue;
        }
        joined += ' ';
        while (i + 1 < raw.size() &&
               (isLineSpace(raw[i + 1]) || raw[i + 1] == '\n' || raw[i + 1] == '\r')) {
            ++i;
        }
    }
    return decodeJsxEntities(joined);
}

bool isJsxPath(std::string_view path) {
    const auto endsWith = [&](std::string_view suffix) {
        return path.size() >= suffix.size() &&
               path.substr(path.size() - suffix.size()) == suffix;
    };
    return endsWith(".jsx") || endsWith(".tsx");
}

void applyJsxPragmas(std::string_view source, JsxOptions& options) {
    size_t at = startsWith(source, "\xEF\xBB\xBF") ? 3 : 0;
    if (startsWith(source.substr(at), "#!")) {
        at = std::min(source.find('\n', at), source.size());
    }
    bool runtimeNamed = false;
    for (;;) {
        while (at < source.size() &&
               (isLineSpace(source[at]) || source[at] == '\n' || source[at] == '\r')) {
            ++at;
        }
        const std::string_view rest = source.substr(at);
        size_t end = 0;
        if (startsWith(rest, "//")) {
            end = std::min(rest.find('\n'), rest.size());
        } else if (startsWith(rest, "/*")) {
            const size_t close = rest.find("*/", 2);
            if (close == std::string_view::npos) return;
            end = close + 2;
        } else {
            return;
        }
        const std::string_view comment = rest.substr(0, end);
        at += end;
        if (const auto runtime = pragmaValue(comment, "@jsxRuntime"); !runtime.empty()) {
            options.classic = runtime == "classic";
            runtimeNamed = true;
        }
        if (const auto from = pragmaValue(comment, "@jsxImportSource"); !from.empty()) {
            options.importSource = std::string(from);
            if (!runtimeNamed) options.classic = false;
        }
        // A factory means nothing to the automatic runtime, so naming one
        // chooses the classic, unless the file has named its runtime.
        if (const auto factory = pragmaValue(comment, "@jsx"); !factory.empty()) {
            options.factory = std::string(factory);
            if (!runtimeNamed) options.classic = true;
        }
        if (const auto fragment = pragmaValue(comment, "@jsxFrag"); !fragment.empty()) {
            options.fragmentFactory = std::string(fragment);
        }
    }
}

}  // namespace bronze

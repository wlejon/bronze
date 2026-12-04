#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "abi/bronze_abi.h"
#include "regex/regex.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandUrlPattern = 9007199254740965.0;

namespace UpSlot {
enum : uint32_t { Brand = 0, DataId = 1, kCount = 2 };
}

enum CompIdx : size_t {
    kProtocol = 0,
    kUsername = 1,
    kPassword = 2,
    kHostname = 3,
    kPort = 4,
    kPathname = 5,
    kSearch = 6,
    kHash = 7,
    kCompCount = 8,
};

constexpr const char* kCompNames[kCompCount] = {
    "protocol", "username", "password", "hostname", "port", "pathname", "search", "hash",
};

struct CompiledComp {
    std::string patternStr;
    regex::PatternPtr re;
    std::vector<std::string> groupNames;  // 1-to-1 with capture groups 1..N
    bool hasRegExpGroups = false;
};

struct UrlPatternData {
    CompiledComp comps[kCompCount];
    bool hasRegExpGroups = false;
};

thread_local std::vector<std::shared_ptr<UrlPatternData>> t_urlPatterns;

bool isUrlPattern(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == UpSlot::kCount &&
           o->internalSlot(UpSlot::Brand).rawBits() == Value::fromDouble(kBrandUrlPattern).rawBits();
}

const UrlPatternData* getPatternData(Value v) noexcept {
    if (!isUrlPattern(v)) return nullptr;
    const uint32_t id = static_cast<uint32_t>(
        v.asObject<ObjectHeader>()->internalSlot(UpSlot::DataId).asNumber());
    if (id == 0 || id > t_urlPatterns.size()) return nullptr;
    return t_urlPatterns[id - 1].get();
}

std::string toStdStr(Value v) {
    Rooted<Value> s{rtValueToString(v)};
    return rtUtf8Chars(s.get().asString<StringHeader>());
}

std::u16string utf8ToU16(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char16_t>(c));
    return out;
}

std::string u16SliceToUtf8(const std::u16string& s, int64_t start, int64_t end) {
    if (start < 0 || end < start || static_cast<size_t>(end) > s.size()) return {};
    std::string out;
    out.reserve(static_cast<size_t>(end - start));
    for (int64_t i = start; i < end; ++i) {
        const uint16_t u = static_cast<uint16_t>(s[static_cast<size_t>(i)]);
        if (u < 0x80u) {
            out.push_back(static_cast<char>(u));
        } else if (u < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (u >> 6)));
            out.push_back(static_cast<char>(0x80u | (u & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xE0u | (u >> 12)));
            out.push_back(static_cast<char>(0x80u | ((u >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (u & 0x3Fu)));
        }
    }
    return out;
}

std::string toLowerAscii(std::string_view in) {
    std::string out(in);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool isSpecialScheme(std::string_view s) {
    return s == "http" || s == "https" || s == "ws" || s == "wss" || s == "ftp" || s == "file";
}

std::string defaultPortFor(std::string_view scheme) {
    if (scheme == "http" || scheme == "ws") return "80";
    if (scheme == "https" || scheme == "wss") return "443";
    if (scheme == "ftp") return "21";
    return "";
}

bool isIdentStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}
bool isIdentPart(char c) { return isIdentStart(c) || (c >= '0' && c <= '9'); }

void appendRegexEscaped(std::string& out, char c) {
    switch (c) {
        case '.': case '+': case '*': case '?': case '^': case '$':
        case '(': case ')': case '[': case ']': case '{': case '}':
        case '|': case '\\': case '/':
            out.push_back('\\');
            break;
        default:
            break;
    }
    out.push_back(c);
}

// Compiles a WHATWG URLPattern component string into an anchored regex.
bool compileComponent(CompIdx kind, std::string_view rawPat, bool ignoreCase,
                      CompiledComp& out, std::string& errOut) {
    out.patternStr = std::string(rawPat);
    out.groupNames.clear();
    out.hasRegExpGroups = false;

    const char delim = (kind == kPathname) ? '/' : (kind == kHostname ? '.' : '\0');
    const std::string segWild = (delim == '/') ? "[^/]+?" : (delim == '.' ? "[^.]+?" : ".+?");

    std::string rx = "^";
    std::unordered_set<std::string> seenNames;
    uint32_t anonIdx = 0;

    auto nextAnonName = [&]() -> std::string {
        while (true) {
            std::string nm = std::to_string(anonIdx++);
            if (!seenNames.count(nm)) return nm;
        }
    };

    size_t i = 0;
    const size_t n = rawPat.size();
    auto parseModifier = [&](size_t& pos) -> char {
        if (pos < n && (rawPat[pos] == '?' || rawPat[pos] == '+' || rawPat[pos] == '*')) {
            return rawPat[pos++];
        }
        return '\0';
    };

    auto parseParenRegex = [&](size_t& pos, std::string& body) -> bool {
        if (pos >= n || rawPat[pos] != '(') return false;
        ++pos;
        int depth = 1;
        while (pos < n && depth > 0) {
            const char c = rawPat[pos++];
            if (c == '\\' && pos < n) {
                body.push_back(c);
                body.push_back(rawPat[pos++]);
            } else if (c == '(') {
                ++depth;
                body.push_back(c);
            } else if (c == ')') {
                --depth;
                if (depth > 0) body.push_back(c);
            } else {
                body.push_back(c);
            }
        }
        if (depth != 0) {
            errOut = "Unterminated regexp group in URLPattern";
            return false;
        }
        return true;
    };

    // Recursively emits pattern items until `stopChar` ('\0' or '}').
    auto compileSeq = [&](auto& self, size_t& pos, char stopChar, std::string& dst) -> bool {
        while (pos < n && rawPat[pos] != stopChar) {
            const char c = rawPat[pos];
            if (c == '\\') {
                if (pos + 1 >= n) {
                    errOut = "Trailing backslash in URLPattern";
                    return false;
                }
                appendRegexEscaped(dst, rawPat[pos + 1]);
                pos += 2;
                continue;
            }
            if (c == '{') {
                ++pos;
                std::string inner;
                if (!self(self, pos, '}', inner)) return false;
                if (pos >= n || rawPat[pos] != '}') {
                    errOut = "Unterminated '{' group in URLPattern";
                    return false;
                }
                ++pos;
                const char mod = parseModifier(pos);
                dst += "(?:";
                dst += inner;
                dst.push_back(')');
                if (mod) dst.push_back(mod);
                continue;
            }
            if (c == '}') {
                errOut = "Unexpected '}' in URLPattern";
                return false;
            }
            if (c == '*') {
                ++pos;
                const char mod = parseModifier(pos);
                const std::string gname = nextAnonName();
                seenNames.insert(gname);
                out.groupNames.push_back(gname);
                if (mod == '?') {
                    dst += "(?:(.*))?";
                } else {
                    dst += "(.*)";
                }
                continue;
            }
            if (c == ':') {
                ++pos;
                const size_t start = pos;
                if (pos >= n || !isIdentStart(rawPat[pos])) {
                    errOut = "Invalid group name after ':' in URLPattern";
                    return false;
                }
                while (pos < n && isIdentPart(rawPat[pos])) ++pos;
                const std::string gname(rawPat.substr(start, pos - start));
                if (!seenNames.insert(gname).second) {
                    errOut = "Duplicate group name '" + gname + "' in URLPattern";
                    return false;
                }
                std::string body;
                if (pos < n && rawPat[pos] == '(') {
                    if (!parseParenRegex(pos, body)) return false;
                    out.hasRegExpGroups = true;
                } else {
                    body = segWild;
                }
                const char mod = parseModifier(pos);
                out.groupNames.push_back(gname);

                // Check if preceded by a literal delimiter inside the same sequence
                // (e.g. `/:id?` or `/:id*` makes the leading `/` optional with the group).
                const bool hasLeadDelim =
                    (delim != '\0' && (mod == '?' || mod == '*') && !dst.empty() &&
                     ((delim == '/' && dst.size() >= 2 && dst[dst.size() - 2] == '\\' && dst.back() == '/') ||
                      (delim == '.' && dst.size() >= 2 && dst[dst.size() - 2] == '\\' && dst.back() == '.')));
                if (hasLeadDelim) {
                    dst.resize(dst.size() - 2);
                    const std::string escDelim = (delim == '/') ? "\\/" : "\\.";
                    if (mod == '?') {
                        dst += "(?:" + escDelim + "(" + body + "))?";
                    } else {
                        dst += "(?:" + escDelim + "((?:" + body + ")(?:" + escDelim + "(?:" + body + "))*))?";
                    }
                } else if (mod == '?') {
                    dst += "(?:(" + body + "))?";
                } else if (mod == '+') {
                    const std::string escDelim = (delim == '/') ? "\\/" : (delim == '.' ? "\\." : "");
                    dst += "((?:" + body + ")(?:" + escDelim + "(?:" + body + "))*)";
                } else if (mod == '*') {
                    const std::string escDelim = (delim == '/') ? "\\/" : (delim == '.' ? "\\." : "");
                    dst += "(?:((?:" + body + ")(?:" + escDelim + "(?:" + body + "))*))?";
                } else {
                    dst += "(" + body + ")";
                }
                continue;
            }
            if (c == '(') {
                std::string body;
                if (!parseParenRegex(pos, body)) return false;
                const char mod = parseModifier(pos);
                const std::string gname = nextAnonName();
                seenNames.insert(gname);
                out.groupNames.push_back(gname);
                out.hasRegExpGroups = true;
                if (mod == '?') {
                    dst += "(?:(" + body + "))?";
                } else if (mod == '+' || mod == '*') {
                    dst += "(?:(" + body + "))" + std::string(1, mod);
                } else {
                    dst += "(" + body + ")";
                }
                continue;
            }
            appendRegexEscaped(dst, c);
            ++pos;
        }
        return true;
    };

    if (!compileSeq(compileSeq, i, '\0', rx)) return false;
    rx.push_back('$');

    regex::Flags flags;
    flags.ignoreCase = ignoreCase || (kind == kProtocol) || (kind == kHostname);
    flags.unicode = true;
    std::string rxErr;
    out.re = regex::compile(utf8ToU16(rx), flags, rxErr);
    if (!out.re) {
        errOut = "Invalid URLPattern component regex: " + rxErr;
        return false;
    }
    return true;
}

struct CompValues {
    std::string val[kCompCount];
    bool has[kCompCount] = {};
};

// Parse a concrete URL string (with optional baseURL) via Bronze's own `URL`
// constructor so percent-encoding, IPv6, special schemes, and default ports match.
bool parseConcreteUrl(Rooted<Value>& inputStr, Rooted<Value>& baseStr, bool hasBase,
                      CompValues& out) {
    RootedBlock uargs(hasBase ? 2 : 1);
    uargs.set(0, inputStr.get());
    if (hasBase) uargs.set(1, baseStr.get());
    Value urlVal = Value::fromUndefined();
    try {
        urlVal = Value(bronze_construct(webBuiltins().urlCtor.rawBits(), hasBase ? 2 : 1, uargs.data()));
    } catch (...) {
        return false;
    }
    if (!urlVal.isObject()) return false;
    Rooted<Value> u{urlVal};
    auto readProp = [&](const char* name) -> std::string {
        Rooted<Value> k{rtMakeString(name)};
        Rooted<Value> v{Value(bronze_elem_get(u.get().rawBits(), k.get().rawBits()))};
        return v.get().isString() ? rtUtf8Chars(v.get().asString<StringHeader>()) : std::string();
    };
    out.val[kProtocol] = readProp("protocol");
    if (!out.val[kProtocol].empty() && out.val[kProtocol].back() == ':') out.val[kProtocol].pop_back();
    out.val[kUsername] = readProp("username");
    out.val[kPassword] = readProp("password");
    out.val[kHostname] = readProp("hostname");
    out.val[kPort] = readProp("port");
    out.val[kPathname] = readProp("pathname");
    out.val[kSearch] = readProp("search");
    if (!out.val[kSearch].empty() && out.val[kSearch].front() == '?') out.val[kSearch].erase(0, 1);
    out.val[kHash] = readProp("hash");
    if (!out.val[kHash].empty() && out.val[kHash].front() == '#') out.val[kHash].erase(0, 1);
    for (size_t i = 0; i < kCompCount; ++i) out.has[i] = true;
    return true;
}

// Parse a URLPattern constructor string into component pattern strings,
// respecting `{...}`, `(...)`, and `\x` escapes.
void parsePatternString(std::string_view s, CompValues& out) {
    size_t pos = 0;
    const size_t n = s.size();

    auto skipBalanced = [&](size_t& p, char open, char close) {
        int depth = 1;
        ++p;
        while (p < n && depth > 0) {
            if (s[p] == '\\' && p + 1 < n) { p += 2; continue; }
            if (s[p] == open) ++depth;
            else if (s[p] == close) --depth;
            ++p;
        }
    };

    // Detect protocol prefix: `<proto>:` where `<proto>` has no `/`, `?`, `#`, `@` before `:`.
    // Guard against `:name` at position 0 (which is a relative pathname group!).
    size_t protoColon = std::string_view::npos;
    if (n > 0 && s[0] != '/' && s[0] != '?' && s[0] != '#' && s[0] != ':') {
        size_t p = 0;
        while (p < n) {
            if (s[p] == '\\' && p + 1 < n) { p += 2; continue; }
            if (s[p] == '(') { skipBalanced(p, '(', ')'); continue; }
            if (s[p] == '{') { skipBalanced(p, '{', '}'); continue; }
            if (s[p] == ':') { protoColon = p; break; }
            if (s[p] == '/' || s[p] == '?' || s[p] == '#' || s[p] == '@') break;
            ++p;
        }
    }
    if (protoColon != std::string_view::npos) {
        out.val[kProtocol] = std::string(s.substr(0, protoColon));
        out.has[kProtocol] = true;
        pos = protoColon + 1;
    }

    // Authority (`//...`)
    if (pos + 1 < n && s[pos] == '/' && s[pos + 1] == '/') {
        pos += 2;
        const size_t authStart = pos;
        size_t atPos = std::string_view::npos;
        while (pos < n) {
            if (s[pos] == '\\' && pos + 1 < n) { pos += 2; continue; }
            if (s[pos] == '(') { skipBalanced(pos, '(', ')'); continue; }
            if (s[pos] == '{') { skipBalanced(pos, '{', '}'); continue; }
            if (s[pos] == '[') { skipBalanced(pos, '[', ']'); continue; }
            if (s[pos] == '/' || s[pos] == '?' || s[pos] == '#') break;
            if (s[pos] == '@') atPos = pos;
            ++pos;
        }
        size_t hostStart = authStart;
        if (atPos != std::string_view::npos) {
            const std::string_view userinfo = s.substr(authStart, atPos - authStart);
            const size_t upColon = userinfo.find(':');
            if (upColon != std::string_view::npos) {
                out.val[kUsername] = std::string(userinfo.substr(0, upColon));
                out.val[kPassword] = std::string(userinfo.substr(upColon + 1));
                out.has[kUsername] = true;
                out.has[kPassword] = true;
            } else {
                out.val[kUsername] = std::string(userinfo);
                out.has[kUsername] = true;
            }
            hostStart = atPos + 1;
        }
        // Split hostname and optional `:port` (watch out for `:name` in host vs port:
        // scan outside balanced groups and `[ipv6]` for `:` followed by digits or wildcard/group).
        const std::string_view hostPort = s.substr(hostStart, pos - hostStart);
        size_t portColon = std::string_view::npos;
        for (size_t hp = 0; hp < hostPort.size(); ) {
            if (hostPort[hp] == '\\' && hp + 1 < hostPort.size()) { hp += 2; continue; }
            if (hostPort[hp] == '(') {
                int d = 1; ++hp;
                while (hp < hostPort.size() && d > 0) {
                    if (hostPort[hp] == '\\' && hp + 1 < hostPort.size()) { hp += 2; continue; }
                    if (hostPort[hp] == '(') ++d; else if (hostPort[hp] == ')') --d;
                    ++hp;
                }
                continue;
            }
            if (hostPort[hp] == '{') {
                int d = 1; ++hp;
                while (hp < hostPort.size() && d > 0) {
                    if (hostPort[hp] == '\\' && hp + 1 < hostPort.size()) { hp += 2; continue; }
                    if (hostPort[hp] == '{') ++d; else if (hostPort[hp] == '}') --d;
                    ++hp;
                }
                continue;
            }
            if (hostPort[hp] == '[') {
                while (hp < hostPort.size() && hostPort[hp] != ']') ++hp;
                if (hp < hostPort.size()) ++hp;
                continue;
            }
            if (hostPort[hp] == ':' && hp > 0 && hostPort[hp - 1] != '.') {
                portColon = hp;
                break;
            }
            ++hp;
        }
        if (portColon != std::string_view::npos) {
            out.val[kHostname] = std::string(hostPort.substr(0, portColon));
            out.val[kPort] = std::string(hostPort.substr(portColon + 1));
            out.has[kHostname] = true;
            out.has[kPort] = true;
        } else {
            out.val[kHostname] = std::string(hostPort);
            out.has[kHostname] = true;
        }
    }

    // Pathname (up to `?` or `#`, respecting escapes/groups; note `?` right after group/name/wildcard is a modifier!).
    const size_t pathStart = pos;
    size_t queryPos = std::string_view::npos;
    size_t hashPos = std::string_view::npos;
    while (pos < n) {
        if (s[pos] == '\\' && pos + 1 < n) { pos += 2; continue; }
        if (s[pos] == '(') {
            skipBalanced(pos, '(', ')');
            if (pos < n && (s[pos] == '?' || s[pos] == '+' || s[pos] == '*')) ++pos;
            continue;
        }
        if (s[pos] == '{') {
            skipBalanced(pos, '{', '}');
            if (pos < n && (s[pos] == '?' || s[pos] == '+' || s[pos] == '*')) ++pos;
            continue;
        }
        if (s[pos] == ':' && pos + 1 < n && isIdentStart(s[pos + 1])) {
            ++pos;
            while (pos < n && isIdentPart(s[pos])) ++pos;
            if (pos < n && s[pos] == '(') skipBalanced(pos, '(', ')');
            if (pos < n && (s[pos] == '?' || s[pos] == '+' || s[pos] == '*')) ++pos;
            continue;
        }
        if (s[pos] == '?') { queryPos = pos; break; }
        if (s[pos] == '#') { hashPos = pos; break; }
        ++pos;
    }
    if (pos > pathStart) {
        out.val[kPathname] = std::string(s.substr(pathStart, pos - pathStart));
        out.has[kPathname] = true;
    }
    if (queryPos != std::string_view::npos) {
        size_t q = queryPos + 1;
        while (q < n) {
            if (s[q] == '\\' && q + 1 < n) { q += 2; continue; }
            if (s[q] == '(') { skipBalanced(q, '(', ')'); continue; }
            if (s[q] == '{') { skipBalanced(q, '{', '}'); continue; }
            if (s[q] == '#') { hashPos = q; break; }
            ++q;
        }
        out.val[kSearch] = std::string(s.substr(queryPos + 1, q - (queryPos + 1)));
        out.has[kSearch] = true;
    }
    if (hashPos != std::string_view::npos) {
        out.val[kHash] = std::string(s.substr(hashPos + 1));
        out.has[kHash] = true;
    }
}

void readInitDict(Rooted<Value>& dict, CompValues& out, std::string& baseUrlOut, bool& hasBaseOut) {
    for (size_t i = 0; i < kCompCount; ++i) {
        Rooted<Value> k{rtMakeString(kCompNames[i])};
        Rooted<Value> v{Value(bronze_elem_get(dict.get().rawBits(), k.get().rawBits()))};
        if (!v.get().isUndefined()) {
            out.val[i] = toStdStr(v.get());
            out.has[i] = true;
        }
    }
    Rooted<Value> bk{rtMakeString("baseURL")};
    Rooted<Value> bv{Value(bronze_elem_get(dict.get().rawBits(), bk.get().rawBits()))};
    if (!bv.get().isUndefined()) {
        baseUrlOut = toStdStr(bv.get());
        hasBaseOut = true;
    }
}

std::string resolveRelativePath(std::string_view basePath, std::string_view rel) {
    if (rel.empty()) return std::string(basePath);
    if (rel.front() == '/') return std::string(rel);
    const size_t slash = basePath.rfind('/');
    if (slash == std::string_view::npos) return "/" + std::string(rel);
    return std::string(basePath.substr(0, slash + 1)) + std::string(rel);
}

void normalizeInitComponents(CompValues& cv, const CompValues* base, bool isPattern) {
    auto inheritFromBase = [&](CompIdx idx) {
        if (!cv.has[idx] && base && base->has[idx]) {
            cv.val[idx] = base->val[idx];
            cv.has[idx] = true;
        }
    };
    if (base) {
        inheritFromBase(kProtocol);
        if (!cv.has[kHostname] && !cv.has[kPort] && !cv.has[kPathname] &&
            !cv.has[kSearch] && !cv.has[kHash]) {
            inheritFromBase(kUsername);
            inheritFromBase(kPassword);
        }
        if (!cv.has[kHostname]) {
            inheritFromBase(kHostname);
            if (!cv.has[kPort]) inheritFromBase(kPort);
            if (!cv.has[kPathname]) {
                inheritFromBase(kPathname);
                if (!cv.has[kSearch]) {
                    inheritFromBase(kSearch);
                    if (!cv.has[kHash]) inheritFromBase(kHash);
                }
            } else if (!cv.val[kPathname].empty() && cv.val[kPathname].front() != '/' && base->has[kPathname]) {
                cv.val[kPathname] = resolveRelativePath(base->val[kPathname], cv.val[kPathname]);
            }
        }
    }

    // Normalize protocol trailing `:` and lowercase literal protocol.
    if (cv.has[kProtocol]) {
        if (!cv.val[kProtocol].empty() && cv.val[kProtocol].back() == ':') cv.val[kProtocol].pop_back();
        if (!isPattern || cv.val[kProtocol].find_first_of("*:(?+\\{") == std::string::npos) {
            cv.val[kProtocol] = toLowerAscii(cv.val[kProtocol]);
        }
    }
    if (cv.has[kSearch] && !cv.val[kSearch].empty() && cv.val[kSearch].front() == '?') {
        cv.val[kSearch].erase(0, 1);
    }
    if (cv.has[kHash] && !cv.val[kHash].empty() && cv.val[kHash].front() == '#') {
        cv.val[kHash].erase(0, 1);
    }
    if (cv.has[kHostname] && (!isPattern || cv.val[kHostname].find_first_of("*:(?+\\{") == std::string::npos)) {
        cv.val[kHostname] = toLowerAscii(cv.val[kHostname]);
    }
    // Strip default port for special schemes.
    if (cv.has[kProtocol] && cv.has[kPort] && !cv.val[kPort].empty()) {
        if (cv.val[kPort] == defaultPortFor(cv.val[kProtocol])) cv.val[kPort].clear();
    }

    // Apply defaults for unspecified components.
    const bool hasAnyAuthority = cv.has[kProtocol] || cv.has[kHostname] || cv.has[kPort];
    if (isPattern) {
        if (!cv.has[kProtocol]) cv.val[kProtocol] = "*";
        if (!cv.has[kUsername]) cv.val[kUsername] = "*";
        if (!cv.has[kPassword]) cv.val[kPassword] = "*";
        if (!cv.has[kHostname]) cv.val[kHostname] = "*";
        if (!cv.has[kPort]) cv.val[kPort] = hasAnyAuthority ? "" : "*";
        if (!cv.has[kPathname]) {
            cv.val[kPathname] = (hasAnyAuthority && isSpecialScheme(cv.val[kProtocol])) ? "/" : "*";
        }
        if (!cv.has[kSearch]) cv.val[kSearch] = hasAnyAuthority ? "" : "*";
        if (!cv.has[kHash]) cv.val[kHash] = hasAnyAuthority ? "" : "*";
    } else {
        if (!cv.has[kPathname] && hasAnyAuthority && isSpecialScheme(cv.val[kProtocol])) {
            cv.val[kPathname] = "/";
        }
    }
}

uint64_t urlPatternCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    CompValues cv;
    CompValues baseCv;
    bool hasBase = false;
    bool ignoreCase = false;

    Rooted<Value> optArg{Value::fromUndefined()};
    if (argc == 0 || args[0].isUndefined()) {
        // Default: all wildcards.
    } else if (args[0].isObject()) {
        Rooted<Value> dict{args[0]};
        std::string baseUrlStr;
        readInitDict(dict, cv, baseUrlStr, hasBase);
        if (argc > 1 && !args[1].isUndefined()) {
            if (args[1].isObject()) {
                optArg.set(args[1]);
            } else {
                return rtThrowTypeError("URLPattern: second argument with init object must be options").rawBits();
            }
        }
        if (hasBase) {
            Rooted<Value> bs{rtMakeString(baseUrlStr)};
            Rooted<Value> empty{Value::fromUndefined()};
            if (!parseConcreteUrl(bs, empty, false, baseCv)) {
                return rtThrowTypeError("URLPattern: invalid baseURL").rawBits();
            }
        }
    } else {
        const std::string patStr = toStdStr(args[0]);
        parsePatternString(patStr, cv);
        if (argc > 1 && !args[1].isUndefined()) {
            if (args[1].isObject()) {
                optArg.set(args[1]);
            } else {
                Rooted<Value> bs{rtValueToString(args[1])};
                Rooted<Value> empty{Value::fromUndefined()};
                if (!parseConcreteUrl(bs, empty, false, baseCv)) {
                    return rtThrowTypeError("URLPattern: invalid baseURL").rawBits();
                }
                hasBase = true;
            }
        }
        if (argc > 2 && !args[2].isUndefined()) optArg.set(args[2]);
    }

    if (optArg.get().isObject()) {
        Rooted<Value> icKey{rtMakeString("ignoreCase")};
        Rooted<Value> icVal{Value(bronze_elem_get(optArg.get().rawBits(), icKey.get().rawBits()))};
        ignoreCase = bronze_truthy(icVal.get().rawBits()) != 0;
    }

    normalizeInitComponents(cv, hasBase ? &baseCv : nullptr, /*isPattern=*/true);

    auto data = std::make_shared<UrlPatternData>();
    std::string compErr;
    for (size_t i = 0; i < kCompCount; ++i) {
        if (!compileComponent(static_cast<CompIdx>(i), cv.val[i], ignoreCase, data->comps[i], compErr)) {
            return rtThrowTypeError(compErr.c_str()).rawBits();
        }
        if (data->comps[i].hasRegExpGroups) data->hasRegExpGroups = true;
    }

    t_urlPatterns.push_back(std::move(data));
    const uint32_t dataId = static_cast<uint32_t>(t_urlPatterns.size());

    Shape* shape = subclassShapeOr(thisBits, webBuiltins().urlPatternCtor);
    ObjectHeader* inst =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, UpSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    inst->setInternalSlot(UpSlot::Brand, Value::fromDouble(kBrandUrlPattern));
    inst->setInternalSlot(UpSlot::DataId, Value::fromDouble(static_cast<double>(dataId)));
    return Value::fromObject(inst).rawBits();
}

Value execUrlPattern(Value selfVal, uint32_t argc, const uint64_t* argv, bool buildResultObj) {
    const UrlPatternData* data = getPatternData(selfVal);
    if (!data) return rtThrowTypeError("Illegal invocation");

    RootedArgs args{argc, argv};
    CompValues in;
    bool ok = false;
    bool hasBase = false;
    Rooted<Value> input0{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> input1{argc > 1 ? args[1] : Value::fromUndefined()};

    if (argc == 0 || input0.get().isUndefined()) {
        ok = true;
    } else if (input0.get().isObject()) {
        if (argc > 1 && !input1.get().isUndefined()) {
            return rtThrowTypeError("URLPattern: baseURL cannot be provided with object input");
        }
        std::string baseUrlStr;
        bool dictHasBase = false;
        readInitDict(input0, in, baseUrlStr, dictHasBase);
        CompValues baseCv;
        if (dictHasBase) {
            Rooted<Value> bs{rtMakeString(baseUrlStr)};
            Rooted<Value> empty{Value::fromUndefined()};
            if (!parseConcreteUrl(bs, empty, false, baseCv)) return Value::fromNull();
        }
        normalizeInitComponents(in, dictHasBase ? &baseCv : nullptr, /*isPattern=*/false);
        ok = true;
    } else {
        Rooted<Value> inStr{rtValueToString(input0.get())};
        Rooted<Value> baseStr{Value::fromUndefined()};
        if (argc > 1 && !input1.get().isUndefined()) {
            baseStr.set(rtValueToString(input1.get()));
            hasBase = true;
        }
        ok = parseConcreteUrl(inStr, baseStr, hasBase, in);
    }

    if (!ok) return Value::fromNull();

    regex::MatchResult matches[kCompCount];
    std::u16string u16Inputs[kCompCount];
    for (size_t i = 0; i < kCompCount; ++i) {
        u16Inputs[i] = utf8ToU16(in.val[i]);
        std::string rxErr;
        const regex::ExecStatus st =
            regex::matchAt(*data->comps[i].re, u16Inputs[i], 0, matches[i], rxErr, buildResultObj);
        if (st != regex::ExecStatus::Match) return Value::fromNull();
    }

    if (!buildResultObj) return Value::fromBool(true);

    Rooted<Value> res{Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
    res.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;

    const uint32_t inputCount = (argc == 0 || input0.get().isUndefined()) ? 0u : (hasBase ? 2u : 1u);
    Rooted<Value> inputsArr{Value::fromObject(ArrayHeader::create(rtHeap(), inputCount))};
    if (inputCount >= 1) inputsArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, input0);
    if (inputCount >= 2) inputsArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, input1);
    setOwnProp(res, "inputs", inputsArr, /*enumerable=*/true);

    for (size_t i = 0; i < kCompCount; ++i) {
        Rooted<Value> compObj{
            Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
        compObj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;

        Rooted<Value> inVal{rtMakeString(in.val[i])};
        setOwnProp(compObj, "input", inVal, /*enumerable=*/true);

        Rooted<Value> groupsObj{
            Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
        groupsObj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;
        const auto& gnames = data->comps[i].groupNames;
        const auto& caps = matches[i].captures;
        for (size_t g = 0; g < gnames.size(); ++g) {
            const size_t capIdx = (g + 1) * 2;
            Rooted<Value> gval{Value::fromUndefined()};
            if (capIdx + 1 < caps.size() && caps[capIdx] >= 0 && caps[capIdx + 1] >= caps[capIdx]) {
                gval.set(rtMakeString(u16SliceToUtf8(u16Inputs[i], caps[capIdx], caps[capIdx + 1])));
            }
            Rooted<Value> gk{rtMakeString(gnames[g])};
            groupsObj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), gk, gval, nullptr,
                                                              /*enumerable=*/true, /*defineOwn=*/true);
        }
        setOwnProp(compObj, "groups", groupsObj, /*enumerable=*/true);
        setOwnProp(res, kCompNames[i], compObj, /*enumerable=*/true);
    }

    return res.get();
}

uint64_t urlPatternTest(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Value v = execUrlPattern(Value(thisBits), argc, argv, /*buildResultObj=*/false);
    return Value::fromBool(v.isBool() && v.asBool()).rawBits();
}

uint64_t urlPatternExec(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return execUrlPattern(Value(thisBits), argc, argv, /*buildResultObj=*/true).rawBits();
}

template <CompIdx Idx>
uint64_t urlPatternCompGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    const UrlPatternData* d = getPatternData(Value(thisBits));
    if (!d) return rtThrowTypeError("Illegal invocation").rawBits();
    return rtMakeString(d->comps[Idx].patternStr).rawBits();
}

uint64_t urlPatternHasRegExpGroupsGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    const UrlPatternData* d = getPatternData(Value(thisBits));
    if (!d) return rtThrowTypeError("Illegal invocation").rawBits();
    return Value::fromBool(d->hasRegExpGroups).rawBits();
}

}  // namespace

void initUrlPatternBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("URLPattern", urlPatternCtorImpl, 0, w.urlPatternCtor, w.urlPatternProto);
    Rooted<Value> proto{w.urlPatternProto};
    setProtoMethod(proto, "test", urlPatternTest, 0, 0);
    setProtoMethod(proto, "exec", urlPatternExec, 0, 0);
    setProtoGetter(proto, "protocol", urlPatternCompGetter<kProtocol>);
    setProtoGetter(proto, "username", urlPatternCompGetter<kUsername>);
    setProtoGetter(proto, "password", urlPatternCompGetter<kPassword>);
    setProtoGetter(proto, "hostname", urlPatternCompGetter<kHostname>);
    setProtoGetter(proto, "port", urlPatternCompGetter<kPort>);
    setProtoGetter(proto, "pathname", urlPatternCompGetter<kPathname>);
    setProtoGetter(proto, "search", urlPatternCompGetter<kSearch>);
    setProtoGetter(proto, "hash", urlPatternCompGetter<kHash>);
    setProtoGetter(proto, "hasRegExpGroups", urlPatternHasRegExpGroupsGetter);
    w.urlPatternProto = proto.get();
}

}  // namespace bronze::runtime::web_detail

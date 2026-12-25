#include "runtime/builtin_web_internal.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandUrl = 9007199254740932.0;

namespace UrlSlot {
enum : uint32_t {
    Brand,
    Protocol,  // "https:"
    Username,
    Password,
    Hostname,
    Port,      // "" or digits
    Pathname,
    Search,    // "" or "?..."
    Hash,      // "" or "#..."
    Opaque,    // bool: non-special / opaque path
    SearchParams,
    kCount
};
}

bool isUrl(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == UrlSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandUrl).rawBits();
}

inline Value getSlot(Rooted<Value>& o, uint32_t s) noexcept {
    return o.get().asObject<ObjectHeader>()->internalSlot(s);
}
inline void setSlot(Rooted<Value>& o, uint32_t s, Value v) noexcept {
    o.get().asObject<ObjectHeader>()->setInternalSlot(s, v);
}

std::string toStdString(Value v) {
    Rooted<Value> s{rtValueToString(v)};
    return rtUtf8Chars(s.get().asString<StringHeader>());
}

std::string slotStr(Rooted<Value>& o, uint32_t s) {
    Value v = getSlot(o, s);
    return v.isString() ? rtUtf8Chars(v.asString<StringHeader>()) : std::string();
}

std::string percentEncodeSet(std::string_view in, bool forPath, bool forUserinfo, bool forQuery,
                             bool forFrag) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        bool enc = (c < 0x20u || c > 0x7Eu);
        if (!enc) {
            if (forFrag) {
                enc = (c == ' ' || c == '"' || c == '<' || c == '>' || c == '`');
            } else if (forQuery) {
                enc = (c == ' ' || c == '"' || c == '#' || c == '<' || c == '>');
            } else if (forUserinfo) {
                enc = (c == ' ' || c == '"' || c == '#' || c == '<' || c == '>' || c == '?' ||
                       c == '`' || c == '{' || c == '}' || c == '/' || c == ':' || c == ';' ||
                       c == '=' || c == '@' || c == '[' || c == '\\' || c == ']' || c == '^' ||
                       c == '|');
            } else if (forPath) {
                enc = (c == ' ' || c == '"' || c == '#' || c == '<' || c == '>' || c == '?' ||
                       c == '`' || c == '{' || c == '}');
            }
        }
        if (enc) {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0xFu]);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

bool isSpecialScheme(std::string_view scheme) {
    return scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss" ||
           scheme == "ftp" || scheme == "file";
}

std::string defaultPortForScheme(std::string_view scheme) {
    if (scheme == "http" || scheme == "ws") return "80";
    if (scheme == "https" || scheme == "wss") return "443";
    if (scheme == "ftp") return "21";
    return "";
}

std::string toLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

// RFC 3492 Punycode encoder for IDNA hostname labels containing non-ASCII UTF-8.
uint32_t punycodeAdapt(uint32_t delta, uint32_t numPoints, bool firstTime) {
    delta = firstTime ? (delta / 700u) : (delta >> 1);
    delta += delta / numPoints;
    uint32_t k = 0;
    while (delta > ((36u - 1u) * 26u) / 2u) {
        delta /= 35u;
        k += 36u;
    }
    return k + (36u * delta) / (delta + 38u);
}

char punycodeDigit(uint32_t d) {
    return static_cast<char>(d < 26u ? ('a' + d) : ('0' + (d - 26u)));
}

std::string punycodeEncodeLabel(std::string_view label) {
    bool hasNonAscii = false;
    for (unsigned char c : label) {
        if (c >= 0x80u) {
            hasNonAscii = true;
            break;
        }
    }
    if (!hasNonAscii) return toLowerAscii(label);

    std::vector<uint32_t> cps;
    for (size_t i = 0; i < label.size();) {
        const unsigned char b0 = static_cast<unsigned char>(label[i]);
        uint32_t cp = b0;
        if (b0 < 0x80u) {
            if (cp >= 'A' && cp <= 'Z') cp += ('a' - 'A');
            ++i;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < label.size()) {
            cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(label[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < label.size()) {
            cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(label[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(label[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < label.size()) {
            cp = ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(label[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(label[i + 2]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(label[i + 3]) & 0x3Fu);
            i += 4;
        } else {
            ++i;
        }
        cps.push_back(cp);
    }

    std::string out = "xn--";
    uint32_t basic = 0;
    for (uint32_t cp : cps) {
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
            ++basic;
        }
    }
    uint32_t h = basic;
    if (basic > 0) out.push_back('-');

    uint32_t n = 128u;
    uint32_t delta = 0;
    uint32_t bias = 72u;
    while (h < cps.size()) {
        uint32_t m = 0x110000u;
        for (uint32_t cp : cps) {
            if (cp >= n && cp < m) m = cp;
        }
        delta += (m - n) * (h + 1u);
        n = m;
        for (uint32_t cp : cps) {
            if (cp < n) {
                ++delta;
            } else if (cp == n) {
                uint32_t q = delta;
                for (uint32_t k = 36u;; k += 36u) {
                    const uint32_t t = (k <= bias) ? 1u : (k >= bias + 26u ? 26u : k - bias);
                    if (q < t) break;
                    out.push_back(punycodeDigit(t + (q - t) % (36u - t)));
                    q = (q - t) / (36u - t);
                }
                out.push_back(punycodeDigit(q));
                bias = punycodeAdapt(delta, h + 1u, h == basic);
                delta = 0;
                ++h;
            }
        }
        ++delta;
        ++n;
    }
    return out;
}

std::string encodeHostname(std::string_view host) {
    if (!host.empty() && host.front() == '[') return toLowerAscii(host);
    std::string out;
    size_t i = 0;
    while (i <= host.size()) {
        size_t dot = host.find('.', i);
        const bool last = (dot == std::string_view::npos);
        std::string_view lbl = last ? host.substr(i) : host.substr(i, dot - i);
        if (i > 0) out.push_back('.');
        out += punycodeEncodeLabel(lbl);
        if (last) break;
        i = dot + 1;
    }
    return out;
}

// How many dots a path segment is, `%2e` counting as one; 0 for any other.
int dotsOf(std::string_view seg) {
    int dots = 0;
    for (size_t i = 0; i < seg.size(); ++dots) {
        if (seg[i] == '.') ++i;
        else if (seg.substr(i, 3) == "%2e" || seg.substr(i, 3) == "%2E") i += 3;
        else return 0;
    }
    return dots;
}

// The path's segments with `.` and `..` resolved. The last one may be empty,
// which is what a path that names a directory ends in.
std::string normalizePath(std::string_view raw) {
    std::vector<std::string_view> segs;
    size_t i = !raw.empty() && raw[0] == '/' ? 1 : 0;
    while (true) {
        const size_t slash = raw.find('/', i);
        const bool last = slash == std::string_view::npos;
        const std::string_view seg = last ? raw.substr(i) : raw.substr(i, slash - i);
        const int dots = dotsOf(seg);
        if (dots == 2 && !segs.empty()) segs.pop_back();
        if (dots != 1 && dots != 2) segs.push_back(seg);
        else if (last) segs.push_back(std::string_view());
        if (last) break;
        i = slash + 1;
    }
    std::string out;
    for (const std::string_view seg : segs) {
        out.push_back('/');
        out += seg;
    }
    return out;
}

struct ParsedUrl {
    std::string scheme;
    std::string username;
    std::string password;
    std::string hostname;
    std::string port;
    std::string pathname;
    std::string search;
    std::string hash;
    bool hasQuery = false;
    bool hasHash = false;
    bool opaque = false;
};

bool isValidSchemeStart(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool isValidSchemeChar(char c) {
    return isValidSchemeStart(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
}

std::string trimControl(std::string_view s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= 0x20u) ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20u) --b;
    std::string out;
    out.reserve(b - a);
    for (size_t i = a; i < b; ++i) {
        if (s[i] != '\t' && s[i] != '\r' && s[i] != '\n') out.push_back(s[i]);
    }
    return out;
}

bool parseAuthority(std::string_view auth, std::string_view scheme, ParsedUrl& out) {
    size_t at = auth.rfind('@');
    std::string_view hostport = auth;
    if (at != std::string_view::npos) {
        std::string_view ui = auth.substr(0, at);
        size_t col = ui.find(':');
        if (col != std::string_view::npos) {
            out.username = percentEncodeSet(ui.substr(0, col), false, true, false, false);
            out.password = percentEncodeSet(ui.substr(col + 1), false, true, false, false);
        } else {
            out.username = percentEncodeSet(ui, false, true, false, false);
        }
        hostport = auth.substr(at + 1);
    }
    std::string_view host = hostport;
    std::string_view port;
    if (!hostport.empty() && hostport[0] == '[') {
        size_t close = hostport.find(']');
        if (close == std::string_view::npos) return false;
        host = hostport.substr(0, close + 1);
        if (close + 1 < hostport.size()) {
            if (hostport[close + 1] != ':') return false;
            port = hostport.substr(close + 2);
        }
    } else {
        size_t col = hostport.rfind(':');
        if (col != std::string_view::npos) {
            host = hostport.substr(0, col);
            port = hostport.substr(col + 1);
        }
    }
    if (isSpecialScheme(scheme) && scheme != "file" && host.empty()) return false;
    if (!port.empty()) {
        uint32_t pnum = 0;
        for (char c : port) {
            if (c < '0' || c > '9') return false;
            pnum = pnum * 10u + static_cast<uint32_t>(c - '0');
            if (pnum > 65535u) return false;
        }
        std::string normPort = std::to_string(pnum);
        if (normPort != defaultPortForScheme(scheme)) out.port = normPort;
    }
    out.hostname = encodeHostname(host);
    return true;
}

bool parseUrlString(std::string_view rawInput, const ParsedUrl* base, ParsedUrl& out) {
    std::string input = trimControl(rawInput);
    std::string_view s(input);

    size_t hashPos = s.find('#');
    if (hashPos != std::string_view::npos) {
        out.hasHash = true;
        out.hash = percentEncodeSet(s.substr(hashPos + 1), false, false, false, true);
        s = s.substr(0, hashPos);
    }

    size_t colon = s.find(':');
    bool hasScheme = false;
    if (colon != std::string_view::npos && colon > 0 && isValidSchemeStart(s[0])) {
        hasScheme = true;
        for (size_t i = 1; i < colon; ++i) {
            if (!isValidSchemeChar(s[i])) {
                hasScheme = false;
                break;
            }
        }
    }

    if (hasScheme) {
        out.scheme = toLowerAscii(s.substr(0, colon));
        std::string_view rest = s.substr(colon + 1);
        const bool special = isSpecialScheme(out.scheme);
        size_t qPos = rest.find('?');
        if (qPos != std::string_view::npos) {
            out.hasQuery = true;
            out.search = percentEncodeSet(rest.substr(qPos + 1), false, false, true, false);
            rest = rest.substr(0, qPos);
        }
        if (special) {
            std::string fixed(rest);
            for (char& c : fixed) {
                if (c == '\\') c = '/';
            }
            std::string_view fv(fixed);
            if (fv.size() >= 2 && fv[0] == '/' && fv[1] == '/') {
                fv = fv.substr(2);
                size_t slash = fv.find('/');
                std::string_view auth =
                    (slash == std::string_view::npos) ? fv : fv.substr(0, slash);
                std::string_view path = (slash == std::string_view::npos)
                                            ? std::string_view("/")
                                            : fv.substr(slash);
                if (!parseAuthority(auth, out.scheme, out)) return false;
                out.pathname = normalizePath(percentEncodeSet(path, true, false, false, false));
            } else if (out.scheme == "file") {
                out.pathname = normalizePath(percentEncodeSet(fv, true, false, false, false));
            } else {
                return false;
            }
        } else if (rest.size() >= 2 && rest[0] == '/' && rest[1] == '/') {
            rest = rest.substr(2);
            size_t slash = rest.find('/');
            std::string_view auth =
                (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
            std::string_view path = (slash == std::string_view::npos)
                                        ? std::string_view("")
                                        : rest.substr(slash);
            if (!parseAuthority(auth, out.scheme, out)) return false;
            out.pathname = path.empty()
                               ? ""
                               : normalizePath(percentEncodeSet(path, true, false, false, false));
        } else {
            out.opaque = true;
            out.pathname = std::string(rest);
        }
        return true;
    }

    if (!base || base->opaque) return false;
    out.scheme = base->scheme;
    out.username = base->username;
    out.password = base->password;
    out.hostname = base->hostname;
    out.port = base->port;

    if (s.empty()) {
        out.pathname = base->pathname;
        out.hasQuery = base->hasQuery;
        out.search = base->search;
        return true;
    }

    size_t qPos = s.find('?');
    if (qPos != std::string_view::npos) {
        out.hasQuery = true;
        out.search = percentEncodeSet(s.substr(qPos + 1), false, false, true, false);
        s = s.substr(0, qPos);
    }

    if (s.size() >= 2 && s[0] == '/' && s[1] == '/') {
        out.username.clear();
        out.password.clear();
        out.hostname.clear();
        out.port.clear();
        std::string_view rest = s.substr(2);
        size_t slash = rest.find('/');
        std::string_view auth = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
        std::string_view path = (slash == std::string_view::npos)
                                    ? std::string_view("/")
                                    : rest.substr(slash);
        if (!parseAuthority(auth, out.scheme, out)) return false;
        out.pathname = normalizePath(percentEncodeSet(path, true, false, false, false));
        return true;
    }

    if (s.empty()) {
        out.pathname = base->pathname;
        return true;
    }
    if (s[0] == '/') {
        out.pathname = normalizePath(percentEncodeSet(s, true, false, false, false));
        return true;
    }

    std::string combined = base->pathname;
    size_t lastSlash = combined.rfind('/');
    if (lastSlash != std::string::npos) combined.resize(lastSlash + 1);
    else combined = "/";
    combined += std::string(s);
    out.pathname = normalizePath(percentEncodeSet(combined, true, false, false, false));
    return true;
}

void applyParsedToUrl(Rooted<Value>& self, const ParsedUrl& p) {
    Rooted<Value> proto{rtMakeString(p.scheme + ":")};
    Rooted<Value> user{rtMakeString(p.username)};
    Rooted<Value> pass{rtMakeString(p.password)};
    Rooted<Value> host{rtMakeString(p.hostname)};
    Rooted<Value> port{rtMakeString(p.port)};
    Rooted<Value> path{rtMakeString(p.pathname)};
    Rooted<Value> search{rtMakeString(p.hasQuery && !p.search.empty() ? "?" + p.search : "")};
    Rooted<Value> hash{rtMakeString(p.hasHash && !p.hash.empty() ? "#" + p.hash : "")};
    setSlot(self, UrlSlot::Protocol, proto.get());
    setSlot(self, UrlSlot::Username, user.get());
    setSlot(self, UrlSlot::Password, pass.get());
    setSlot(self, UrlSlot::Hostname, host.get());
    setSlot(self, UrlSlot::Port, port.get());
    setSlot(self, UrlSlot::Pathname, path.get());
    setSlot(self, UrlSlot::Search, search.get());
    setSlot(self, UrlSlot::Hash, hash.get());
    setSlot(self, UrlSlot::Opaque, Value::fromBool(p.opaque));
    Rooted<Value> sp{getSlot(self, UrlSlot::SearchParams)};
    resetLinkedUrlSearchParams(sp, p.hasQuery ? std::string_view(p.search) : std::string_view());
}

std::string serializeUrlHref(Rooted<Value>& self) {
    const std::string protocol = slotStr(self, UrlSlot::Protocol);
    const std::string username = slotStr(self, UrlSlot::Username);
    const std::string password = slotStr(self, UrlSlot::Password);
    const std::string hostname = slotStr(self, UrlSlot::Hostname);
    const std::string port = slotStr(self, UrlSlot::Port);
    const std::string pathname = slotStr(self, UrlSlot::Pathname);
    const std::string search = slotStr(self, UrlSlot::Search);
    const std::string hash = slotStr(self, UrlSlot::Hash);
    const bool opaque = bronze_truthy(getSlot(self, UrlSlot::Opaque).rawBits()) != 0;

    std::string out = protocol;
    if (!opaque) {
        out += "//";
        if (!username.empty() || !password.empty()) {
            out += username;
            if (!password.empty()) {
                out.push_back(':');
                out += password;
            }
            out.push_back('@');
        }
        out += hostname;
        if (!port.empty()) {
            out.push_back(':');
            out += port;
        }
    }
    out += pathname;
    out += search;
    out += hash;
    return out;
}

bool parseUrlArgs(uint32_t argc, const RootedArgs& args, ParsedUrl& out) {
    if (argc < 1) return false;
    const std::string urlStr = toStdString(args[0]);
    ParsedUrl baseParsed;
    const ParsedUrl* basePtr = nullptr;
    if (argc >= 2 && !args[1].isUndefined()) {
        if (!parseUrlString(toStdString(args[1]), nullptr, baseParsed)) return false;
        basePtr = &baseParsed;
    }
    return parseUrlString(urlStr, basePtr, out);
}

Value createUrlFromParsed(const ParsedUrl& p) {
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), webBuiltins().urlCtor.asObject<FunctionHeader>()->instance_shape,
        UrlSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    setSlot(self, UrlSlot::Brand, Value::fromDouble(kBrandUrl));
    Rooted<Value> sp{
        createLinkedUrlSearchParams(self, p.hasQuery ? std::string_view(p.search) : std::string_view())};
    setSlot(self, UrlSlot::SearchParams, sp.get());
    applyParsedToUrl(self, p);
    return self.get();
}

uint64_t urlCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("URL constructor requires at least 1 argument").rawBits();
    ParsedUrl parsed;
    if (!parseUrlArgs(argc, args, parsed)) return rtThrowTypeError("Invalid URL").rawBits();
    return createUrlFromParsed(parsed).rawBits();
}

uint64_t urlCanParse(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    ParsedUrl parsed;
    return Value::fromBool(parseUrlArgs(argc, args, parsed)).rawBits();
}

uint64_t urlStaticParse(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    ParsedUrl parsed;
    if (!parseUrlArgs(argc, args, parsed)) return Value::fromNull().rawBits();
    return createUrlFromParsed(parsed).rawBits();
}

uint64_t urlHrefGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? rtMakeString(serializeUrlHref(s)).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlHrefSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    ParsedUrl p;
    if (argc < 1 || !parseUrlString(toStdString(args[0]), nullptr, p)) {
        return rtThrowTypeError("Invalid URL").rawBits();
    }
    applyParsedToUrl(s, p);
    return Value::fromUndefined().rawBits();
}

uint64_t urlOriginGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    const std::string proto = slotStr(s, UrlSlot::Protocol);
    std::string scheme = proto.empty() ? "" : proto.substr(0, proto.size() - 1);
    if (scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss" ||
        scheme == "ftp") {
        std::string out = proto + "//" + slotStr(s, UrlSlot::Hostname);
        const std::string port = slotStr(s, UrlSlot::Port);
        if (!port.empty()) out += ":" + port;
        return rtMakeString(out).rawBits();
    }
    return rtMakeString("null").rawBits();
}

uint64_t urlProtocolGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::Protocol).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlProtocolSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return Value::fromUndefined().rawBits();
    std::string v = toStdString(args[0]);
    size_t col = v.find(':');
    if (col != std::string::npos) v.resize(col);
    if (v.empty() || !isValidSchemeStart(v[0])) return Value::fromUndefined().rawBits();
    for (size_t i = 1; i < v.size(); ++i) {
        if (!isValidSchemeChar(v[i])) return Value::fromUndefined().rawBits();
    }
    v = toLowerAscii(v);
    setSlot(s, UrlSlot::Protocol, rtMakeString(v + ":"));
    if (slotStr(s, UrlSlot::Port) == defaultPortForScheme(v)) {
        setSlot(s, UrlSlot::Port, rtMakeString(""));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t urlUsernameGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::Username).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlUsernameSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc >= 1 && !slotStr(s, UrlSlot::Hostname).empty()) {
        setSlot(s, UrlSlot::Username,
                rtMakeString(percentEncodeSet(toStdString(args[0]), false, true, false, false)));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t urlPasswordGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::Password).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlPasswordSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc >= 1 && !slotStr(s, UrlSlot::Hostname).empty()) {
        setSlot(s, UrlSlot::Password,
                rtMakeString(percentEncodeSet(toStdString(args[0]), false, true, false, false)));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t urlHostGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    std::string h = slotStr(s, UrlSlot::Hostname);
    const std::string p = slotStr(s, UrlSlot::Port);
    if (!p.empty()) h += ":" + p;
    return rtMakeString(h).rawBits();
}
uint64_t urlHostSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return Value::fromUndefined().rawBits();
    const std::string proto = slotStr(s, UrlSlot::Protocol);
    std::string scheme = proto.empty() ? "" : proto.substr(0, proto.size() - 1);
    ParsedUrl tmp;
    if (parseAuthority(toStdString(args[0]), scheme, tmp)) {
        setSlot(s, UrlSlot::Hostname, rtMakeString(tmp.hostname));
        setSlot(s, UrlSlot::Port, rtMakeString(tmp.port));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t urlHostnameGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::Hostname).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlHostnameSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc >= 1) {
        std::string h = encodeHostname(toStdString(args[0]));
        if (!h.empty()) setSlot(s, UrlSlot::Hostname, rtMakeString(h));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t urlPortGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::Port).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlPortSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return Value::fromUndefined().rawBits();
    const std::string raw = toStdString(args[0]);
    if (raw.empty()) {
        setSlot(s, UrlSlot::Port, rtMakeString(""));
        return Value::fromUndefined().rawBits();
    }
    uint32_t pnum = 0;
    size_t digits = 0;
    for (char c : raw) {
        if (c < '0' || c > '9') break;
        pnum = pnum * 10u + static_cast<uint32_t>(c - '0');
        if (pnum > 65535u) return Value::fromUndefined().rawBits();
        ++digits;
    }
    if (digits == 0) return Value::fromUndefined().rawBits();
    const std::string proto = slotStr(s, UrlSlot::Protocol);
    std::string scheme = proto.empty() ? "" : proto.substr(0, proto.size() - 1);
    std::string norm = std::to_string(pnum);
    if (norm == defaultPortForScheme(scheme)) norm.clear();
    setSlot(s, UrlSlot::Port, rtMakeString(norm));
    return Value::fromUndefined().rawBits();
}

uint64_t urlPathnameGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::Pathname).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlPathnameSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc >= 1 && bronze_truthy(getSlot(s, UrlSlot::Opaque).rawBits()) == 0) {
        std::string p = toStdString(args[0]);
        if (p.empty() || p[0] != '/') p.insert(p.begin(), '/');
        setSlot(s, UrlSlot::Pathname,
                rtMakeString(normalizePath(percentEncodeSet(p, true, false, false, false))));
    }
    return Value::fromUndefined().rawBits();
}

uint64_t urlSearchGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::Search).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlSearchSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    std::string q = (argc >= 1) ? toStdString(args[0]) : std::string();
    if (!q.empty() && q[0] == '?') q.erase(0, 1);
    std::string enc = q.empty() ? "" : percentEncodeSet(q, false, false, true, false);
    setSlot(s, UrlSlot::Search, rtMakeString(enc.empty() ? "" : "?" + enc));
    Rooted<Value> sp{getSlot(s, UrlSlot::SearchParams)};
    resetLinkedUrlSearchParams(sp, enc);
    return Value::fromUndefined().rawBits();
}

uint64_t urlHashGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::Hash).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t urlHashSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> s{Value(t)};
    if (!isUrl(s.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    std::string h = (argc >= 1) ? toStdString(args[0]) : std::string();
    if (!h.empty() && h[0] == '#') h.erase(0, 1);
    std::string enc = h.empty() ? "" : percentEncodeSet(h, false, false, false, true);
    setSlot(s, UrlSlot::Hash, rtMakeString(enc.empty() ? "" : "#" + enc));
    return Value::fromUndefined().rawBits();
}

uint64_t urlSearchParamsGet(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUrl(s.get()) ? getSlot(s, UrlSlot::SearchParams).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}

}  // namespace

void syncUrlSearchFromParams(Rooted<Value>& urlObj, std::string_view serializedQuery) {
    if (!isUrl(urlObj.get())) return;
    Rooted<Value> sVal{
        rtMakeString(serializedQuery.empty() ? "" : "?" + std::string(serializedQuery))};
    setSlot(urlObj, UrlSlot::Search, sVal.get());
}

void initUrlBuiltins() {
    initUrlParamsBuiltin();
    auto& w = webBuiltins();
    buildWebClass("URL", webSubclassable<urlCtorImpl, &WebBuiltins::urlCtor>, 1, w.urlCtor,
                  w.urlProto);
    {
        Rooted<Value> proto{w.urlProto};
        setProtoAccessor(proto, "href", urlHrefGet, urlHrefSet);
        setProtoGetter(proto, "origin", urlOriginGet);
        setProtoAccessor(proto, "protocol", urlProtocolGet, urlProtocolSet);
        setProtoAccessor(proto, "username", urlUsernameGet, urlUsernameSet);
        setProtoAccessor(proto, "password", urlPasswordGet, urlPasswordSet);
        setProtoAccessor(proto, "host", urlHostGet, urlHostSet);
        setProtoAccessor(proto, "hostname", urlHostnameGet, urlHostnameSet);
        setProtoAccessor(proto, "port", urlPortGet, urlPortSet);
        setProtoAccessor(proto, "pathname", urlPathnameGet, urlPathnameSet);
        setProtoAccessor(proto, "search", urlSearchGet, urlSearchSet);
        setProtoAccessor(proto, "hash", urlHashGet, urlHashSet);
        setProtoGetter(proto, "searchParams", urlSearchParamsGet);
        setProtoMethod(proto, "toString", urlHrefGet, 0, 0);
        setProtoMethod(proto, "toJSON", urlHrefGet, 0, 0);
        w.urlProto = proto.get();
    }
    {
        Rooted<Value> ctor{w.urlCtor};
        setCtorStaticMethod(ctor, "canParse", urlCanParse, 2, 1);
        setCtorStaticMethod(ctor, "parse", urlStaticParse, 2, 1);
        w.urlCtor = ctor.get();
    }
}

}  // namespace bronze::runtime::web_detail

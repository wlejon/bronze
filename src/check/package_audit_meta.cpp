#include "check/package_audit.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace bronze::check {
namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxAuditFileBytes = 16u * 1024u * 1024u;

std::string readFileString(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return {};
    const std::streamoff sz = ifs.tellg();
    if (sz < 0 || static_cast<size_t>(sz) > kMaxAuditFileBytes) return {};
    std::string out(static_cast<size_t>(sz), '\0');
    ifs.seekg(0, std::ios::beg);
    if (sz > 0 && !ifs.read(out.data(), sz)) return {};
    if (out.find('\0') != std::string::npos) return {};
    return out;
}

bool isSafeRelativePackagePath(std::string_view rel) {
    if (rel.empty() || rel.find('\0') != std::string_view::npos || rel.find('\\') != std::string_view::npos) {
        return false;
    }
    const fs::path p(rel);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) return false;
    for (const auto& part : p) {
        if (part == "..") return false;
    }
    return true;
}

bool isPathWithinRoot(const fs::path& canonRoot, const fs::path& candidate, fs::path& outCanon) {
    std::error_code ec;
    if (!fs::exists(candidate, ec)) return false;
    const fs::path resolved = fs::canonical(candidate, ec);
    if (ec) return false;
    auto rit = canonRoot.begin();
    auto cit = resolved.begin();
    for (; rit != canonRoot.end(); ++rit, ++cit) {
        if (cit == resolved.end() || *rit != *cit) return false;
    }
    outCanon = resolved;
    return true;
}

std::string trimStr(std::string_view sv) {
    size_t b = 0;
    while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
    size_t e = sv.size();
    while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
    return std::string(sv.substr(b, e - b));
}

std::string toLowerAscii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return out;
}

std::string jsonEscapeStr(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

// Scans only depth-1 keys of the top-level JSON object and decodes JSON escapes,
// avoiding false matches inside nested objects ("author", "dependencies", "exports")
// or string literal values.
bool parseJsonStringAt(const std::string& s, size_t& pos, std::string& out) {
    out.clear();
    if (pos >= s.size() || s[pos] != '"') return false;
    ++pos;
    while (pos < s.size()) {
        const char c = s[pos++];
        if (c == '"') return true;
        if (c == '\\') {
            if (pos >= s.size()) return false;
            const char e = s[pos++];
            switch (e) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u':
                    if (pos + 4 > s.size()) return false;
                    pos += 4;
                    out.push_back('?');
                    break;
                default: out.push_back(e); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

std::string extractJsonStringField(const std::string& jsonText, const std::string& key) {
    size_t i = 0;
    int depth = 0;
    bool expectKey = false;
    while (i < jsonText.size()) {
        const char c = jsonText[i];
        if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
        if (c == '{') { ++depth; expectKey = (depth == 1); ++i; continue; }
        if (c == '}') { if (depth > 0) --depth; expectKey = false; ++i; continue; }
        if (c == '[') { ++depth; expectKey = false; ++i; continue; }
        if (c == ']') { if (depth > 0) --depth; expectKey = false; ++i; continue; }
        if (c == ',') { if (depth == 1) expectKey = true; ++i; continue; }
        if (c == '"') {
            std::string str;
            if (!parseJsonStringAt(jsonText, i, str)) return {};
            if (depth == 1 && expectKey) {
                expectKey = false;
                while (i < jsonText.size() && std::isspace(static_cast<unsigned char>(jsonText[i]))) ++i;
                if (i < jsonText.size() && jsonText[i] == ':') {
                    ++i;
                    while (i < jsonText.size() && std::isspace(static_cast<unsigned char>(jsonText[i]))) ++i;
                    if (str == key && i < jsonText.size() && jsonText[i] == '"') {
                        std::string val;
                        if (parseJsonStringAt(jsonText, i, val)) return val;
                        return {};
                    }
                }
            }
            continue;
        }
        ++i;
    }
    return {};
}

DocValType classifyTypeToken(std::string_view rawType) {
    std::string t = toLowerAscii(trimStr(rawType));
    if (t.empty()) return DocValType::Unknown;
    if (t.find("[]") != std::string::npos || t.find("array") != std::string::npos ||
        t.find("uint8") != std::string::npos || t.find("int32array") != std::string::npos ||
        t.find("float32array") != std::string::npos || t.find("float64array") != std::string::npos ||
        t.find("buffer") != std::string::npos || t.find("vec") != std::string::npos ||
        t.find("mat") != std::string::npos || t.find("quat") != std::string::npos) {
        return DocValType::Array;
    }
    if (t.find("int") != std::string::npos || t.find("byte") != std::string::npos) {
        return DocValType::Integer;
    }
    if (t.find("number") != std::string::npos || t.find("float") != std::string::npos ||
        t.find("double") != std::string::npos) {
        return DocValType::Number;
    }
    if (t.find("string") != std::string::npos || t.find("char") != std::string::npos) {
        return DocValType::String;
    }
    if (t.find("bool") != std::string::npos) {
        return DocValType::Boolean;
    }
    if (t == "any" || t == "unknown" || t == "*") {
        return DocValType::Any;
    }
    return DocValType::Object;
}

void applyTextDomainRefinements(std::string_view commentText,
                                int32_t& ioMin,
                                int32_t& ioMax,
                                bool& ioHasExplicit,
                                bool* outSym = nullptr,
                                bool* outAnti = nullptr,
                                bool* outCmp = nullptr) {
    std::string low = toLowerAscii(commentText);
    if (low.find("non-negative") != std::string::npos ||
        low.find("nonnegative") != std::string::npos ||
        low.find("unsigned") != std::string::npos ||
        low.find(">= 0") != std::string::npos ||
        low.find("uint") != std::string::npos) {
        ioMin = std::max(ioMin, 0);
        ioHasExplicit = true;
    }
    if (low.find("positive") != std::string::npos ||
        low.find("> 0") != std::string::npos ||
        low.find(">= 1") != std::string::npos) {
        ioMin = std::max(ioMin, 1);
        ioHasExplicit = true;
    }
    if (low.find("0..255") != std::string::npos ||
        low.find("0-255") != std::string::npos ||
        low.find("0 to 255") != std::string::npos ||
        low.find("uint8") != std::string::npos ||
        low.find("single byte") != std::string::npos) {
        ioMin = 0;
        ioMax = 255;
        ioHasExplicit = true;
    }
    if (low.find("ascii") != std::string::npos ||
        low.find("0..127") != std::string::npos ||
        low.find("7-bit") != std::string::npos) {
        ioMin = 0;
        ioMax = 127;
        ioHasExplicit = true;
    }
    if (outSym && (low.find("commutative") != std::string::npos ||
                   low.find("symmetric") != std::string::npos ||
                   low.find("euclidean distance") != std::string::npos ||
                   low.find("dot product") != std::string::npos)) {
        *outSym = true;
    }
    if (outAnti && low.find("antisymmetric") != std::string::npos) {
        *outAnti = true;
    }
    if (outCmp && (low.find("-1, 0, or 1") != std::string::npos ||
                   low.find("-1, 0, 1") != std::string::npos ||
                   low.find("returns 0 if") != std::string::npos ||
                   low.find("negative if") != std::string::npos)) {
        *outCmp = true;
    }
}

void parseDtsSignatures(const std::string& content,
                        std::map<std::string, FunctionDocMeta>& outMeta) {
    std::istringstream iss(content);
    std::string line;
    std::string currentClass;
    std::string pendingComment;

    while (std::getline(iss, line)) {
        std::string trimmed = trimStr(line);
        if (trimmed.rfind("/**", 0) == 0 || trimmed.rfind("*", 0) == 0 || trimmed.rfind("//", 0) == 0) {
            pendingComment += " " + trimmed;
            continue;
        }
        auto classPos = trimmed.find("class ");
        if (classPos != std::string::npos) {
            size_t ns = classPos + 6;
            while (ns < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[ns]))) ++ns;
            size_t ne = ns;
            while (ne < trimmed.size() && (std::isalnum(static_cast<unsigned char>(trimmed[ne])) || trimmed[ne] == '_')) ++ne;
            if (ne > ns) currentClass = trimmed.substr(ns, ne - ns);
        }
        auto ifacePos = trimmed.find("interface ");
        if (ifacePos != std::string::npos) {
            size_t ns = ifacePos + 10;
            while (ns < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[ns]))) ++ns;
            size_t ne = ns;
            while (ne < trimmed.size() && (std::isalnum(static_cast<unsigned char>(trimmed[ne])) || trimmed[ne] == '_')) ++ne;
            if (ne > ns) currentClass = trimmed.substr(ns, ne - ns);
        }
        if (trimmed == "}") {
            currentClass.clear();
            pendingComment.clear();
            continue;
        }

        size_t lp = trimmed.find('(');
        size_t rp = (lp != std::string::npos) ? trimmed.find(')', lp + 1) : std::string::npos;
        if (lp == std::string::npos || rp == std::string::npos || lp == 0) {
            if (!trimmed.empty() && trimmed.back() == ';') pendingComment.clear();
            continue;
        }
        size_t nameEnd = lp;
        while (nameEnd > 0 && (trimmed[nameEnd - 1] == ' ' || trimmed[nameEnd - 1] == '<' || trimmed[nameEnd - 1] == '>')) {
            if (trimmed[nameEnd - 1] == '>') {
                while (nameEnd > 0 && trimmed[nameEnd - 1] != '<') --nameEnd;
                if (nameEnd > 0) --nameEnd;
            } else {
                --nameEnd;
            }
        }
        size_t nameStart = nameEnd;
        while (nameStart > 0 && (std::isalnum(static_cast<unsigned char>(trimmed[nameStart - 1])) ||
                                 trimmed[nameStart - 1] == '_' || trimmed[nameStart - 1] == '$')) {
            --nameStart;
        }
        if (nameStart == nameEnd) continue;
        std::string fnName = trimmed.substr(nameStart, nameEnd - nameStart);
        if (fnName == "if" || fnName == "for" || fnName == "while" || fnName == "switch" ||
            fnName == "catch" || fnName == "constructor" || fnName == "new") {
            pendingComment.clear();
            continue;
        }

        FunctionDocMeta meta;
        meta.name = fnName;
        if (trimmed.rfind("private ", 0) == 0 || trimmed.rfind("protected ", 0) == 0 ||
            pendingComment.find("@private") != std::string::npos ||
            pendingComment.find("@internal") != std::string::npos) {
            meta.isPrivate = true;
        } else {
            meta.isExported = true;
        }
        applyTextDomainRefinements(pendingComment, meta.domainMin, meta.domainMax, meta.hasExplicitRange,
                                   &meta.documentedSymmetric, &meta.documentedAntisymmetric, &meta.documentedCompare);

        std::string paramList = trimmed.substr(lp + 1, rp - (lp + 1));
        size_t start = 0;
        while (start < paramList.size()) {
            size_t comma = paramList.find(',', start);
            if (comma == std::string::npos) comma = paramList.size();
            std::string item = trimStr(paramList.substr(start, comma - start));
            start = comma + 1;
            if (item.empty()) continue;
            size_t colon = item.find(':');
            ParamDocMeta pm;
            if (colon != std::string::npos) {
                pm.name = trimStr(item.substr(0, colon));
                if (!pm.name.empty() && pm.name.back() == '?') {
                    pm.optional = true;
                    pm.name.pop_back();
                }
                pm.type = classifyTypeToken(item.substr(colon + 1));
            } else {
                pm.name = item;
            }
            pm.domainMin = meta.domainMin;
            pm.domainMax = meta.domainMax;
            pm.hasExplicitRange = meta.hasExplicitRange;
            if (pm.name != "this") meta.params.push_back(std::move(pm));
        }

        size_t retColon = trimmed.find(':', rp + 1);
        if (retColon != std::string::npos) {
            std::string retStr = trimStr(trimmed.substr(retColon + 1));
            if (!retStr.empty() && retStr.back() == ';') retStr.pop_back();
            meta.returnType = classifyTypeToken(retStr);
        }

        outMeta[fnName] = meta;
        if (!currentClass.empty()) {
            outMeta[currentClass + "." + fnName] = meta;
        }
        pendingComment.clear();
    }
}

void parseJsDocComments(const std::string& content,
                        std::map<std::string, FunctionDocMeta>& outMeta) {
    size_t pos = 0;
    while (true) {
        size_t cStart = content.find("/**", pos);
        if (cStart == std::string::npos) break;
        size_t cEnd = content.find("*/", cStart + 3);
        if (cEnd == std::string::npos) break;
        std::string comment = content.substr(cStart + 3, cEnd - (cStart + 3));
        pos = cEnd + 2;

        size_t nextLineEnd = content.find('\n', pos);
        if (nextLineEnd != std::string::npos) nextLineEnd = content.find('\n', nextLineEnd + 1);
        std::string after = content.substr(pos, (nextLineEnd == std::string::npos) ? 240 : std::min<size_t>(240, nextLineEnd - pos + 120));

        std::string fnName;
        size_t fnKw = after.find("function ");
        if (fnKw != std::string::npos) {
            size_t ns = fnKw + 9;
            while (ns < after.size() && std::isspace(static_cast<unsigned char>(after[ns]))) ++ns;
            size_t ne = ns;
            while (ne < after.size() && (std::isalnum(static_cast<unsigned char>(after[ne])) || after[ne] == '_')) ++ne;
            if (ne > ns) fnName = after.substr(ns, ne - ns);
        }
        if (fnName.empty()) {
            size_t eqFn = after.find("= function");
            if (eqFn != std::string::npos && eqFn > 0) {
                size_t ne = eqFn;
                while (ne > 0 && std::isspace(static_cast<unsigned char>(after[ne - 1]))) --ne;
                size_t ns = ne;
                while (ns > 0 && (std::isalnum(static_cast<unsigned char>(after[ns - 1])) || after[ns - 1] == '_' || after[ns - 1] == '.')) --ns;
                if (ne > ns) {
                    fnName = after.substr(ns, ne - ns);
                    auto dot = fnName.rfind('.');
                    if (dot != std::string::npos) fnName = fnName.substr(dot + 1);
                }
            }
        }
        if (fnName.empty()) continue;

        FunctionDocMeta& meta = outMeta[fnName];
        if (meta.name.empty()) meta.name = fnName;
        if (comment.find("@private") != std::string::npos ||
            comment.find("@internal") != std::string::npos) {
            meta.isPrivate = true;
        } else if (comment.find("@public") != std::string::npos ||
                   comment.find("@memberOf") != std::string::npos ||
                   comment.find("@memberof") != std::string::npos ||
                   comment.find("@exports") != std::string::npos) {
            meta.isExported = true;
        }
        applyTextDomainRefinements(comment, meta.domainMin, meta.domainMax, meta.hasExplicitRange,
                                   &meta.documentedSymmetric, &meta.documentedAntisymmetric, &meta.documentedCompare);

        size_t pPos = 0;
        while ((pPos = comment.find("@param", pPos)) != std::string::npos) {
            pPos += 6;
            size_t lb = comment.find('{', pPos);
            size_t rb = (lb != std::string::npos) ? comment.find('}', lb + 1) : std::string::npos;
            size_t nl = comment.find('\n', pPos);
            if (lb != std::string::npos && rb != std::string::npos && (nl == std::string::npos || rb < nl)) {
                DocValType pt = classifyTypeToken(comment.substr(lb + 1, rb - (lb + 1)));
                std::string rest = trimStr(comment.substr(rb + 1, (nl == std::string::npos ? comment.size() : nl) - (rb + 1)));
                size_t sp = 0;
                while (sp < rest.size() && !std::isspace(static_cast<unsigned char>(rest[sp]))) ++sp;
                std::string pName = rest.substr(0, sp);
                bool opt = (!pName.empty() && pName.front() == '[');
                if (opt && pName.size() >= 2) pName = pName.substr(1, pName.size() - 2);
                ParamDocMeta pm;
                pm.name = pName;
                pm.type = pt;
                pm.optional = opt;
                pm.domainMin = meta.domainMin;
                pm.domainMax = meta.domainMax;
                pm.hasExplicitRange = meta.hasExplicitRange;
                applyTextDomainRefinements(rest, pm.domainMin, pm.domainMax, pm.hasExplicitRange);
                if (pm.hasExplicitRange) {
                    meta.domainMin = std::max(meta.domainMin, pm.domainMin);
                    meta.domainMax = std::min(meta.domainMax, pm.domainMax);
                    meta.hasExplicitRange = true;
                }
                meta.params.push_back(std::move(pm));
            }
        }
        size_t rPos = comment.find("@return");
        if (rPos != std::string::npos) {
            size_t lb = comment.find('{', rPos);
            size_t rb = (lb != std::string::npos) ? comment.find('}', lb + 1) : std::string::npos;
            if (lb != std::string::npos && rb != std::string::npos && rb - lb < 64) {
                meta.returnType = classifyTypeToken(comment.substr(lb + 1, rb - (lb + 1)));
            }
            std::string retDesc = toLowerAscii(comment.substr(rPos));
            if (retDesc.find("in the range `0` to") != std::string::npos ||
                retDesc.find("in the range 0 to") != std::string::npos ||
                retDesc.find("non-negative") != std::string::npos) {
                meta.hasReturnMin = true;
                meta.returnMin = 0;
            }
        }
    }

    // Scan source lines for ESM/CommonJS export declarations to mark exported functions.
    std::istringstream ess(content);
    std::string eline;
    while (std::getline(ess, eline)) {
        std::string t = trimStr(eline);
        auto markExported = [&](const std::string& id) {
            if (id.empty() || id == "default" || id == "function" || id == "class" ||
                id == "const" || id == "let" || id == "var") {
                return;
            }
            FunctionDocMeta& m = outMeta[id];
            if (m.name.empty()) m.name = id;
            if (!m.isPrivate) m.isExported = true;
        };
        for (const char* kw : {"export function ", "export const ", "export let ", "export var ", "export default function "}) {
            if (t.rfind(kw, 0) == 0) {
                size_t ns = std::strlen(kw);
                while (ns < t.size() && std::isspace(static_cast<unsigned char>(t[ns]))) ++ns;
                size_t ne = ns;
                while (ne < t.size() && (std::isalnum(static_cast<unsigned char>(t[ne])) || t[ne] == '_' || t[ne] == '$')) ++ne;
                if (ne > ns) markExported(t.substr(ns, ne - ns));
            }
        }
        if (t.rfind("export {", 0) == 0 || t.rfind("export{", 0) == 0) {
            size_t lb = t.find('{');
            size_t rb = t.find('}', lb + 1);
            if (lb != std::string::npos && rb != std::string::npos) {
                std::string list = t.substr(lb + 1, rb - (lb + 1));
                size_t s = 0;
                while (s < list.size()) {
                    size_t c = list.find(',', s);
                    if (c == std::string::npos) c = list.size();
                    std::string item = trimStr(list.substr(s, c - s));
                    s = c + 1;
                    auto asPos = item.find(" as ");
                    if (asPos != std::string::npos) {
                        markExported(trimStr(item.substr(0, asPos)));
                        markExported(trimStr(item.substr(asPos + 4)));
                    } else {
                        markExported(item);
                    }
                }
            }
        }
        for (const char* cjs : {"exports.", "module.exports."}) {
            auto cpos = t.find(cjs);
            if (cpos != std::string::npos) {
                size_t ns = cpos + std::strlen(cjs);
                size_t ne = ns;
                while (ne < t.size() && (std::isalnum(static_cast<unsigned char>(t[ne])) || t[ne] == '_' || t[ne] == '$')) ++ne;
                if (ne > ns) markExported(t.substr(ns, ne - ns));
            }
        }
    }
}

}  // namespace

const char* docValTypeName(DocValType t) {
    switch (t) {
        case DocValType::Unknown: return "unknown";
        case DocValType::Number: return "number";
        case DocValType::Integer: return "int32";
        case DocValType::String: return "string(<=8)";
        case DocValType::Boolean: return "boolean";
        case DocValType::Array: return "array(<=8)";
        case DocValType::Object: return "object";
        case DocValType::Any: return "any";
    }
    return "unknown";
}

bool discoverPackageAuditTarget(const std::string& targetPath,
                                std::string& outPkgName,
                                std::string& outPkgVersion,
                                std::vector<std::string>& outEntryFiles,
                                std::map<std::string, FunctionDocMeta>& outDocMeta,
                                std::string& outError) {
    outEntryFiles.clear();
    outDocMeta.clear();
    std::error_code ec;
    fs::path root(targetPath);
    if (!fs::exists(root, ec)) {
        outError = "target path does not exist: " + targetPath;
        return false;
    }

    if (fs::is_regular_file(root, ec)) {
        const fs::path canonFile = fs::canonical(root, ec);
        if (ec) {
            outError = "cannot canonicalize target file: " + targetPath;
            return false;
        }
        const fs::path canonDir = canonFile.parent_path();
        outPkgName = canonFile.stem().string();
        outPkgVersion = "local";
        outEntryFiles.push_back(canonFile.generic_string());
        std::string src = readFileString(canonFile);
        parseJsDocComments(src, outDocMeta);
        fs::path dts = canonFile;
        dts.replace_extension(".d.ts");
        fs::path canonDts;
        if (isPathWithinRoot(canonDir, dts, canonDts) && fs::is_regular_file(canonDts, ec)) {
            parseDtsSignatures(readFileString(canonDts), outDocMeta);
        }
        return true;
    }

    if (!fs::is_directory(root, ec)) {
        outError = "target path is neither a regular file nor a directory: " + targetPath;
        return false;
    }
    const fs::path canonRoot = fs::canonical(root, ec);
    if (ec) {
        outError = "cannot canonicalize target directory: " + targetPath;
        return false;
    }

    outPkgName = canonRoot.filename().string();
    outPkgVersion = "0.0.0";
    fs::path pkgJsonPath = canonRoot / "package.json";
    fs::path canonPkgJson;
    std::vector<std::string> candidateRelPaths;
    if (isPathWithinRoot(canonRoot, pkgJsonPath, canonPkgJson) && fs::is_regular_file(canonPkgJson, ec)) {
        std::string pkgText = readFileString(canonPkgJson);
        std::string n = extractJsonStringField(pkgText, "name");
        std::string v = extractJsonStringField(pkgText, "version");
        if (!n.empty()) outPkgName = n;
        if (!v.empty()) outPkgVersion = v;

        for (const char* field : {"module", "jsnext:main", "import", "main", "browser"}) {
            std::string rel = extractJsonStringField(pkgText, field);
            if (isSafeRelativePackagePath(rel)) candidateRelPaths.push_back(rel);
        }
        for (const char* tfield : {"types", "typings"}) {
            std::string trel = extractJsonStringField(pkgText, tfield);
            if (isSafeRelativePackagePath(trel)) {
                fs::path canonTp;
                if (isPathWithinRoot(canonRoot, canonRoot / trel, canonTp) && fs::is_regular_file(canonTp, ec)) {
                    parseDtsSignatures(readFileString(canonTp), outDocMeta);
                }
            }
        }
    }

    static const char* const kFallbackEntries[] = {
        "esm/index.js", "src/index.js", "dist/index.mjs", "dist/index.js",
        "lib/index.js", "index.mjs", "index.js"
    };
    for (const char* fb : kFallbackEntries) candidateRelPaths.push_back(fb);

    auto addFileIfContained = [&](const fs::path& p) {
        fs::path canonP;
        if (!isPathWithinRoot(canonRoot, p, canonP) || !fs::is_regular_file(canonP, ec)) return;
        std::string s = canonP.generic_string();
        if (std::find(outEntryFiles.begin(), outEntryFiles.end(), s) == outEntryFiles.end()) {
            outEntryFiles.push_back(s);
        }
    };

    for (const std::string& rel : candidateRelPaths) {
        if (!isSafeRelativePackagePath(rel)) continue;
        fs::path canonCand;
        if (!isPathWithinRoot(canonRoot, canonRoot / rel, canonCand)) continue;
        if (fs::is_directory(canonCand, ec)) {
            addFileIfContained(canonCand / "index.js");
            addFileIfContained(canonCand / "index.mjs");
        } else {
            addFileIfContained(canonCand);
        }
    }

    // Also scan sub-modules in esm/ or src/ or root if the package is a multi-module directory.
    for (const char* subdir : {"esm", "src", "."}) {
        fs::path sd = (std::string(subdir) == ".") ? canonRoot : (canonRoot / subdir);
        fs::path canonSd;
        if (!isPathWithinRoot(canonRoot, sd, canonSd) || !fs::is_directory(canonSd, ec)) continue;
        std::vector<fs::path> dirFiles;
        std::error_code iterEc;
        for (fs::directory_iterator it(canonSd, iterEc), end; !iterEc && it != end; it.increment(iterEc)) {
            std::error_code entryEc;
            fs::path canonEntry;
            if (!isPathWithinRoot(canonRoot, it->path(), canonEntry) || !fs::is_regular_file(canonEntry, entryEc)) {
                continue;
            }
            std::string ext = it->path().extension().string();
            std::string fname = it->path().filename().string();
            if (fname.find(".min.") != std::string::npos || fname.find(".test.") != std::string::npos ||
                fname.find(".spec.") != std::string::npos || fname.find("rollup") != std::string::npos ||
                fname.find("webpack") != std::string::npos || fname.find("gulpfile") != std::string::npos) {
                continue;
            }
            if (fname.size() > 5 && fname.substr(fname.size() - 5) == ".d.ts") {
                parseDtsSignatures(readFileString(canonEntry), outDocMeta);
                continue;
            }
            if (ext == ".js" || ext == ".mjs") {
                dirFiles.push_back(canonEntry);
            }
        }
        std::sort(dirFiles.begin(), dirFiles.end());
        for (const auto& df : dirFiles) {
            if (outEntryFiles.size() < 16) addFileIfContained(df);
        }
    }

    for (const std::string& ef : outEntryFiles) {
        parseJsDocComments(readFileString(ef), outDocMeta);
    }

    if (outEntryFiles.empty()) {
        outError = "no JS entry files found in: " + targetPath;
        return false;
    }
    return true;
}

std::string PackageAuditReport::renderText() const {
    std::ostringstream os;
    os << "=== bronze audit: " << packageName << "@" << packageVersion;
    if (isDiffMode) os << " (diff -> " << secondEntryPath << ")";
    os << " ===\n";
    if (loadFailed) {
        os << "ERROR: " << (loadError.empty() ? std::string("failed to load audit target") : loadError) << "\n";
    }
    double pct = (totalPublicFunctions > 0)
                     ? (100.0 * static_cast<double>(analyzedFunctions) / static_cast<double>(totalPublicFunctions))
                     : 0.0;
    os << "Analyzed functions: " << analyzedFunctions << " / " << totalPublicFunctions
       << " (" << static_cast<int>(pct + 0.5) << "%)\n";
    os << "Verdicts: EQUIVALENT=" << equivalentCount
       << ", BOUNDED=" << boundedCount
       << ", COUNTEREXAMPLE=" << counterexampleCount
       << ", PRECONDITION=" << preconditionBucketCount
       << ", UNKNOWN=" << unknownCount << "\n";

    if (!unknownReasons.empty()) {
        os << "Unknown reasons:\n";
        for (const auto& [reason, cnt] : unknownReasons) {
            os << "  [" << cnt << "x] " << reason << "\n";
        }
    }
    for (const auto& c : checks) {
        if (c.inPreconditionBucket) continue;
        os << "  " << c.functionName << " [" << c.propertyKind << "] "
           << c.formalProperty << " -> " << equivStatusTag(c.status);
        if (c.status == EquivStatus::Bounded && c.bounds.hasBounds()) {
            os << " (loop<=" << c.bounds.maxLoopIterations
               << ", arrayLen<=" << c.bounds.maxArrayLength
               << ", stringLen<=" << c.bounds.maxStringLength << ")";
        } else if (c.status == EquivStatus::Counterexample) {
            os << " (";
            for (size_t i = 0; i < c.counterexampleArgs.size(); ++i) {
                if (i > 0) os << ", ";
                std::string pn = (i < c.paramNames.size()) ? c.paramNames[i] : ("arg_" + std::to_string(i));
                os << pn << "=" << c.counterexampleArgs[i];
            }
            os << " => expected=" << (c.oldThrows ? std::string("throws") : std::to_string(c.expectedValue))
               << ", actual=" << (c.newThrows ? std::string("throws") : std::to_string(c.actualValue)) << ")";
        } else if (c.status == EquivStatus::Unknown && !c.detail.empty()) {
            os << " (" << c.detail << ")";
        }
        os << "\n";
    }
    if (internalHelperCount > 0) {
        os << "Internal helpers (reported separately): " << internalAnalyzedCount
           << " / " << internalHelperCount << " analyzed, COUNTEREXAMPLE="
           << internalCounterexampleCount << "\n";
        for (const auto& c : internalChecks) {
            if (c.status != EquivStatus::Counterexample) continue;
            os << "  [internal-helper] " << c.functionName << " [" << c.propertyKind << "] "
               << c.formalProperty << " -> COUNTEREXAMPLE (";
            for (size_t i = 0; i < c.counterexampleArgs.size(); ++i) {
                if (i > 0) os << ", ";
                std::string pn = (i < c.paramNames.size()) ? c.paramNames[i] : ("arg_" + std::to_string(i));
                os << pn << "=" << c.counterexampleArgs[i];
            }
            os << " => expected=" << (c.oldThrows ? std::string("throws") : std::to_string(c.expectedValue))
               << ", actual=" << (c.newThrows ? std::string("throws") : std::to_string(c.actualValue)) << ")\n";
        }
    }
    return os.str();
}

std::string PackageAuditReport::renderJson() const {
    std::ostringstream os;
    os << "{\"package\":\"" << jsonEscapeStr(packageName) << "\","
       << "\"version\":\"" << jsonEscapeStr(packageVersion) << "\","
       << "\"entry\":\"" << jsonEscapeStr(entryPath) << "\","
       << "\"diffMode\":" << (isDiffMode ? "true" : "false") << ","
       << "\"loadFailed\":" << (loadFailed ? "true" : "false") << ","
       << "\"loadError\":\"" << jsonEscapeStr(loadError) << "\","
       << "\"totalPublicFunctions\":" << totalPublicFunctions << ","
       << "\"analyzedFunctions\":" << analyzedFunctions << ","
       << "\"equivalentCount\":" << equivalentCount << ","
       << "\"boundedCount\":" << boundedCount << ","
       << "\"counterexampleCount\":" << counterexampleCount << ","
       << "\"preconditionBucketCount\":" << preconditionBucketCount << ","
       << "\"unknownCount\":" << unknownCount << ","
       << "\"internalHelperCount\":" << internalHelperCount << ","
       << "\"internalAnalyzedCount\":" << internalAnalyzedCount << ","
       << "\"internalCounterexampleCount\":" << internalCounterexampleCount << ","
       << "\"unknownReasons\":{";
    bool firstR = true;
    for (const auto& [reason, cnt] : unknownReasons) {
        if (!firstR) os << ",";
        firstR = false;
        os << "\"" << jsonEscapeStr(reason) << "\":" << cnt;
    }
    os << "},\"checks\":[";
    for (size_t i = 0; i < checks.size(); ++i) {
        if (i > 0) os << ",";
        const auto& c = checks[i];
        os << "{\"function\":\"" << jsonEscapeStr(c.functionName) << "\","
           << "\"kind\":\"" << jsonEscapeStr(c.propertyKind) << "\","
           << "\"property\":\"" << jsonEscapeStr(c.formalProperty) << "\","
           << "\"status\":\"" << equivStatusTag(c.status) << "\","
           << "\"smtCertified\":" << (c.smtCertified ? "true" : "false") << ","
           << "\"preconditionBucket\":" << (c.inPreconditionBucket ? "true" : "false") << ","
           << "\"detail\":\"" << jsonEscapeStr(c.detail) << "\"";
        if (c.status == EquivStatus::Bounded || c.bounds.hasBounds()) {
            os << ",\"bounds\":{\"loopTripCount\":" << c.bounds.maxLoopIterations
               << ",\"arrayLength\":" << c.bounds.maxArrayLength
               << ",\"stringLength\":" << c.bounds.maxStringLength << "}";
        }
        if (c.status == EquivStatus::Counterexample) {
            os << ",\"counterexample\":{\"paramNames\":[";
            for (size_t j = 0; j < c.paramNames.size(); ++j) {
                if (j > 0) os << ",";
                os << "\"" << jsonEscapeStr(c.paramNames[j]) << "\"";
            }
            os << "],\"args\":[";
            for (size_t j = 0; j < c.counterexampleArgs.size(); ++j) {
                if (j > 0) os << ",";
                os << c.counterexampleArgs[j];
            }
            os << "],\"expected\":" << c.expectedValue
               << ",\"actual\":" << c.actualValue
               << ",\"oldThrows\":" << (c.oldThrows ? "true" : "false")
               << ",\"newThrows\":" << (c.newThrows ? "true" : "false") << "}";
        }
        os << "}";
    }
    os << "],\"internalChecks\":[";
    for (size_t i = 0; i < internalChecks.size(); ++i) {
        if (i > 0) os << ",";
        const auto& c = internalChecks[i];
        os << "{\"function\":\"" << jsonEscapeStr(c.functionName) << "\","
           << "\"kind\":\"" << jsonEscapeStr(c.propertyKind) << "\","
           << "\"property\":\"" << jsonEscapeStr(c.formalProperty) << "\","
           << "\"status\":\"" << equivStatusTag(c.status) << "\","
           << "\"smtCertified\":" << (c.smtCertified ? "true" : "false") << ","
           << "\"detail\":\"" << jsonEscapeStr(c.detail) << "\"";
        if (c.status == EquivStatus::Counterexample) {
            os << ",\"counterexample\":{\"paramNames\":[";
            for (size_t j = 0; j < c.paramNames.size(); ++j) {
                if (j > 0) os << ",";
                os << "\"" << jsonEscapeStr(c.paramNames[j]) << "\"";
            }
            os << "],\"args\":[";
            for (size_t j = 0; j < c.counterexampleArgs.size(); ++j) {
                if (j > 0) os << ",";
                os << c.counterexampleArgs[j];
            }
            os << "],\"expected\":" << c.expectedValue
               << ",\"actual\":" << c.actualValue
               << ",\"oldThrows\":" << (c.oldThrows ? "true" : "false")
               << ",\"newThrows\":" << (c.newThrows ? "true" : "false") << "}";
        }
        os << "}";
    }
    os << "]}\n";
    return os.str();
}

bool isAuditPathWithinRoot(const std::string& rootDir, const std::string& candidatePath) {
    std::error_code ec;
    const fs::path canonRoot = fs::canonical(fs::path(rootDir), ec);
    if (ec) return false;
    fs::path unused;
    return isPathWithinRoot(canonRoot, fs::path(candidatePath), unused);
}

bool areMorphologicalInverseNames(std::string_view encFull, std::string_view decFull) {
    if (encFull == decFull) return false;
    auto owner = [](std::string_view s) {
        auto d = s.rfind('.');
        return (d == std::string_view::npos) ? std::string_view{} : s.substr(0, d);
    };
    auto shortN = [](std::string_view s) {
        auto d = s.rfind('.');
        return (d == std::string_view::npos) ? s : s.substr(d + 1);
    };
    if (owner(encFull) != owner(decFull)) return false;
    std::string a(shortN(encFull)), b(shortN(decFull));
    std::string la = toLowerAscii(a), lb = toLowerAscii(b);
    if (la.rfind("encode", 0) == 0 && lb.rfind("decode", 0) == 0 && la.substr(6) == lb.substr(6)) return true;
    if (a.size() > 2 && b.size() > 4 && a.rfind("to", 0) == 0 && b.rfind("from", 0) == 0 &&
        (std::isupper(static_cast<unsigned char>(a[2])) || a[2] == '_') && a.substr(2) == b.substr(4)) {
        return true;
    }
    if (la.size() >= 3 && (lb == "un" + la || lb == "de" + la)) return true;
    auto toPosA = a.find("To"), toPosB = b.find("To");
    if (toPosA != std::string::npos && toPosA > 0 && toPosA + 2 < a.size() &&
        toPosB != std::string::npos && toPosB > 0 && toPosB + 2 < b.size()) {
        std::string ax = toLowerAscii(a.substr(0, toPosA)), ay = toLowerAscii(a.substr(toPosA + 2));
        std::string bx = toLowerAscii(b.substr(0, toPosB)), by = toLowerAscii(b.substr(toPosB + 2));
        if (ax == by && ay == bx && ax != ay) return true;
    }
    return false;
}

bool areSiblingAgreementNames(std::string_view aFull, std::string_view bFull) {
    if (aFull >= bFull) return false;
    auto dA = aFull.rfind('.'), dB = bFull.rfind('.');
    if (((dA == std::string_view::npos) ? std::string_view{} : aFull.substr(0, dA)) !=
        ((dB == std::string_view::npos) ? std::string_view{} : bFull.substr(0, dB))) {
        return false;
    }
    std::string a = toLowerAscii(dA == std::string_view::npos ? aFull : aFull.substr(dA + 1));
    std::string b = toLowerAscii(dB == std::string_view::npos ? bFull : bFull.substr(dB + 1));
    for (const char* sfx : {"sync", "fast", "slow", "fallback", "alt", "ref"}) {
        if (b == a + sfx || a == b + sfx) return true;
    }
    return false;
}

int runAuditCli(int argc, char** argv, std::ostream& out, std::ostream& err) {
    bool diffMode = false;
    bool jsonOutput = false;
    std::string fnFilter;
    std::vector<std::string> positional;
    std::vector<modules::ModuleRoot> moduleRoots;
    std::string importMapPath;

    auto addModuleRoot = [&](const std::string& val) -> bool {
        auto eq = val.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= val.size()) {
            err << "error: invalid --module-root (expected <prefix>=<dir>): " << val << "\n";
            return false;
        }
        moduleRoots.push_back({val.substr(0, eq), val.substr(eq + 1)});
        return true;
    };

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--diff") diffMode = true;
        else if (arg == "--json") jsonOutput = true;
        else if (arg == "--fn") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0' || argv[i + 1][0] == '-') {
                err << "error: --fn requires a non-empty function name\n";
                return 1;
            }
            fnFilter = argv[++i];
        } else if (arg.rfind("--fn=", 0) == 0) {
            fnFilter = arg.substr(5);
            if (fnFilter.empty() || fnFilter[0] == '-') {
                err << "error: --fn requires a non-empty function name\n";
                return 1;
            }
        } else if (arg == "--module-root") {
            if (i + 1 >= argc) { err << "error: --module-root requires <prefix>=<dir>\n"; return 1; }
            if (!addModuleRoot(argv[++i])) return 1;
        } else if (arg.rfind("--module-root=", 0) == 0) {
            if (!addModuleRoot(arg.substr(14))) return 1;
        } else if (arg == "--import-map") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0' || argv[i + 1][0] == '-') {
                err << "error: --import-map requires a non-empty path\n";
                return 1;
            }
            importMapPath = argv[++i];
        } else if (arg.rfind("--import-map=", 0) == 0) {
            importMapPath = arg.substr(13);
            if (importMapPath.empty() || importMapPath[0] == '-') {
                err << "error: --import-map requires a non-empty path\n";
                return 1;
            }
        } else if (!arg.empty() && arg[0] != '-') {
            positional.push_back(arg);
        } else {
            err << "error: unknown audit option: " << arg << "\n";
            return 1;
        }
    }

    auto exitCodeFor = [&](const PackageAuditReport& rep) -> int {
        if (rep.loadFailed || rep.counterexampleCount > 0) return 1;
        if (!fnFilter.empty() && rep.totalPublicFunctions == 0 && rep.internalHelperCount == 0) return 1;
        return 0;
    };

    if (diffMode) {
        if (positional.size() != 2) {
            err << "usage: bronze audit --diff <old_dir_or_file> <new_dir_or_file> [--json] [--fn <name>]\n";
            return 1;
        }
        PackageAuditReport rep = auditPackageDiff(positional[0], positional[1], fnFilter, moduleRoots, importMapPath);
        out << (jsonOutput ? rep.renderJson() : rep.renderText());
        return exitCodeFor(rep);
    }

    if (positional.size() != 1) {
        err << "usage: bronze audit <pkg_dir_or_file> [--json] [--fn <name>]\n";
        return 1;
    }
    PackageAuditReport rep = auditPackage(positional[0], fnFilter, moduleRoots, importMapPath);
    out << (jsonOutput ? rep.renderJson() : rep.renderText());
    return exitCodeFor(rep);
}

}  // namespace bronze::check

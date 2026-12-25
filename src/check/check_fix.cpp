#include "check/check_fix.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

#include "lex/lexer.h"
#include "lower/lower.h"
#include "support/suggest.h"
#include "types/infer.h"

namespace bronze::check {

namespace {

namespace fs = std::filesystem;

constexpr int kMaxRounds = 200;

// Members of the language's own objects, those with names long enough to be
// told from a program's own.
constexpr std::string_view kBuiltinMembers[] = {
    "length", "prototype", "constructor", "toString", "valueOf", "hasOwnProperty", "isPrototypeOf",
    "propertyIsEnumerable", "toLocaleString",
    // Array and typed arrays
    "concat", "copyWithin", "entries", "every", "fill", "filter", "find", "findIndex", "findLast", "findLastIndex",
    "flat", "flatMap", "forEach", "includes", "indexOf", "join", "lastIndexOf", "push", "reduce", "reduceRight",
    "reverse", "shift", "slice", "some", "sort", "splice", "toReversed", "toSorted", "toSpliced", "unshift", "values",
    "isArray", "subarray", "byteLength", "byteOffset", "BYTES_PER_ELEMENT",
    // String
    "charAt", "charCodeAt", "codePointAt", "endsWith", "localeCompare", "match", "matchAll", "normalize", "padEnd",
    "padStart", "repeat", "replace", "replaceAll", "search", "split", "startsWith", "substring", "toLowerCase",
    "toUpperCase", "trim", "trimEnd", "trimStart", "fromCharCode", "fromCodePoint",
    // Object and Reflect
    "assign", "create", "defineProperties", "defineProperty", "freeze", "fromEntries", "getOwnPropertyDescriptor",
    "getOwnPropertyDescriptors", "getOwnPropertyNames", "getOwnPropertySymbols", "getPrototypeOf", "groupBy", "hasOwn",
    "isExtensible", "isFrozen", "isSealed", "preventExtensions", "seal", "setPrototypeOf", "construct", "ownKeys",
    "deleteProperty",
    // Function, Promise, collections
    "apply", "bind", "call", "then", "catch", "finally", "allSettled", "race", "reject", "resolve", "withResolvers",
    "clear", "delete", "isSubsetOf", "isSupersetOf", "isDisjointFrom", "symmetricDifference", "intersection",
    "difference", "union",
    // Number and Math
    "toFixed", "toPrecision", "toExponential", "isFinite", "isInteger", "isSafeInteger", "parseFloat", "parseInt",
    "MAX_SAFE_INTEGER", "MIN_SAFE_INTEGER", "MAX_VALUE", "MIN_VALUE", "POSITIVE_INFINITY", "NEGATIVE_INFINITY",
    "EPSILON", "floor", "ceil", "round", "trunc", "random", "sqrt", "cbrt", "hypot", "atan2", "sign", "clz32", "imul",
    "fround", "log10", "log2", "log1p", "expm1",
    // Date, RegExp, JSON, symbols
    "getFullYear", "getMonth", "getHours", "getMinutes", "getSeconds", "getMilliseconds", "getTime",
    "getTimezoneOffset", "setFullYear", "setMonth", "setHours", "setMinutes", "setSeconds", "setMilliseconds",
    "toISOString", "toLocaleDateString", "toLocaleTimeString", "lastIndex", "stringify", "parse", "asyncIterator",
    "iterator",
};

bool isInPackage(std::string_view name) { return name.find("node_modules") != std::string_view::npos; }

struct FileTokens {
    std::vector<Token> tokens;
    bool whole = false;
};

FileTokens tokensOf(const SourceBuffer& buffer) {
    const std::string extension = fs::path(std::string(buffer.name())).extension().string();
    const bool typescript = extension == ".ts" || extension == ".tsx" || extension == ".mts" || extension == ".cts";
    DiagnosticSink quiet;
    FileTokens out;
    out.tokens = Lexer(buffer, quiet).setJsx(extension == ".jsx" || extension == ".tsx", typescript).lex();
    out.whole = !quiet.hasErrors();
    return out;
}

// The tokens inside a span.
std::pair<size_t, size_t> tokensIn(const std::vector<Token>& tokens, Span span) {
    const auto first = std::lower_bound(tokens.begin(), tokens.end(), span.begin,
                                        [](const Token& t, uint32_t at) { return t.span.begin < at; });
    auto last = first;
    while (last != tokens.end() && last->kind != TokenKind::EndOfFile && last->span.end <= span.end) ++last;
    return {static_cast<size_t>(first - tokens.begin()), static_cast<size_t>(last - tokens.begin())};
}

bool sameTokens(const std::vector<Token>& tokens, size_t a, size_t b, size_t count) {
    if (a + count > tokens.size() || b + count > tokens.size()) return false;
    for (size_t i = 0; i < count; ++i) {
        if (tokens[a + i].text != tokens[b + i].text) return false;
    }
    return true;
}

bool isWord(const Token& t) {
    return t.kind == TokenKind::Identifier ||
           (t.kind >= TokenKind::KwBreak && t.kind <= TokenKind::KwWhile);
}

bool isAssignment(TokenKind k) {
    return k == TokenKind::Assign || k == TokenKind::PlusPlus || k == TokenKind::MinusMinus ||
           (k >= TokenKind::PlusAssign && k <= TokenKind::PercentAssign) ||
           (k >= TokenKind::AmpAssign && k <= TokenKind::GreaterGreaterGreaterAssign) ||
           k == TokenKind::StarStarAssign || k == TokenKind::PipePipeAssign || k == TokenKind::AmpAmpAssign ||
           k == TokenKind::QuestionQuestionAssign;
}

bool isDot(TokenKind k) { return k == TokenKind::Dot || k == TokenKind::QuestionDot; }

// `object[index]`, the tokens [first, last): where the index begins, or 0.
size_t indexStart(const std::vector<Token>& tokens, size_t first, size_t last) {
    if (last < first + 4 || tokens[last - 1].kind != TokenKind::RBracket) return 0;
    int depth = 0;
    for (size_t i = last; i-- > first;) {
        if (tokens[i].kind == TokenKind::RBracket) ++depth;
        if (tokens[i].kind == TokenKind::LBracket && --depth == 0) return i > first ? i + 1 : 0;
    }
    return 0;
}

// The `<=` of the nearest `index <= object.length` before the access, in the
// parentheses of a `for` or a `while`.
std::optional<SourceFix> loopBound(const std::vector<Token>& tokens, size_t first, size_t index, size_t last) {
    const size_t objectCount = index - 1 - first;
    const size_t indexCount = last - 1 - index;
    for (size_t i = first; i-- > indexCount;) {
        if (tokens[i].kind != TokenKind::LessEqual) continue;
        const size_t object = i + 1;
        const size_t dot = object + objectCount;
        if (dot + 1 >= tokens.size() || !sameTokens(tokens, i - indexCount, index, indexCount) ||
            !sameTokens(tokens, object, first, objectCount) || tokens[dot].kind != TokenKind::Dot ||
            tokens[dot + 1].text != "length") {
            continue;
        }
        // `length - 1` after it is another bound.
        const TokenKind after = dot + 2 < tokens.size() ? tokens[dot + 2].kind : TokenKind::EndOfFile;
        if (after != TokenKind::Semicolon && after != TokenKind::RParen && after != TokenKind::AmpAmp) return std::nullopt;
        SourceFix fix;
        fix.file = tokens[i].span.file;
        fix.begin = tokens[i].span.begin;
        fix.end = tokens[i].span.end;
        fix.text = "<";
        fix.what = "'<=' to '<' in the loop's test";
        return fix;
    }
    return std::nullopt;
}

std::optional<SourceFix> boundsFix(const std::vector<Token>& tokens, const BugFinding& finding) {
    const auto [first, last] = tokensIn(tokens, finding.span);
    const size_t index = indexStart(tokens, first, last);
    if (index == 0) return std::nullopt;
    if (finding.message.find("loop bound uses '<='") != std::string::npos) return loopBound(tokens, first, index, last);
    // `a[a.length]`, read.
    const size_t objectCount = index - 1 - first;
    if (last - 1 - index != objectCount + 2 || !sameTokens(tokens, first, index, objectCount) ||
        tokens[last - 2].text != "length" || (last < tokens.size() && isAssignment(tokens[last].kind))) {
        return std::nullopt;
    }
    SourceFix fix;
    fix.file = finding.span.file;
    fix.begin = fix.end = tokens[last - 2].span.end;
    fix.text = " - 1";
    fix.what = "the last index is the length less one";
    return fix;
}

// Whether the two differ by more than a letter at the end: `flag` and `flags`
// are two names, not one misspelt.
bool differsInside(const std::string& name, const std::string& meant) {
    const size_t shorter = std::min(name.size(), meant.size());
    if (name.size() != meant.size()) return name.compare(0, shorter, meant, 0, shorter) != 0;
    // `clientX` and `clientY`, `log2` and `log1`.
    return name.compare(0, shorter - 1, meant, 0, shorter - 1) != 0;
}

// A slip of the fingers: letters swapped, one dropped or doubled, or a wrong
// case. One letter in place of another makes other words (`filler`, `filter`),
// which may be fields of data the program only reads.
bool isSlip(const std::string& name, const std::string& meant) {
    if (name.size() < 5) return false;
    std::string a = lowerAscii(name);
    std::string b = lowerAscii(meant);
    if (editDistance(a, b, 1) > 1) return false;
    if (a.size() != b.size()) return true;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    return a == b;
}

bool hasDigit(std::string_view s) { return s.find_first_of("0123456789") != std::string_view::npos; }

std::string readWhole(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream all;
    all << in.rdbuf();
    return all.str();
}

struct Checked {
    SourceSet sources;
    DiagnosticSink errors;
    CheckReport report;
    std::vector<MisspeltMember> misspelt;
    bool loaded = false;
};

void checkProgram(Checked& c, const std::string& path, const std::vector<modules::ModuleRoot>& roots,
                  const std::string& importMap) {
    modules::ModuleOptions options;
    options.moduleRoots = roots;
    options.importMapPath = importMap;
    const auto module = modules::loadProgram(path, c.sources, c.errors, options);
    if (!module || c.errors.hasErrors()) return;
    c.loaded = true;
    DiagnosticSink quiet;
    const auto inferred = types::inferModule(*module, quiet);
    std::optional<il::Module> lowered;
    if (inferred) lowered = lower::lowerModule(*module, quiet, &*inferred, nullptr, &c.sources);
    c.report = checkModule(*module, inferred ? &*inferred : nullptr, lowered ? &*lowered : nullptr, nullptr, false);
    c.misspelt = misspeltMembers(c.sources);
}

}  // namespace

std::vector<MisspeltMember> misspeltMembers(const SourceSet& sources) {
    std::vector<FileTokens> files;
    std::set<std::string_view> known;  // whatever is a name for more than a member read
    std::map<std::string_view, uint32_t> reads;
    for (size_t f = 0; f < sources.size(); ++f) {
        files.push_back(tokensOf(sources.at(static_cast<uint16_t>(f))));
        const std::vector<Token>& tokens = files.back().tokens;
        for (size_t i = 0; i < tokens.size(); ++i) {
            const Token& t = tokens[i];
            if (t.kind == TokenKind::StringLiteral && t.text.size() > 2) {
                known.insert(t.text.substr(1, t.text.size() - 2));
            } else if (t.kind == TokenKind::JsxName) {
                known.insert(t.text);
            } else if (isWord(t)) {
                const bool read = i > 0 && isDot(tokens[i - 1].kind) &&
                                  (i + 1 == tokens.size() || !isAssignment(tokens[i + 1].kind));
                if (read) ++reads[t.text];
                else known.insert(t.text);
            }
        }
    }
    const std::set<std::string_view> builtins(std::begin(kBuiltinMembers), std::end(kBuiltinMembers));

    std::vector<MisspeltMember> out;
    for (size_t f = 0; f < files.size(); ++f) {
        if (!files[f].whole || isInPackage(sources.at(static_cast<uint16_t>(f)).name())) continue;
        const std::vector<Token>& tokens = files[f].tokens;
        for (size_t i = 1; i < tokens.size(); ++i) {
            const Token& t = tokens[i];
            if (!isWord(t) || !isDot(tokens[i - 1].kind) || known.count(t.text) != 0 || builtins.count(t.text) != 0 ||
                hasDigit(t.text)) {
                continue;
            }
            MisspeltMember m;
            m.span = t.span;
            m.span.file = static_cast<uint16_t>(f);
            m.name = std::string(t.text);
            Suggestion builtin(t.text);
            for (const std::string_view b : builtins) builtin.offer(b);
            m.meant = builtin.found();
            m.builtin = !m.meant.empty() && differsInside(m.name, m.meant) && isSlip(m.name, m.meant);
            if (!m.builtin) {
                // A name the program has for a member, written otherwise once.
                m.meant.clear();
                if (reads[t.text] == 1) {
                    Suggestion own(t.text);
                    for (const auto& [name, count] : reads) {
                        if (known.count(name) != 0) own.offer(name);
                    }
                    m.meant = own.found();
                }
                if (m.meant.empty() || !differsInside(m.name, m.meant)) continue;
            }
            out.push_back(std::move(m));
        }
    }
    return out;
}

std::string renderMisspelt(const SourceSet& sources, const std::vector<MisspeltMember>& found) {
    std::string out;
    for (const MisspeltMember& m : found) {
        const SourceBuffer& buffer = sources.at(m.span.file);
        const SourceBuffer::LineCol at = buffer.lineCol(m.span.begin);
        out += std::string(buffer.name()) + ":" + std::to_string(at.line) + ":" + std::to_string(at.column) +
               ": warning: [misspelt] nothing gives a member '" + m.name + "': did you mean '" + m.meant + "'?\n";
    }
    return out;
}

std::vector<SourceFix> fixesFor(const SourceSet& sources, const CheckReport& report,
                                const std::vector<MisspeltMember>& misspelt) {
    std::vector<SourceFix> out;
    std::map<uint16_t, FileTokens> files;
    for (const BugFinding& finding : report.findings) {
        if (finding.kind != BugKind::OutOfBounds || finding.span.file >= sources.size()) continue;
        const auto [it, added] = files.try_emplace(finding.span.file);
        if (added) it->second = tokensOf(sources.at(finding.span.file));
        if (!it->second.whole) continue;
        if (std::optional<SourceFix> fix = boundsFix(it->second.tokens, finding)) out.push_back(std::move(*fix));
    }
    for (const MisspeltMember& m : misspelt) {
        if (!m.builtin) continue;
        SourceFix fix;
        fix.file = m.span.file;
        fix.begin = m.span.begin;
        fix.end = m.span.end;
        fix.text = m.meant;
        fix.what = "'" + m.name + "' to '" + m.meant + "'";
        out.push_back(std::move(fix));
    }
    return out;
}

std::optional<SourceFix> fixForImport(const SourceSet& sources, const Diagnostic& error) {
    if (error.severity != Severity::Error || error.span.file >= sources.size() ||
        error.message.find("does not guess an extension") == std::string::npos) {
        return std::nullopt;
    }
    const SourceBuffer& buffer = sources.at(error.span.file);
    const FileTokens file = tokensOf(buffer);
    if (!file.whole) return std::nullopt;
    const auto [first, last] = tokensIn(file.tokens, error.span);
    const fs::path folder = fs::path(std::string(buffer.name())).parent_path();
    for (size_t i = first; i < last; ++i) {
        const Token& t = file.tokens[i];
        if (t.kind != TokenKind::StringLiteral || t.text.size() < 3) continue;
        const std::string specifier(t.text.substr(1, t.text.size() - 2));
        if (specifier.rfind("./", 0) != 0 && specifier.rfind("../", 0) != 0) continue;
        if (error.message.find("\"" + specifier + "\"") == std::string::npos) continue;
        std::string only;
        int found = 0;
        for (const char* tail : {".js", ".mjs", ".ts", ".jsx", ".tsx", "/index.js", "/index.mjs"}) {
            std::error_code ec;
            if (!fs::is_regular_file(folder / (specifier + tail), ec)) continue;
            only = tail;
            ++found;
        }
        if (found != 1) return std::nullopt;
        SourceFix fix;
        fix.file = error.span.file;
        fix.begin = fix.end = t.span.end - 1;
        fix.text = only;
        fix.what = "\"" + specifier + "\" to \"" + specifier + only + "\"";
        return fix;
    }
    return std::nullopt;
}

std::string applyFixes(std::string text, uint16_t file, std::vector<SourceFix> fixes) {
    std::erase_if(fixes, [&](const SourceFix& f) { return f.file != file || f.begin > f.end || f.end > text.size(); });
    std::stable_sort(fixes.begin(), fixes.end(), [](const SourceFix& a, const SourceFix& b) { return a.begin < b.begin; });
    std::string out;
    uint32_t at = 0;
    bool any = false;
    for (const SourceFix& f : fixes) {
        // Two accesses under one loop ask for the same change.
        if (any && f.begin < at + (f.begin == f.end ? 1u : 0u)) continue;
        out.append(text, at, f.begin - at);
        out += f.text;
        at = f.end;
        any = true;
    }
    out.append(text, at, std::string::npos);
    return out;
}

int runCheckFix(const std::string& sourcePath, std::string* outString, const std::vector<modules::ModuleRoot>& moduleRoots,
                const std::string& importMapPath) {
    std::string changed;
    size_t count = 0;
    std::string rest;
    size_t left = 0;
    for (int round = 0;; ++round) {
        Checked c;
        checkProgram(c, sourcePath, moduleRoots, importMapPath);
        std::vector<SourceFix> fixes;
        if (c.loaded) {
            fixes = fixesFor(c.sources, c.report, c.misspelt);
        } else {
            for (const Diagnostic& d : c.errors.all()) {
                if (std::optional<SourceFix> fix = fixForImport(c.sources, d)) fixes.push_back(std::move(*fix));
            }
        }
        bool wrote = false;
        for (size_t f = 0; f < c.sources.size() && round < kMaxRounds; ++f) {
            const uint16_t file = static_cast<uint16_t>(f);
            const SourceBuffer& buffer = c.sources.at(file);
            const fs::path path{std::string(buffer.name())};
            if (isInPackage(buffer.name())) continue;
            const std::string before(buffer.text());
            const std::string after = applyFixes(before, file, fixes);
            // What was compiled may not be the file's own text; offsets into
            // it mean nothing there.
            if (after == before || readWhole(path) != before) continue;
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << after;
            out.close();
            if (!out) {
                changed += "cannot write " + path.string() + "\n";
                continue;
            }
            wrote = true;
            std::set<uint32_t> places;
            for (const SourceFix& fix : fixes) {
                if (fix.file != file || !places.insert(fix.begin).second) continue;
                const SourceBuffer::LineCol at = buffer.lineCol(fix.begin);
                changed += path.generic_string() + ":" + std::to_string(at.line) + ":" + std::to_string(at.column) +
                           ": fixed: " + fix.what + "\n";
                ++count;
            }
        }
        if (wrote) continue;
        if (c.loaded) {
            rest = c.report.render(c.sources) + renderMisspelt(c.sources, c.misspelt);
            // A name that may be misspelt is a warning, not a finding.
            left = c.report.findings.size();
        } else {
            rest = c.errors.render(c.sources);
            left = 1;
        }
        break;
    }
    const std::string text = changed + rest + "bronze check: " + std::to_string(count) + " fixed, " +
                             std::to_string(left) + " left\n";
    if (outString) *outString = text;
    else std::cout << text;
    return left == 0 ? 0 : 1;
}

}  // namespace bronze::check

#include "runtime/callee_text.h"

#include <algorithm>
#include <string_view>
#include <utility>

#include "runtime/exception.h"
#include "runtime/fn_source.h"
#include "runtime/iterator.h"
#include "runtime/stack_trace.h"

namespace bronze::runtime {

namespace {

// (A byte over 127 is part of a UTF-8 letter: no operator or bracket is.)
bool inName(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' ||
           c == '#' || static_cast<unsigned char>(c) > 127;
}
bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

size_t nameEnd(std::string_view t, size_t i) {
    while (i < t.size() && inName(t[i])) ++i;
    return i;
}
size_t skipSpace(std::string_view t, size_t i) {
    while (i < t.size() && isSpace(t[i])) ++i;
    return i;
}
// One past the last character before `i` that is no space.
size_t backSpace(std::string_view t, size_t i) {
    while (i > 0 && isSpace(t[i - 1])) --i;
    return i;
}

// The end of the bracket that opens at `i`, or 0: no nesting of its own kind of trouble (a regular expression, a
// template) is looked into, only quotes.
size_t bracketEnd(std::string_view t, size_t i) {
    int depth = 0;
    for (const size_t stop = std::min(t.size(), i + 80); i < stop; ++i) {
        const char c = t[i];
        if (c == '"' || c == '\'') {
            for (++i; i < stop && t[i] != c; ++i)
                if (t[i] == '\\') ++i;
        } else if (c == '`' || c == '/' || c == '\n') {
            return 0;
        } else if (c == '[' || c == '(') {
            ++depth;
        } else if ((c == ']' || c == ')') && --depth == 0) {
            return i + 1;
        }
    }
    return 0;
}

// Whether a member's dot stands before `i`: not the last of a spread's three.
bool afterDot(std::string_view t, size_t i) { return i > 0 && t[i - 1] == '.' && (i < 2 || t[i - 2] != '.'); }

constexpr size_t kLongest = 160;

}  // namespace

namespace {

// The chain of names and indexes at `at`, and where it ends.
std::string chainAt(std::string_view t, size_t at, bool construct, size_t& end) {
    if (at >= t.size()) return {};
    std::string out;
    size_t i = at;
    if (construct) {
        if (t.substr(at, 3) != "new" || nameEnd(t, at) != at + 3) return {};
        i = skipSpace(t, at + 3);
    } else if (const size_t dot = backSpace(t, at); afterDot(t, dot) && nameEnd(t, at) > at) {
        // A member: what it is of stands before it.
        const size_t own = nameEnd(t, at);
        out = std::string(t.substr(at, own - at));
        size_t b = dot;
        while (true) {
            size_t e = backSpace(t, b - 1);  // before the dot
            const bool optional = e > 0 && t[e - 1] == '?';
            if (optional) e = backSpace(t, e - 1);
            size_t n = e;
            while (n > 0 && inName(t[n - 1])) --n;
            out.insert(0, optional ? "?." : ".");
            if (n == e || (t[n] >= '0' && t[n] <= '9')) {
                out.insert(0, "(intermediate value)");
                break;
            }
            out.insert(0, t.substr(n, e - n));
            b = backSpace(t, n);
            if (!afterDot(t, b) || out.size() > kLongest) break;
        }
        i = own;
    }
    if (out.empty()) {
        const size_t e = nameEnd(t, i);
        if (e == i || (t[i] >= '0' && t[i] <= '9')) return {};
        out = std::string(t.substr(i, e - i));
        if (!construct && (out == "new" || out == "await" || out == "yield")) return {};
        i = e;
        while (out.size() <= kLongest) {
            const size_t s = skipSpace(t, i);
            if (s < t.size() && t[s] == '[') {
                const size_t stop = bracketEnd(t, s);
                if (stop == 0) return {};
                out += t.substr(s, stop - s);
                i = stop;
                continue;
            }
            const bool optional = t.substr(s, 2) == "?.";
            if (s >= t.size() || (t[s] != '.' && !optional)) break;
            const size_t n = skipSpace(t, s + (optional ? 2 : 1)), stop = nameEnd(t, n);
            if (stop == n) break;
            out += optional ? "?." : ".";
            out += t.substr(n, stop - n);
            i = stop;
        }
    }
    if (out.size() > kLongest) return {};
    end = i;
    return out;
}

}  // namespace

std::string calleeTextAt(std::string_view t, size_t at, bool construct) {
    size_t end = 0;
    std::string out = chainAt(t, at, construct, end);
    // It is the callee if it is called: a position a pass moved may stand elsewhere.
    if (!out.empty() && !construct) {
        const size_t s = skipSpace(t, end);
        if (s >= t.size() || (t[s] != '(' && t[s] != '`' && t.substr(s, 2) != "?.")) return {};
    }
    return out;
}

std::string sourceTextAt(std::string_view t, size_t at) {
    size_t end = 0;
    std::string out = chainAt(t, at, false, end);
    if (out.empty()) return {};
    size_t s = skipSpace(t, end);
    if (s < t.size() && t[s] == '(') {
        end = bracketEnd(t, s);
        if (end == 0) return {};
        out += t.substr(s, end - s);
        s = skipSpace(t, end);
    }
    // It is all of the expression if that ends here: at a bracket, a comma, a semicolon, or a line's end before a name.
    if (s >= t.size() || std::string_view(")]};,").find(t[s]) != std::string_view::npos) return out;
    return t.substr(end, s - end).find('\n') != std::string_view::npos && inName(t[s]) ? out : std::string{};
}

namespace {

// The file's text and the place in it of the innermost JS frame; none, an empty text.
std::pair<std::string_view, size_t> hereInText() {
    JsPosition at;
    if (!rtInnermostJsPosition(at)) return {};
    std::string_view text = at.file == at.desc->file ? rtFunctionFileText(at.desc->code) : std::string_view{};
    if (text.empty()) text = rtFileText(at.file);
    size_t i = 0;
    for (uint32_t line = 1; line < at.line; ++line) {
        i = text.find('\n', i);
        if (i == std::string_view::npos) return {};
        ++i;
    }
    return {text, i + at.col - 1};
}

std::string calleeHere(bool construct) {
    const auto [text, at] = hereInText();
    return calleeTextAt(text, at, construct);
}

std::string sourceHere() {
    const auto [text, at] = hereInText();
    return sourceTextAt(text, at);
}

}  // namespace

Value rtThrowNotCallable(Value callee) {
    std::string name = calleeHere(false);
    if (name.empty()) name = valueKindName(callee);
    return rtThrowTypeError(name + " is not a function");
}

Value rtThrowNotConstructor(Value callee) {
    std::string name = calleeHere(true);
    if (name.empty()) name = valueKindName(callee);
    return rtThrowTypeError(name + " is not a constructor");
}

Value rtThrowNotIterable(Value source) {
    std::string name = sourceHere();
    if (name.empty()) name = rtIterableKindName(source);
    return rtThrowTypeError(name + " is not iterable");
}

Value rtThrowNotDestructurable(Value source) {
    const std::string kind = source.isNull() ? "null" : "undefined";
    std::string name = sourceHere();
    if (name.empty()) name = kind;
    return rtThrowTypeError("Cannot destructure '" + name + "' as it is " + kind + ".");
}

}  // namespace bronze::runtime

// JSX, the lexer's half. Between a tag's `>` and the next `<` or `{` the
// characters are text, and inside a tag a name may hold hyphens and a string
// has no escapes, so an element is lexed by this file from its `<` to the `>`
// that ends it. A `{ … }` container inside it is ordinary JavaScript, read by
// the ordinary token rules until its own `}`.
//
// An element's tokens are the ordinary punctuators plus JsxName, JsxString and
// JsxText. Its last `>` is a JsxElementEnd, which is what tells the rule for
// `/` and `<` (regexAllowedAfter) that an operand has just ended.

#include <string>
#include <string_view>
#include <utility>

#include "lex/lexer.h"
#include "lex/lexer_utf8.h"

namespace bronze {

namespace {

constexpr uint32_t kMaxJsxDepth = 512;

bool isAsciiSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool isAsciiIdent(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '$';
}

size_t skipSpaces(std::string_view text, size_t at) {
    while (at < text.size() && isAsciiSpace(text[at])) ++at;
    return at;
}

// In a .tsx file `<T` may open a type parameter list instead of an element.
// TypeScript asks the author to disambiguate an arrow's (`<T,>`, `<T extends
// U>`, `<const T>`); the lists of function types and call signatures need no
// such help, and are told apart by what follows the `>`.
bool opensTypeParameters(std::string_view text, size_t less) {
    size_t at = skipSpaces(text, less + 1);
    const size_t nameBegin = at;
    while (at < text.size() && isAsciiIdent(text[at])) ++at;
    const std::string_view name = text.substr(nameBegin, at - nameBegin);
    if (name.empty()) return false;
    const size_t next = skipSpaces(text, at);
    if (next >= text.size()) return false;
    if (name == "const" && next > at && isAsciiIdent(text[next])) return true;
    if (text[next] == ',' || text[next] == '=') return true;
    if (next > at && text.substr(next, 7) == "extends") {
        const size_t after = skipSpaces(text, next + 7);
        const char c = after < text.size() ? text[after] : '\0';
        // `<a extends>`, `<a extends="x">`, `<a extends/>`: an attribute.
        return !(next + 7 < text.size() && (isAsciiIdent(text[next + 7]) || text[next + 7] == '-')) &&
               c != '=' && c != '>' && c != '/';
    }
    if (text[next] != '>') return false;
    size_t open = skipSpaces(text, next + 1);
    if (open >= text.size() || text[open] != '(') return false;
    size_t depth = 0;
    for (; open < text.size(); ++open) {
        if (text[open] == '(') ++depth;
        if (text[open] == ')' && --depth == 0) break;
    }
    if (open >= text.size()) return false;
    const size_t after = skipSpaces(text, open + 1);
    const bool arrow = text.substr(after, 2) == "=>";
    const bool annotated = after < text.size() && text[after] == ':';
    if (!arrow && !annotated) return false;
    return text.find("</" + std::string(name), next) == std::string_view::npos;
}

}  // namespace

bool Lexer::jsxStartsHere(const std::vector<Token>& tokens) const {
    if (!jsx_ || peek() != '<' || !regexAllowedAfter(tokens)) return false;
    // `function <T>(…)`, `class <T> {…}`, `new <T>() => R`, and a method named
    // `delete`: the list belongs to the keyword, and no operand follows one.
    if (!tokens.empty()) {
        size_t last = tokens.size() - 1;
        if (tokens[last].kind == TokenKind::Star && last > 0) --last;
        const TokenKind before = tokens[last].kind;
        if (before == TokenKind::KwFunction || before == TokenKind::KwClass ||
            before == TokenKind::KwNew || before == TokenKind::KwDelete) {
            return false;
        }
    }
    const std::string_view text = buffer_.text();
    const size_t at = skipSpaces(text, static_cast<size_t>(pos_) + 1);
    if (at >= text.size()) return false;
    if (text[at] == '>') return true;
    const DecodedCodePoint first = decodeUtf8(text, at);
    if (first.len == 0 || !isIdentStart(first.cp)) return false;
    return !(jsxTypeScript_ && opensTypeParameters(text, pos_));
}

void Lexer::jsxPush(std::vector<Token>& tokens, TokenKind kind, uint32_t length) {
    const uint32_t begin = pos_;
    pos_ += length;
    tokens.push_back(make(kind, begin));
}

bool Lexer::jsxFail(uint32_t begin, const std::string& message) {
    diags_.error({begin, pos_, buffer_.fileId()}, message);
    return false;
}

// JSXIdentifier: an identifier whose later characters may be hyphens.
bool Lexer::lexJsxName(std::vector<Token>& tokens) {
    const uint32_t begin = pos_;
    DecodedCodePoint cp = peekCodePoint();
    if (atEnd() || cp.len == 0 || !isIdentStart(cp.cp)) {
        return jsxFail(begin, "expected a name in a JSX tag");
    }
    while (!atEnd() && cp.len > 0 && (isIdentPart(cp.cp) || cp.cp == '-')) {
        pos_ += cp.len;
        cp = peekCodePoint();
    }
    tokens.push_back(make(TokenKind::JsxName, begin));
    return true;
}

// `a`, `a:b` or `a.b.c`.
bool Lexer::lexJsxTagName(std::vector<Token>& tokens) {
    if (!lexJsxName(tokens)) return false;
    skipTrivia();
    if (peek() == ':') {
        jsxPush(tokens, TokenKind::Colon, 1);
        skipTrivia();
        return lexJsxName(tokens);
    }
    while (peek() == '.') {
        jsxPush(tokens, TokenKind::Dot, 1);
        skipTrivia();
        if (!lexJsxName(tokens)) return false;
        skipTrivia();
    }
    return true;
}

// `{ … }`: an attribute's value, a spread, or a child. The template state is
// set aside because a `}` in here closes this container, not a substitution
// the element happens to be inside.
bool Lexer::lexJsxContainer(std::vector<Token>& tokens) {
    const uint32_t begin = pos_;
    std::vector<uint32_t> outer;
    outer.swap(substitutionBraces_);
    jsxPush(tokens, TokenKind::LBrace, 1);
    uint32_t depth = 0;
    bool closed = false;
    for (;;) {
        const bool newlineBefore = skipTrivia();
        if (diags_.hasErrors()) break;
        if (atEnd()) {
            jsxFail(begin, "unterminated '{' in a JSX element");
            break;
        }
        if (substitutionBraces_.empty()) {
            if (peek() == '{') ++depth;
            if (peek() == '}') {
                if (depth == 0) {
                    jsxPush(tokens, TokenKind::RBrace, 1);
                    closed = true;
                    break;
                }
                --depth;
            }
        }
        lexToken(tokens, newlineBefore);
    }
    outer.swap(substitutionBraces_);
    return closed;
}

// The attributes, and the `>` or `/>` after them. `selfClosed` says which.
bool Lexer::lexJsxAttributes(std::vector<Token>& tokens, uint32_t tagBegin, bool& selfClosed) {
    for (;;) {
        skipTrivia();
        if (diags_.hasErrors()) return false;
        if (atEnd()) return jsxFail(tagBegin, "unterminated JSX tag");
        const char c = peek();
        if (c == '>') {
            jsxPush(tokens, TokenKind::Greater, 1);
            selfClosed = false;
            return true;
        }
        if (c == '/') {
            jsxPush(tokens, TokenKind::Slash, 1);
            skipTrivia();
            if (peek() != '>') return jsxFail(pos_, "expected '>' after '/' in a JSX tag");
            jsxPush(tokens, TokenKind::JsxElementEnd, 1);
            selfClosed = true;
            return true;
        }
        if (c == '{') {
            if (!lexJsxContainer(tokens)) return false;
            continue;
        }
        if (!lexJsxName(tokens)) return false;
        skipTrivia();
        if (peek() == ':') {
            jsxPush(tokens, TokenKind::Colon, 1);
            skipTrivia();
            if (!lexJsxName(tokens)) return false;
            skipTrivia();
        }
        if (peek() != '=') continue;
        jsxPush(tokens, TokenKind::Assign, 1);
        skipTrivia();
        const char v = peek();
        if (v == '"' || v == '\'') {
            // No escapes: the value ends at the next quote, newlines included.
            const uint32_t begin = pos_;
            ++pos_;
            while (!atEnd() && peek() != v) ++pos_;
            if (atEnd()) return jsxFail(begin, "unterminated string in a JSX attribute");
            ++pos_;
            tokens.push_back(make(TokenKind::JsxString, begin));
        } else if (v == '{') {
            if (!lexJsxContainer(tokens)) return false;
        } else if (v == '<') {
            if (!lexJsxElement(tokens, false)) return false;
        } else {
            return jsxFail(pos_, "a JSX attribute's value must be a string, '{…}' or an element");
        }
    }
}

// `<T, U<V>>` after a tag name in a .tsx file. Each `>` is one token, so that
// the one closing the tag is never glued to the list's.
bool Lexer::lexJsxTypeArguments(std::vector<Token>& tokens) {
    const uint32_t begin = pos_;
    uint32_t depth = 0;
    do {
        const bool newlineBefore = skipTrivia();
        if (diags_.hasErrors()) return false;
        if (atEnd()) return jsxFail(begin, "unterminated type arguments in a JSX tag");
        if (peek() == '<') {
            ++depth;
            jsxPush(tokens, TokenKind::Less, 1);
        } else if (peek() == '>') {
            --depth;
            jsxPush(tokens, TokenKind::Greater, 1);
        } else {
            lexToken(tokens, newlineBefore);
        }
    } while (depth > 0);
    return true;
}

// The children up to the closing tag, and the closing tag.
bool Lexer::lexJsxChildren(std::vector<Token>& tokens, uint32_t tagBegin) {
    for (;;) {
        const uint32_t begin = pos_;
        while (!atEnd() && peek() != '<' && peek() != '{') {
            const char c = peek();
            if (c == '>' || c == '}') {
                const uint32_t at = pos_++;
                return jsxFail(at, std::string("'") + c + "' in JSX text must be written {'" + c +
                                       "'} or " + (c == '>' ? "&gt;" : "&#125;"));
            }
            ++pos_;
        }
        if (pos_ > begin) tokens.push_back(make(TokenKind::JsxText, begin));
        if (atEnd()) {
            pos_ = tagBegin + 1;
            return jsxFail(tagBegin, "this JSX element has no closing tag");
        }
        if (peek() == '{') {
            if (!lexJsxContainer(tokens)) return false;
            continue;
        }
        const size_t inside = skipSpaces(buffer_.text(), static_cast<size_t>(pos_) + 1);
        if (inside >= buffer_.text().size() || buffer_.text()[inside] != '/') {
            if (!lexJsxElement(tokens, false)) return false;
            continue;
        }
        jsxPush(tokens, TokenKind::Less, 1);
        pos_ = static_cast<uint32_t>(inside);
        jsxPush(tokens, TokenKind::Slash, 1);
        skipTrivia();
        if (peek() != '>') {
            if (!lexJsxTagName(tokens)) return false;
            skipTrivia();
        }
        if (peek() != '>') return jsxFail(pos_, "expected '>' to end a JSX closing tag");
        jsxPush(tokens, TokenKind::JsxElementEnd, 1);
        return true;
    }
}

bool Lexer::lexJsxElement(std::vector<Token>& tokens, bool newlineBefore) {
    const uint32_t begin = pos_;
    if (jsxDepth_ >= kMaxJsxDepth) {
        ++pos_;
        return jsxFail(begin, "JSX elements are nested too deeply");
    }
    struct Depth {
        uint32_t& depth;
        explicit Depth(uint32_t& d) : depth(d) { ++depth; }
        ~Depth() { --depth; }
    } guard(jsxDepth_);

    jsxPush(tokens, TokenKind::Less, 1);
    tokens.back().newlineBefore = newlineBefore;
    skipTrivia();
    if (peek() == '>') {
        jsxPush(tokens, TokenKind::Greater, 1);
        return lexJsxChildren(tokens, begin);
    }
    if (!lexJsxTagName(tokens)) return false;
    if (jsxTypeScript_ && peek() == '<' && !lexJsxTypeArguments(tokens)) return false;
    bool selfClosed = false;
    if (!lexJsxAttributes(tokens, begin, selfClosed)) return false;
    return selfClosed || lexJsxChildren(tokens, begin);
}

}  // namespace bronze

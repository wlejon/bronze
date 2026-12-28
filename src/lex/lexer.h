#pragma once
#include <string>
#include <vector>

#include "lex/token.h"
#include "support/diagnostics.h"
#include "support/source.h"

namespace bronze {

struct DecodedCodePoint {
    uint32_t cp = 0;
    uint32_t len = 0;
};

// Hand-written single-pass lexer over a SourceBuffer. Produces the full
// token vector (always terminated by EndOfFile). Unrecognized input is a
// diagnosed error, never skipped silently.
class Lexer {
public:
    Lexer(const SourceBuffer& buffer, DiagnosticSink& diags)
        : buffer_(buffer), diags_(diags) {}

    // Reads `<name …>` where an operand may stand as a JSX element. With
    // `typescript`, a type parameter list there is told apart from one.
    Lexer& setJsx(bool on, bool typescript) {
        jsx_ = on;
        jsxTypeScript_ = on && typescript;
        return *this;
    }

    // Reads `<!--`, and `-->` at the head of a line, as comments to the end of
    // the line (ECMA-262 B.1.1): a script's and eval's text, never a module's.
    Lexer& setHtmlComments(bool on) {
        htmlComments_ = on;
        return *this;
    }

    std::vector<Token> lex();

private:
    const SourceBuffer& buffer_;
    DiagnosticSink& diags_;
    bool htmlComments_ = false;
    uint32_t pos_ = 0;
    // One entry per template substitution currently open, counting the
    // braces opened inside it. Empty means `}` is just a `}`.
    std::vector<uint32_t> substitutionBraces_;

    char peek(uint32_t ahead = 0) const;
    DecodedCodePoint peekCodePoint(uint32_t ahead = 0) const;
    bool atEnd() const;
    Token make(TokenKind kind, uint32_t begin) const;
    // True when the trivia it consumed contained a line terminator.
    bool skipTrivia();
    // A LineTerminator at the cursor (ECMA-262 12.3), which is what ends a
    // comment to the end of the line.
    bool atLineTerminator() const;
    // The code point an identifier may take `ahead` of the cursor: the one
    // written there, or the one a `\uXXXX` or `\u{X}` there stands for.
    DecodedCodePoint identCodePoint(uint32_t ahead = 0) const;
    // Moves past a run of IdentifierPart. `decoded` is left empty when the run
    // is written without an escape, and holds what it spells when not.
    void scanIdentParts(std::string& decoded);
    Token lexIdentifierOrKeyword();
    Token lexNumber();
    Token lexString();
    Token lexTemplatePart(bool isHead);
    Token lexRegExp();
    Token lexPunctuation();

    // Whether a `/` here begins a regular expression literal rather than a
    // division. Nothing but the previous significant token decides it, which is
    // the classic JavaScript ambiguity and the one place this lexer is not
    // context-free.
    static bool regexAllowedAfter(const std::vector<Token>& tokens);

    // The token at `pos_`, which is past any trivia; a whole JSX element when
    // one begins there.
    void lexToken(std::vector<Token>& tokens, bool newlineBefore);

    // JSX (lexer_jsx.cpp). Each pushes its tokens; false once it has diagnosed
    // an error.
    bool jsx_ = false;
    bool jsxTypeScript_ = false;
    uint32_t jsxDepth_ = 0;
    bool jsxStartsHere(const std::vector<Token>& tokens) const;
    void jsxPush(std::vector<Token>& tokens, TokenKind kind, uint32_t length);
    bool jsxFail(uint32_t begin, const std::string& message);
    bool lexJsxName(std::vector<Token>& tokens);
    bool lexJsxTagName(std::vector<Token>& tokens);
    bool lexJsxContainer(std::vector<Token>& tokens);
    bool lexJsxAttributes(std::vector<Token>& tokens, uint32_t tagBegin, bool& selfClosed);
    bool lexJsxTypeArguments(std::vector<Token>& tokens);
    bool lexJsxChildren(std::vector<Token>& tokens, uint32_t tagBegin);
    bool lexJsxElement(std::vector<Token>& tokens, bool newlineBefore);
};

}  // namespace bronze

// Reading a file's tokens for what CommonJS writes as ordinary code: which
// files it requires, which names it exports, and whether it is CommonJS at
// all. The export patterns are cjs-module-lexer's, which are the ones node
// sees names through.

#include <algorithm>

#include "modules/commonjs.h"

namespace bronze::modules {

namespace {

class Scan {
public:
    explicit Scan(const std::vector<Token>& tokens) : tokens_(tokens) {}

    size_t size() const { return tokens_.size(); }
    bool is(size_t i, TokenKind kind) const { return i < tokens_.size() && tokens_[i].kind == kind; }
    bool name(size_t i, std::string_view text) const {
        return is(i, TokenKind::Identifier) && tokens_[i].text == text;
    }
    // A name standing for a binding, not a property or an object's key.
    bool free(size_t i, std::string_view text) const {
        return name(i, text) && !(i > 0 && (is(i - 1, TokenKind::Dot) ||
                                            is(i - 1, TokenKind::QuestionDot)));
    }
    bool word(size_t i, std::string& out) const {
        if (i >= tokens_.size()) return false;
        const TokenKind kind = tokens_[i].kind;
        if (kind != TokenKind::Identifier &&
            (kind < TokenKind::KwBreak || kind > TokenKind::KwWhile)) {
            return false;
        }
        out = std::string(tokens_[i].text);
        return true;
    }
    // A string literal's text; false when it has escapes, which neither a
    // specifier nor an export name is written with.
    bool string(size_t i, std::string& out) const {
        if (!is(i, TokenKind::StringLiteral)) return false;
        const std::string_view text = tokens_[i].text;
        if (text.size() < 2 || text.find('\\') != std::string_view::npos) return false;
        out = std::string(text.substr(1, text.size() - 2));
        return true;
    }
    // `require("x")` beginning at `i`; `after` is the token past the `)`.
    bool requireCall(size_t i, std::string& specifier, size_t& after) const {
        if (!free(i, "require") || !is(i + 1, TokenKind::LParen) || !string(i + 2, specifier) ||
            !is(i + 3, TokenKind::RParen)) {
            return false;
        }
        after = i + 4;
        return true;
    }
    // `exports` or `module.exports` at `i`.
    bool exportsObject(size_t i, size_t& after) const {
        if (free(i, "exports")) {
            after = i + 1;
            return true;
        }
        if (free(i, "module") && is(i + 1, TokenKind::Dot) && name(i + 2, "exports")) {
            after = i + 3;
            return true;
        }
        return false;
    }
    // The token after the one that closes the bracket at `open`.
    size_t past(size_t open) const {
        size_t depth = 0;
        for (size_t i = open; i < tokens_.size(); ++i) {
            switch (tokens_[i].kind) {
                case TokenKind::LParen:
                case TokenKind::LBrace:
                case TokenKind::LBracket: ++depth; break;
                case TokenKind::RParen:
                case TokenKind::RBrace:
                case TokenKind::RBracket:
                    if (--depth == 0) return i + 1;
                    break;
                default: break;
            }
        }
        return tokens_.size();
    }

private:
    const std::vector<Token>& tokens_;
};

void addOnce(std::vector<std::string>& list, const std::string& name) {
    if (std::find(list.begin(), list.end(), name) == list.end()) list.push_back(name);
}

// The keys of `module.exports = { a, b: 1, "c": 2, ...require("./d") }`.
void scanExportsLiteral(const Scan& scan, size_t open, CommonJsFile& out) {
    const size_t end = scan.past(open) - 1;
    size_t i = open + 1;
    while (i < end) {
        std::string key;
        std::string specifier;
        size_t after = 0;
        if (scan.is(i, TokenKind::Ellipsis) && scan.requireCall(i + 1, specifier, after)) {
            addOnce(out.reexports, specifier);
            i = after;
        } else if (scan.word(i, key) || scan.string(i, key)) {
            std::string second;
            // `get x() {}`, `async x() {}`: the name is the second word.
            if ((key == "get" || key == "set" || key == "async") && scan.word(i + 1, second)) {
                key = second;
            }
            addOnce(out.names, key);
            ++i;
        }
        while (i < end && !scan.is(i, TokenKind::Comma)) {
            const bool opens = scan.is(i, TokenKind::LParen) || scan.is(i, TokenKind::LBrace) ||
                               scan.is(i, TokenKind::LBracket);
            i = opens ? scan.past(i) : i + 1;
        }
        ++i;
    }
}

// Whether emptying the block at `open` would remove a declaration its
// surroundings can see: a `var`, or a function in a sloppy file.
bool declaresOutward(const Scan& scan, size_t open) {
    const size_t end = scan.past(open) - 1;
    for (size_t i = open + 1; i < end; ++i) {
        if (scan.is(i, TokenKind::KwVar)) return true;
        const bool function = scan.is(i, TokenKind::KwFunction);
        if (function && (scan.is(i - 1, TokenKind::LBrace) || scan.is(i - 1, TokenKind::RBrace) ||
                         scan.is(i - 1, TokenKind::Semicolon))) {
            return true;
        }
        if (function) {
            while (i < end && !scan.is(i, TokenKind::LParen)) ++i;
            i = scan.past(i);
            if (i < end && scan.is(i, TokenKind::LBrace)) i = scan.past(i) - 1;
            else --i;
        } else if (scan.is(i, TokenKind::Arrow) && scan.is(i + 1, TokenKind::LBrace)) {
            i = scan.past(i + 1) - 1;
        }
    }
    return false;
}

// `const exports = …`, `const { exports } = instance`: the file's own binding
// of a name CommonJS would provide.
bool declaresCommonJsName(const Scan& scan, size_t i) {
    if (!scan.name(i, "exports") && !scan.name(i, "module") && !scan.name(i, "require")) return false;
    if (i == 0) return false;
    for (const TokenKind kind : {TokenKind::KwConst, TokenKind::KwLet, TokenKind::KwVar,
                                 TokenKind::KwFunction, TokenKind::KwClass}) {
        if (scan.is(i - 1, kind)) return true;
    }
    return (scan.is(i - 1, TokenKind::LBrace) || scan.is(i - 1, TokenKind::Comma)) &&
           (scan.is(i + 1, TokenKind::RBrace) || scan.is(i + 1, TokenKind::Comma));
}

}  // namespace

bool hasModuleSyntax(const std::vector<Token>& tokens) {
    const Scan scan(tokens);
    size_t depth = 0;
    for (size_t i = 0; i < tokens.size(); ++i) {
        switch (tokens[i].kind) {
            case TokenKind::LParen:
            case TokenKind::LBrace:
            case TokenKind::LBracket: ++depth; break;
            case TokenKind::RParen:
            case TokenKind::RBrace:
            case TokenKind::RBracket:
                if (depth > 0) --depth;
                break;
            case TokenKind::KwExport:
                if (depth == 0 && !(i > 0 && scan.is(i - 1, TokenKind::Dot))) return true;
                break;
            case TokenKind::KwImport:
                if (i > 0 && scan.is(i - 1, TokenKind::Dot)) break;
                if (scan.is(i + 1, TokenKind::Dot) && scan.name(i + 2, "meta")) return true;
                if (depth == 0 && !scan.is(i + 1, TokenKind::LParen) &&
                    !scan.is(i + 1, TokenKind::Dot)) {
                    return true;
                }
                break;
            default: break;
        }
    }
    return false;
}

bool usesCommonJs(const std::vector<Token>& tokens, bool inPackage) {
    const Scan scan(tokens);
    bool uses = false;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (!inPackage && declaresCommonJsName(scan, i)) return false;
        if (!inPackage && scan.is(i, TokenKind::KwTypeof)) {
            const size_t at = scan.is(i + 1, TokenKind::LParen) ? i + 2 : i + 1;
            if (scan.name(at, "module") || scan.name(at, "exports") || scan.name(at, "define") ||
                scan.name(at, "require")) {
                return false;
            }
        }
        std::string text;
        size_t after = 0;
        if (scan.requireCall(i, text, after)) {
            uses = true;
        } else if (scan.exportsObject(i, after)) {
            uses = uses || after == i + 3 || scan.is(after, TokenKind::Dot) ||
                   scan.is(after, TokenKind::LBracket);
        } else if (scan.name(i, "defineProperty") && scan.is(i + 1, TokenKind::LParen) &&
                   scan.exportsObject(i + 2, after)) {
            uses = true;
        }
    }
    return uses;
}

void foldNodeEnv(std::vector<Token>& tokens, bool development) {
    const std::string_view value = development ? "\"development\"" : "\"production\"";
    std::vector<Token> out;
    bool replaced = false;
    {
        const Scan scan(tokens);
        for (size_t i = 0; i < tokens.size(); ++i) {
            size_t after = 0;
            if (scan.free(i, "process") && scan.is(i + 1, TokenKind::Dot) &&
                scan.name(i + 2, "env")) {
                std::string key;
                if (scan.is(i + 3, TokenKind::Dot) && scan.name(i + 4, "NODE_ENV")) {
                    after = i + 5;
                } else if (scan.is(i + 3, TokenKind::LBracket) && scan.string(i + 4, key) &&
                           key == "NODE_ENV" && scan.is(i + 5, TokenKind::RBracket)) {
                    after = i + 6;
                }
            }
            if (after == 0 || scan.is(after, TokenKind::Assign)) {
                if (replaced) out.push_back(tokens[i]);
                continue;
            }
            if (!replaced) {
                out.assign(tokens.begin(), tokens.begin() + static_cast<std::ptrdiff_t>(i));
                replaced = true;
            }
            Token literal = tokens[i];
            literal.kind = TokenKind::StringLiteral;
            literal.text = value;
            literal.span.end = tokens[after - 1].span.end;
            out.push_back(literal);
            i = after - 1;
        }
    }
    if (!replaced) return;
    tokens = std::move(out);

    // From the end, so that emptying a block moves nothing still to be read.
    const Scan scan(tokens);
    for (size_t i = tokens.size(); i-- > 0;) {
        std::string left;
        std::string right;
        if (!scan.is(i, TokenKind::KwIf) || !scan.is(i + 1, TokenKind::LParen) ||
            !scan.string(i + 2, left) || !scan.string(i + 4, right) ||
            !scan.is(i + 5, TokenKind::RParen) || !scan.is(i + 6, TokenKind::LBrace)) {
            continue;
        }
        const TokenKind op = tokens[i + 3].kind;
        const bool equal = op == TokenKind::EqualEqual || op == TokenKind::EqualEqualEqual;
        if (!equal && op != TokenKind::BangEqual && op != TokenKind::BangEqualEqual) continue;
        size_t dead = i + 6;
        if ((left == right) == equal) {
            const size_t next = scan.past(dead);
            if (!scan.is(next, TokenKind::KwElse) || !scan.is(next + 1, TokenKind::LBrace)) continue;
            dead = next + 1;
        }
        const size_t end = scan.past(dead);
        if (end > tokens.size() || end < dead + 2 || !scan.is(end - 1, TokenKind::RBrace) ||
            declaresOutward(scan, dead)) {
            continue;
        }
        tokens.erase(tokens.begin() + static_cast<std::ptrdiff_t>(dead + 1),
                     tokens.begin() + static_cast<std::ptrdiff_t>(end - 1));
    }
}

void scanCommonJs(const std::vector<Token>& tokens, CommonJsFile& out) {
    const Scan scan(tokens);
    for (size_t i = 0; i < tokens.size(); ++i) {
        std::string text;
        size_t after = 0;
        if (scan.requireCall(i, text, after)) {
            addOnce(out.specifiers, text);
            continue;
        }
        // TypeScript's and Babel's `export * from`.
        if ((scan.name(i, "__exportStar") || scan.name(i, "__export")) &&
            scan.is(i + 1, TokenKind::LParen) && scan.requireCall(i + 2, text, after)) {
            addOnce(out.reexports, text);
            continue;
        }
        if (scan.name(i, "defineProperty") && scan.is(i + 1, TokenKind::LParen) &&
            scan.exportsObject(i + 2, after)) {
            if (scan.is(after, TokenKind::Comma) && scan.string(after + 1, text)) {
                addOnce(out.names, text);
            }
            continue;
        }
        if (!scan.exportsObject(i, after)) continue;
        if (scan.is(after, TokenKind::Dot) && scan.word(after + 1, text) &&
            scan.is(after + 2, TokenKind::Assign)) {
            addOnce(out.names, text);
        } else if (scan.is(after, TokenKind::LBracket) && scan.string(after + 1, text) &&
                   scan.is(after + 2, TokenKind::RBracket) &&
                   scan.is(after + 3, TokenKind::Assign)) {
            addOnce(out.names, text);
        } else if (after == i + 3 && scan.is(after, TokenKind::Assign)) {
            size_t past = 0;
            if (scan.is(after + 1, TokenKind::LBrace)) {
                scanExportsLiteral(scan, after + 1, out);
            } else if (scan.requireCall(after + 1, text, past)) {
                addOnce(out.reexports, text);
            }
        }
    }
}

}  // namespace bronze::modules

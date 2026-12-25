// TypeScript's own spelling of CommonJS, turned into the CommonJS it stands
// for: `import x = require("y")` is `const x = require("y")`, and `export = v`
// is `module.exports = v`. Done on tokens, before the file is known to be
// either kind of module, so everything CommonJS has (names found in the text,
// requires that run when reached, cycles) holds for it too.

#include "modules/commonjs.h"

namespace bronze::modules {

namespace {

bool isAt(const std::vector<Token>& tokens, size_t i, TokenKind kind) {
    return i < tokens.size() && tokens[i].kind == kind;
}

// `x = require("y")` at `i`: the index past it, or 0.
size_t pastRequireBinding(const std::vector<Token>& tokens, size_t i) {
    if (!isAt(tokens, i, TokenKind::Identifier) || !isAt(tokens, i + 1, TokenKind::Assign) ||
        !isAt(tokens, i + 2, TokenKind::Identifier) || tokens[i + 2].text != "require" ||
        !isAt(tokens, i + 3, TokenKind::LParen) || !isAt(tokens, i + 4, TokenKind::StringLiteral) ||
        !isAt(tokens, i + 5, TokenKind::RParen)) {
        return 0;
    }
    return i + 6;
}

}  // namespace

bool rewriteTypeScriptCommonJs(std::vector<Token>& tokens) {
    std::vector<Token> out;
    size_t copied = 0;  // of `tokens`, into `out`
    size_t depth = 0;
    const auto copyTo = [&](size_t end) {
        out.insert(out.end(), tokens.begin() + static_cast<std::ptrdiff_t>(copied),
                   tokens.begin() + static_cast<std::ptrdiff_t>(end));
        copied = end;
    };
    for (size_t i = 0; i < tokens.size(); ++i) {
        const TokenKind kind = tokens[i].kind;
        if (kind == TokenKind::LParen || kind == TokenKind::LBrace || kind == TokenKind::LBracket) {
            ++depth;
        } else if (kind == TokenKind::RParen || kind == TokenKind::RBrace ||
                   kind == TokenKind::RBracket) {
            if (depth > 0) --depth;
        }
        if (depth != 0 || (i > 0 && isAt(tokens, i - 1, TokenKind::Dot))) continue;

        if (kind == TokenKind::KwExport) {
            // Any other export makes the file an ES module, where the parser
            // reads these two forms.
            if (!isAt(tokens, i + 1, TokenKind::Assign)) return false;
            copyTo(i);
            Token token = tokens[i];
            token.kind = TokenKind::Identifier;
            token.text = "module";
            out.push_back(token);
            token.newlineBefore = false;
            token.kind = TokenKind::Dot;
            token.text = ".";
            out.push_back(token);
            token.kind = TokenKind::Identifier;
            token.text = "exports";
            out.push_back(token);
            copied = i + 1;
        } else if (kind == TokenKind::KwImport && !isAt(tokens, i + 1, TokenKind::LParen)) {
            if (const size_t past = pastRequireBinding(tokens, i + 1)) {
                copyTo(i);
                Token token = tokens[i];
                token.kind = TokenKind::KwConst;
                token.text = "const";
                out.push_back(token);
                copied = i + 1;
                i = past - 1;
                continue;
            }
            const bool typeOnly = isAt(tokens, i + 1, TokenKind::Identifier) && tokens[i + 1].text == "type";
            size_t past = typeOnly ? pastRequireBinding(tokens, i + 2) : 0;
            if (past == 0) return false;
            copyTo(i);
            if (isAt(tokens, past, TokenKind::Semicolon)) ++past;
            copied = past;
            i = past - 1;
        }
    }
    if (copied == 0) return false;
    copyTo(tokens.size());
    tokens = std::move(out);
    return true;
}

}  // namespace bronze::modules

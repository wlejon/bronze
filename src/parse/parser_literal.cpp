// String literals, numeric literals, template literals, and the object and
// array literal forms. What these have in common is that each turns source
// TEXT into a value, which is why the escape decoder and the numeric decoder
// live here with them.

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <string>
#include <clocale>
#include <locale.h>
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <xlocale.h>
#endif

#include "parse/parser.h"
#include "regex/regex.h"
#include "support/power_radix.h"

namespace bronze {

using namespace ast;

namespace {

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool readHex(std::string_view text, size_t at, size_t count, uint32_t& out) {
    if (at + count > text.size()) return false;
    uint32_t value = 0;
    for (size_t i = 0; i < count; ++i) {
        char c = text[at + i];
        uint32_t digit;
        if (c >= '0' && c <= '9') digit = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') digit = static_cast<uint32_t>(c - 'A' + 10);
        else return false;
        value = value * 16 + digit;
    }
    out = value;
    return true;
}

bool isDecimalDigit(char c) { return c >= '0' && c <= '9'; }

// The value of a digit in base 36, which is enough to answer for every radix
// a numeric literal can have and to REJECT a digit the radix does not have —
// `0b19` must name the offending digit rather than stop reading at the 1.
int digitValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return -1;
}

const char* radixName(int radix) {
    switch (radix) {
        case 2: return "binary";
        case 8: return "octal";
        case 16: return "hexadecimal";
        default: return "decimal";
    }
}

}  // namespace
// The characters a string literal DENOTES, which is not the source text
// between the quotes: `"a\nb"` is three characters, and reading it as four
// is a wrong answer given quietly — `"\n".length` was 2, and a string
// carrying a literal backslash-n went on to be printed, compared and
// concatenated as if that were what the program said.
//
// The lexer deliberately does not do this: it only has to find the end of
// the literal, and a token that carried a decoded value would make the
// source span and the token text disagree about what they describe.
std::string Parser::decodeStringLiteral(std::string_view raw, Span span, bool isTemplate) {
    std::string error;
    std::string out = decodeEscapes(raw, isTemplate, error);
    if (!error.empty()) diags_.error(span, error);
    return out;
}

std::string Parser::decodeEscapes(std::string_view raw, bool isTemplate, std::string& error) const {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '\\') {
            // A template's value normalizes <CR><LF> and a lone <CR> to <LF>
            // (ECMA-262 12.9.6 TV) — a CRLF-saved source file must cook the
            // same string an LF-saved one does. Only a template can carry an
            // unescaped line terminator into this decoder: the lexer rejects
            // them in quoted literals.
            if (raw[i] == '\r') {
                out.push_back('\n');
                if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
                continue;
            }
            out.push_back(raw[i]);
            continue;
        }
        if (++i >= raw.size()) break;  // the lexer rejects a trailing backslash
        switch (raw[i]) {
            case 'n': out.push_back('\n'); break;
            case 't': out.push_back('\t'); break;
            case 'r': out.push_back('\r'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'v': out.push_back('\v'); break;
            // \0 is the NUL character when no digit follows it. Any other is a
            // legacy octal escape (B.1.2), up to \377, which only a string of
            // sloppy code may have.
            case '0': case '1': case '2': case '3':
            case '4': case '5': case '6': case '7': {
                const bool digitFollows = i + 1 < raw.size() && isDecimalDigit(raw[i + 1]);
                if (raw[i] == '0' && !digitFollows) {
                    out.push_back('\0');
                    break;
                }
                if (strict_ || isTemplate) {
                    error = isTemplate ? "octal escape sequences are not allowed in template strings"
                                       : "octal escape sequences are not allowed in strict mode";
                    return out;
                }
                uint32_t cp = 0;
                const size_t most = raw[i] <= '3' ? 3 : 2;
                size_t at = i;
                while (at < raw.size() && at - i < most && raw[at] >= '0' && raw[at] <= '7') {
                    cp = cp * 8 + static_cast<uint32_t>(raw[at++] - '0');
                }
                appendUtf8(out, cp);
                i = at - 1;
                break;
            }
            // NonOctalDecimalEscapeSequence (B.1.2) denotes the digit, in a
            // string of sloppy code only.
            case '8': case '9':
                if (strict_ || isTemplate) {
                    error = isTemplate ? "'\\8' and '\\9' are not allowed in template strings"
                                       : "'\\8' and '\\9' are not allowed in strict mode";
                    return out;
                }
                out.push_back(raw[i]);
                break;
            case '\n': break;  // line continuation: denotes nothing
            case '\r':
                if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
                break;
            case 'x': {
                uint32_t cp = 0;
                if (!readHex(raw, i + 1, 2, cp)) {
                    error = "invalid '\\x' escape: two hex digits expected";
                    return out;
                }
                appendUtf8(out, cp);
                i += 2;
                break;
            }
            case 'u': {
                uint32_t cp = 0;
                if (i + 1 < raw.size() && raw[i + 1] == '{') {
                    size_t close = raw.find('}', i + 2);
                    if (close == std::string_view::npos || close == i + 2 ||
                        !readHex(raw, i + 2, close - (i + 2), cp) || cp > 0x10FFFF) {
                        error = "invalid '\\u{...}' escape";
                        return out;
                    }
                    i = close;
                } else {
                    if (!readHex(raw, i + 1, 4, cp)) {
                        error = "invalid '\\u' escape: four hex digits expected";
                        return out;
                    }
                    i += 4;
                    // A surrogate PAIR written as two \u escapes is one code
                    // point; encoding each half separately would produce two
                    // ill-formed UTF-8 sequences instead of the character.
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < raw.size() && raw[i + 1] == '\\' &&
                        raw[i + 2] == 'u') {
                        uint32_t low = 0;
                        if (readHex(raw, i + 3, 4, low) && low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                            i += 6;
                        }
                    }
                }
                appendUtf8(out, cp);
                break;
            }
            // Everything else denotes itself, which is the language's rule
            // for an unrecognized escape: `\q` is `q`, and `\\`, `\'`, `\"`
            // and `\/` all fall out of it.
            default: out.push_back(raw[i]); break;
        }
    }
    return out;
}
// The Number a NumericLiteral DENOTES (ECMA-262 12.9.3), which — like a
// string literal's characters — is not its source text. The lexer only found
// where the literal ends; deciding what `0xFF`, `1_000_000` and `1.5e-3` mean
// is this function's job, and keeping it here is what lets the lexer stay
// permissive enough to hand a malformed literal over as ONE token, so the
// diagnostic can point at the whole thing.
//
// Three rules from the grammar, each of which is an error rather than a
// guess:
//
//  - a NumericLiteralSeparator contributes nothing to the mathematical value,
//    but it may appear only BETWEEN two digits, so `1__0`, `1_`, `0x_1` and
//    `1_.5` are not numbers;
//  - a digit the radix does not have (`0b19`) is not a number; and
//  - `017` is a LegacyOctalIntegerLiteral, which strict mode forbids
//    outright; in sloppy code it is octal 15.
bool Parser::hasBigIntSuffix(std::string_view raw) {
    // `N` is not the suffix — the grammar spells it lowercase — but it is
    // recognized here so that `10N` reaches decodeBigIntLiteral and is refused
    // BY NAME, instead of lexing on as a number and a stray identifier.
    return !raw.empty() && (raw.back() == 'n' || raw.back() == 'N');
}

// The digits a BigIntLiteral denotes (ECMA-262 12.9.3). Its own function
// rather than a flag on decodeNumericLiteral, because the grammars differ:
// there is no BigInt literal with a fraction, an exponent or a leading zero,
// and each of those is a syntax error here where it is an ordinary number
// there.
bool Parser::decodeBigIntLiteral(std::string_view raw, Span span, std::string& out) {
    out.clear();
    const std::string text(raw);
    if (raw.back() == 'N') {
        diags_.error(span, "the BigInt suffix is a lowercase 'n', in '" + text + "'");
        return false;
    }
    raw = raw.substr(0, raw.size() - 1);
    if (raw.empty()) {
        diags_.error(span, "empty BigInt literal");
        return false;
    }

    int radix = 10;
    size_t digitsBegin = 0;
    if (raw.size() >= 2 && raw[0] == '0') {
        switch (raw[1]) {
            case 'x': case 'X': radix = 16; digitsBegin = 2; break;
            case 'o': case 'O': radix = 8;  digitsBegin = 2; break;
            case 'b': case 'B': radix = 2;  digitsBegin = 2; break;
            default:
                // `0123n` is not a legacy octal BigInt, it is not anything:
                // BigIntLiteralSuffix attaches to a DecimalDigits with no
                // leading zero, so there is no reading to choose between.
                diags_.error(span, "a BigInt literal may not have a leading zero, in '" + text +
                                       "' (write 0o" + std::string(raw.substr(1)) +
                                       "n for octal)");
                return false;
        }
    }

    for (size_t i = digitsBegin; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '.') {
            diags_.error(span, "a BigInt literal may not have a fraction, in '" + text + "'");
            return false;
        }
        // Only in a DECIMAL literal is `e` an exponent; in a hex one it is the
        // digit fourteen, which is why this asks the radix rather than the
        // character.
        if (radix == 10 && (c == 'e' || c == 'E')) {
            diags_.error(span, "a BigInt literal may not have an exponent, in '" + text + "'");
            return false;
        }
        if (c == '_') {
            // The separator rule is the number grammar's, unchanged: between
            // two digits and nowhere else.
            const auto isDigitOfRadix = [&](size_t at) {
                if (at >= raw.size() || at < digitsBegin) return false;
                const int v = digitValue(raw[at]);
                return v >= 0 && v < radix;
            };
            if (i == digitsBegin || !isDigitOfRadix(i - 1) || !isDigitOfRadix(i + 1)) {
                diags_.error(span, "numeric separator '_' must appear between two digits, in '" +
                                       text + "'");
                return false;
            }
            continue;
        }
        const int v = digitValue(c);
        if (v < 0 || v >= radix) {
            diags_.error(span, std::string("invalid digit '") + c + "' in the " + radixName(radix) +
                                   " BigInt literal '" + text + "'");
            return false;
        }
        out.push_back(c);
    }
    if (out.empty()) {
        diags_.error(span, "the BigInt literal '" + text + "' has no digits");
        return false;
    }
    // The prefix goes back on the front: StringToBigInt reads the same
    // NonDecimalIntegerLiteral the source wrote, so the radix travels with the
    // digits rather than in a second field nothing else carries.
    if (digitsBegin == 2) out.insert(0, raw.substr(0, 2));
    return true;
}

bool Parser::decodeNumericLiteral(std::string_view raw, Span span, double& out) {
    out = 0;
    if (raw.empty()) {
        diags_.error(span, "empty numeric literal");
        return false;
    }
    if (!raw.empty() && (raw.back() == 'n' || raw.back() == 'N')) {
        raw = raw.substr(0, raw.size() - 1);
    }
    if (raw.empty()) {
        diags_.error(span, "empty numeric literal");
        return false;
    }

    int radix = 10;
    size_t digitsBegin = 0;
    if (raw.size() >= 2 && raw[0] == '0') {
        switch (raw[1]) {
            case 'x': case 'X': radix = 16; digitsBegin = 2; break;
            case 'o': case 'O': radix = 8;  digitsBegin = 2; break;
            case 'b': case 'B': radix = 2;  digitsBegin = 2; break;
            default:
                // A leading zero followed by a digit or a separator is a
                // legacy octal (or a NonOctalDecimalIntegerLiteral like `08`);
                // `0.5`, `0e3` and a bare `0` are ordinary decimals.
                // Sloppy code has both (B.1.1): octal unless a digit is 8 or
                // 9, which makes the whole of it decimal.
                if (!strict_ && raw.find('_') == std::string_view::npos && isDecimalDigit(raw[1])) {
                    const size_t integerEnd = std::min(raw.find_first_not_of("0123456789"), raw.size());
                    if (raw.substr(0, integerEnd).find_first_of("89") == std::string_view::npos) {
                        radix = 8;
                        digitsBegin = 1;
                    }
                } else if (isDecimalDigit(raw[1]) || raw[1] == '_') {
                    diags_.error(span, "legacy octal literal '" + std::string(raw) +
                                           "': a numeric literal may not start with '0' "
                                           "followed by a digit (write 0o" +
                                           std::string(raw.substr(1)) + " for octal, or " +
                                           std::string(raw.substr(1)) + " for decimal)");
                    return false;
                }
                break;
        }
    }

    // Separator placement is checked against the ORIGINAL text, because the
    // rule is about which characters neighbour it.
    const auto isDigitOfRadix = [&](size_t at) {
        if (at >= raw.size()) return false;
        const int v = digitValue(raw[at]);
        return v >= 0 && v < radix;
    };
    for (size_t i = digitsBegin; i < raw.size(); ++i) {
        if (raw[i] != '_') continue;
        if (i == digitsBegin || !isDigitOfRadix(i - 1) || !isDigitOfRadix(i + 1)) {
            diags_.error(span, "numeric separator '_' must appear between two digits, in '" +
                                   std::string(raw) + "'");
            return false;
        }
    }

    if (radix != 10) {
        PowerRadixValue value(radix == 16 ? 4 : radix == 8 ? 3 : 1);
        size_t digits = 0;
        for (size_t i = digitsBegin; i < raw.size(); ++i) {
            if (raw[i] == '_') continue;
            const int v = digitValue(raw[i]);
            if (v < 0 || v >= radix) {
                diags_.error(span, std::string("invalid digit '") + raw[i] + "' in the " +
                                       radixName(radix) + " literal '" + std::string(raw) + "'");
                return false;
            }
            value.digit(static_cast<uint32_t>(v));
            ++digits;
        }
        if (digits == 0) {
            diags_.error(span, std::string("the ") + radixName(radix) + " literal '" +
                                   std::string(raw) + "' has no digits after its prefix");
            return false;
        }
        out = value.value();
        return true;
    }

    // Decimal: the separators are the only thing between this text and
    // something `from_chars` reads. A leading `.` is normalized because the
    // literal `.5` is a DecimalLiteral and `from_chars` is not required to
    // accept one.
    std::string text;
    text.reserve(raw.size() + 1);
    if (raw[0] == '.') text.push_back('0');
    for (char c : raw) {
        if (c != '_') text.push_back(c);
    }

    double value = 0;
    char* endptr = nullptr;
    errno = 0;
#if defined(_WIN32)
    static _locale_t c_loc = _create_locale(LC_ALL, "C");
    value = _strtod_l(text.c_str(), &endptr, c_loc);
#elif defined(__APPLE__)
    value = strtod_l(text.c_str(), &endptr, NULL);
#else
    static locale_t c_loc = newlocale(LC_ALL_MASK, "C", nullptr);
    value = strtod_l(text.c_str(), &endptr, c_loc);
#endif
    if (endptr != text.c_str() + text.size()) {
        diags_.error(span, "malformed numeric literal '" + std::string(raw) + "'");
        return false;
    }
    out = value;
    return true;
}

// `head ${ expr } middle ${ expr } tail`, with the lexer having already
// decided where each piece ends. The delimiters are stripped by span
// arithmetic: a head is `...${ (backtick plus two), a middle is }...${ and
// a tail is }...` — so every piece drops one leading and two-or-one
// trailing characters, and what is left is decoded like any string.
ExprPtr Parser::parseTemplateLiteral(bool tagged) {
    auto lit = std::make_unique<TemplateLit>();
    const Token& headTok = peek();
    lit->span = headTok.span;

    // TRV keeps escapes unresolved but still normalizes <CR><LF> and <CR> to
    // <LF> (ECMA-262 12.9.6): a tag function's `strings.raw` must not see
    // carriage returns from a CRLF-saved source file.
    auto raw = [&](const Token& tok, size_t trailing) {
        std::string_view text = tok.text.substr(1, tok.text.size() - 1 - trailing);
        std::string out;
        out.reserve(text.size());
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r') {
                out.push_back('\n');
                if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
                continue;
            }
            out.push_back(text[i]);
        }
        return out;
    };
    auto cook = [&](const Token& tok, size_t trailing) {
        const std::string_view text = tok.text.substr(1, tok.text.size() - 1 - trailing);
        if (!tagged) return decodeStringLiteral(text, tok.span, /*isTemplate=*/true);
        std::string malformed;
        std::string cooked = decodeEscapes(text, /*isTemplate=*/true, malformed);
        if (!malformed.empty()) lit->uncooked.push_back(static_cast<uint32_t>(lit->quasis.size()));
        return cooked;
    };

    if (check(TokenKind::TemplateWhole)) {
        const Token& whole = advance();
        lit->quasis.push_back(cook(whole, 1));
        lit->rawQuasis.push_back(raw(whole, 1));
        lit->span = whole.span;
        return lit;
    }

    const Token& head = advance();
    lit->quasis.push_back(cook(head, 2));  // strips the `${`
    lit->rawQuasis.push_back(raw(head, 2));
    for (;;) {
        auto expr = parseExpr();
        if (!expr) return nullptr;
        lit->exprs.push_back(std::move(expr));

        if (check(TokenKind::TemplateMiddle)) {
            const Token& mid = advance();
            lit->quasis.push_back(cook(mid, 2));
            lit->rawQuasis.push_back(raw(mid, 2));
            continue;
        }
        if (check(TokenKind::TemplateTail)) {
            const Token& tail = advance();
            lit->quasis.push_back(cook(tail, 1));  // strips the closing backtick
            lit->rawQuasis.push_back(raw(tail, 1));
            lit->span = {lit->span.begin, tail.span.end};
            return lit;
        }
        error("expected '}' to close a template substitution");
        return nullptr;
    }
}
// The PropertyDefinition forms bronze has (ECMA-262 13.2.5): a written key
// with a value, a computed key with a value, the IdentifierReference
// shorthand, an accessor, a method, and a spread. Every value is an
// *AssignmentExpression*, so the commas between properties are the literal's
// own punctuation and never the comma operator.
ExprPtr Parser::parseObjectLit() {
    const Token& openToken = advance();  // '{'
    auto obj = std::make_unique<ObjectLit>();
    obj->span.begin = openToken.span.begin;

    const std::string homeName = "__home_" + std::to_string(objectHomeOrdinal_++);
    bool objectUsesSuper = false;

    auto methodName = [this](const std::string& key) {
        std::string prefix = fileId_ == 0 ? "obj." : "obj." + std::to_string(fileId_) + ".";
        return prefix + std::to_string(objectMethodOrdinal_++) + "." + key;
    };

    while (!check(TokenKind::RBrace) && !check(TokenKind::EndOfFile) && !diags_.hasErrors()) {
        ObjectProp prop;
        if (check(TokenKind::Star)) {
            const Token& star = advance();
            if (check(TokenKind::LBracket)) {
                advance();  // '['
                prop.keyExpr = parseAssign();
                if (!prop.keyExpr ||
                    !expect(TokenKind::RBracket, "']' after computed generator key")) {
                    return nullptr;
                }
                prop.key.clear();
            } else {
                const Token* genName = expectPropertyName("generator method name");
                if (!genName) return nullptr;
                prop.key = std::string(genName->text);
            }
            auto fn = std::make_unique<FunctionExpr>();
            fn->span.begin = star.span.begin;
            fn->kind = ast::FunctionKind::Method;
            fn->name = methodName(prop.key.empty() ? "computed" : prop.key);
            {
                ObjectMethodSuperScopeGuard superGuard(*this, homeName, &objectUsesSuper);
                if (!parseGeneratorTail(*fn)) return nullptr;
            }
            prop.isMethod = true;
            prop.value = std::move(fn);
            obj->props.push_back(std::move(prop));
            if (!match(TokenKind::Comma)) break;
            continue;
        }
        // `{ async m() {} }` — an async MethodDefinition (ECMA-262 15.8). The
        // shape demanded is `async`, a property name ON THE SAME LINE, and a
        // `(` — anything less and `async` stays the ordinary key it is:
        // `{ async: 1 }`, `{ async }` and `{ async() {} }` all name a
        // property called `async`.
        if (peek().isWord("async") && !peek(1).newlineBefore) {
            if (peek(1).kind == TokenKind::Star) {
                // The method's text begins at `async` (15.8), not at the `*`.
                const Span asyncKwSpan = advance().span;  // `async`
                advance();  // `*`
                if (check(TokenKind::LBracket)) {
                    advance();  // `[`
                    prop.keyExpr = parseAssign();
                    if (!prop.keyExpr ||
                        !expect(TokenKind::RBracket, "']' after computed async generator key")) {
                        return nullptr;
                    }
                    prop.key.clear();
                } else {
                    const Token* genName = expectPropertyName("async generator method name");
                    if (!genName) return nullptr;
                    prop.key = std::string(genName->text);
                }
                auto method = parseAsyncMethodTail(
                    methodName(prop.key.empty() ? "computed" : prop.key), asyncKwSpan,
                    /*clearSuper=*/true, /*isGenerator=*/true, homeName, &objectUsesSuper);
                if (!method) return nullptr;
                prop.isMethod = true;
                prop.value = std::move(method);
                obj->props.push_back(std::move(prop));
                if (!match(TokenKind::Comma)) break;
                continue;
            }
            if (peek(1).kind == TokenKind::LBracket) {
                const Span asyncKwSpan = advance().span;  // `async`
                advance();  // `[`
                prop.keyExpr = parseAssign();
                if (!prop.keyExpr ||
                    !expect(TokenKind::RBracket, "']' after computed async method key")) {
                    return nullptr;
                }
                auto method = parseAsyncMethodTail(methodName("computed"), asyncKwSpan,
                                                   /*clearSuper=*/true, false, homeName, &objectUsesSuper);
                if (!method) return nullptr;
                prop.isMethod = true;
                prop.value = std::move(method);
                obj->props.push_back(std::move(prop));
                if (!match(TokenKind::Comma)) break;
                continue;
            }
            const bool namedMethod = (isIdentifierName(peek(1).kind) ||
                                      peek(1).kind == TokenKind::StringLiteral) &&
                                     (peek(2).kind == TokenKind::LParen ||
                                      peek(2).kind == TokenKind::Less);
            if (namedMethod) {
                const Span asyncKwSpan = advance().span;  // `async`
                const Token& nameTok = advance();
                prop.key = nameTok.kind == TokenKind::StringLiteral
                               ? decodeStringLiteral(
                                     nameTok.text.substr(1, nameTok.text.size() - 2),
                                     nameTok.span)
                               : std::string(nameTok.text);
                // clearSuper: an object literal's home object is the literal,
                // so the enclosing class's `super` must not leak in — the
                // same rule parseMethodTail applies to the plain shorthand.
                auto method = parseAsyncMethodTail(methodName(prop.key), asyncKwSpan,
                                                   /*clearSuper=*/true, false, homeName, &objectUsesSuper);
                if (!method) return nullptr;
                prop.isMethod = true;
                prop.value = std::move(method);
                obj->props.push_back(std::move(prop));
                if (!match(TokenKind::Comma)) break;
                continue;
            }
        }
        if (check(TokenKind::LBracket)) {
            // `{ [e]: v }`. The key is not known here: ToPropertyKey runs on
            // whatever `e` evaluates to, at run time, and BEFORE `v` is
            // evaluated — which is why the key expression is a child of the
            // property rather than something the parser folds to text.
            const Token& openBracket = peek();
            advance();
            prop.keyExpr = parseAssign();
            if (!prop.keyExpr) return nullptr;
            if (!expect(TokenKind::RBracket, "']' after a computed property key")) return nullptr;
            if (check(TokenKind::LParen) || check(TokenKind::Less)) {
                auto method = parseMethodTail(methodName("computed"), openBracket.span, homeName, &objectUsesSuper);
                if (!method) return nullptr;
                prop.isMethod = true;
                prop.value = std::move(method);
                obj->props.push_back(std::move(prop));
            } else {
                if (!expect(TokenKind::Colon, "':' after a computed property key")) return nullptr;
                prop.value = parseAssign();
                if (!prop.value) return nullptr;
                obj->props.push_back(std::move(prop));
            }
        } else if (isIdentifierName(peek().kind)) {
            // A PropertyName is an IdentifierName (13.2.5), so a reserved word
            // is an ordinary key here — `{ return: f }` is what an iterator
            // object is written as. The three forms that are NOT keys, though,
            // want an IdentifierReference: `{ x }` and `{ x = 1 }` evaluate
            // the name, and no binding is spelled `return`.
            const Token& nameTok = advance();
            // (`of` has a token of its own for `for (x of y)` and is an
            // ordinary binding name everywhere else: `{ of }` is shorthand.)
            // `undefined` is an identifier (Parser::expect): `{ undefined }`
            // reads the binding, which lowering resolves like any name.
            const bool reserved = nameTok.kind != TokenKind::Identifier && nameTok.kind != TokenKind::KwOf &&
                                  nameTok.kind != TokenKind::KwUndefined;
            prop.key = std::string(nameTok.text);
            if ((nameTok.isWord("get") || nameTok.isWord("set")) &&
                (isIdentifierName(peek().kind) || check(TokenKind::StringLiteral) ||
                 check(TokenKind::NumberLiteral) || check(TokenKind::LBracket))) {
                // `get`/`set` are only contextual: `{ get: 1 }`, `{ get }` and
                // `{ get() {} }` all name an ordinary property, and only a
                // FOLLOWING property name makes this an accessor.
                const AccessorKind kind =
                    prop.key == "get" ? AccessorKind::Getter : AccessorKind::Setter;
                ObjectMethodSuperScopeGuard superGuard(*this, homeName, &objectUsesSuper);
                auto accessorFn = parseAccessorMember(kind, prop.key, &prop.keyExpr);
                if (!accessorFn) return nullptr;
                prop.accessor = kind;
                prop.value = std::move(accessorFn);
                obj->props.push_back(std::move(prop));
                if (!match(TokenKind::Comma)) break;
                continue;
            }
            if (check(TokenKind::LParen) || check(TokenKind::Less)) {
                // `{ m() {} }` — MethodDefinition shorthand (13.2.5, 15.4).
                // The property it defines is indistinguishable from
                // `m: function () {}`: enumerable, writable, and holding an
                // ordinary function object. The one thing that is not the
                // same is `super`, and parseMethodTail is where that is dealt
                // with.
                auto method = parseMethodTail(methodName(prop.key), nameTok.span, homeName, &objectUsesSuper);
                if (!method) return nullptr;
                prop.isMethod = true;
                prop.value = std::move(method);
                obj->props.push_back(std::move(prop));
                if (!match(TokenKind::Comma)) break;
                continue;
            }
            if (!reserved && (check(TokenKind::Assign) || check(TokenKind::Comma) || check(TokenKind::RBrace)) &&
                !checkIdentifierName(nameTok.text, nameTok.span)) {
                return nullptr;
            }
            if (!reserved && check(TokenKind::Assign)) {
                // `{ x = 1 }` is a CoverInitializedName: the cover grammar
                // admits it so that `({ x = 1 } = o)` can parse, and it is
                // never an object literal in its own right. It is parsed as
                // the assignment it looks like and FLAGGED, so the refinement
                // at the `=` can read the default off it and lowering can
                // refuse a literal that reaches it unrefined.
                advance();
                auto target = std::make_unique<Ident>();
                target->span = nameTok.span;
                target->name = prop.key;
                auto init = parseAssign();
                if (!init) return nullptr;
                auto cover = std::make_unique<Binary>();
                cover->span = {nameTok.span.begin, init->span.end};
                cover->op = BinaryOp::Assign;
                cover->lhs = std::move(target);
                cover->rhs = std::move(init);
                prop.coverInitialized = true;
                prop.value = std::move(cover);
                obj->props.push_back(std::move(prop));
                if (!match(TokenKind::Comma)) break;
                continue;
            }
            if (!reserved && (check(TokenKind::Comma) || check(TokenKind::RBrace))) {
                // `{ x }` — shorthand. The key is the identifier's text and
                // the value is that same identifier evaluated here, so the
                // two cannot disagree about which binding is meant.
                auto ident = std::make_unique<Ident>();
                ident->span = nameTok.span;
                ident->name = prop.key;
                prop.value = std::move(ident);
                prop.shorthand = true;
            } else {
                if (!expect(TokenKind::Colon, "':' after property key")) return nullptr;
                prop.value = parseAssign();
                if (!prop.value) return nullptr;
            }
            obj->props.push_back(std::move(prop));
        } else if (check(TokenKind::StringLiteral)) {
            const Token& nameTok = advance();
            prop.key = decodeStringLiteral(nameTok.text.substr(1, nameTok.text.size() - 2),
                                           nameTok.span);
            if (check(TokenKind::LParen)) {
                auto method = parseMethodTail(methodName(prop.key), nameTok.span, homeName, &objectUsesSuper);
                if (!method) return nullptr;
                prop.isMethod = true;
                prop.value = std::move(method);
                obj->props.push_back(std::move(prop));
                if (!match(TokenKind::Comma)) break;
                continue;
            }
            if (!expect(TokenKind::Colon, "':' after property key")) return nullptr;
            prop.value = parseAssign();
            if (!prop.value) return nullptr;
            obj->props.push_back(std::move(prop));
        } else if (check(TokenKind::NumberLiteral)) {
            // 13.2.5.5 makes the key ToPropertyKey of the literal's value: a
            // Number's ToString, or for a BigInt its decimal ToString (`{1n:
            // 0}` has the key "1"). Both are the runtime's formatting, not the
            // parser's, so the literal is kept as the key expression and the
            // key is computed from it as `[1n]` would be.
            const Token& numTok = peek();
            prop.keyExpr = parsePrimary();
            if (!prop.keyExpr) return nullptr;
            if (check(TokenKind::LParen)) {
                auto method = parseMethodTail(methodName("computed"), numTok.span, homeName, &objectUsesSuper);
                if (!method) return nullptr;
                prop.isMethod = true;
                prop.value = std::move(method);
                obj->props.push_back(std::move(prop));
                if (!match(TokenKind::Comma)) break;
                continue;
            }
            if (!expect(TokenKind::Colon, "':' after property key")) return nullptr;
            prop.value = parseAssign();
            if (!prop.value) return nullptr;
            obj->props.push_back(std::move(prop));
        } else if (check(TokenKind::Ellipsis)) {
            const Token& dots = advance();
            auto spread = std::make_unique<SpreadElement>();
            spread->argument = parseAssign();
            if (!spread->argument) return nullptr;
            spread->span = {dots.span.begin, spread->argument->span.end};
            prop.value = std::move(spread);
            obj->props.push_back(std::move(prop));
        } else {
            error("expected a property definition in an object literal");
            return nullptr;
        }
        if (!match(TokenKind::Comma)) break;
        if (ast::exactAs<const SpreadElement*>(obj->props.back().value.get())) obj->commaAfterSpread = true;
    }
    size_t protos = 0;
    for (const ObjectProp& p : obj->props) {
        if (p.key == "__proto__" && !p.keyExpr && !p.shorthand && !p.isMethod && !p.coverInitialized &&
            p.accessor == AccessorKind::None) {
            ++protos;
        }
    }
    obj->duplicateProto = protos > 1;

    if (!expect(TokenKind::RBrace, "'}' after object literal")) return nullptr;
    if (objectUsesSuper) {
        obj->homeName = homeName;
    }
    obj->span.end = peek().span.begin;
    return obj;
}

ExprPtr Parser::parseArrayLit() {
    const Token& openToken = advance();  // '['
    auto arr = std::make_unique<ArrayLit>();
    arr->span.begin = openToken.span.begin;

    while (!check(TokenKind::RBracket) && !check(TokenKind::EndOfFile) && !diags_.hasErrors()) {
        if (match(TokenKind::Comma)) {
            arr->elements.push_back(nullptr);
            continue;
        }
        // AssignmentExpression, for the same reason the argument list is:
        // a comma operator here would make `[1, 2, 3]` one element long.
        // A `...` element contributes several, so the list parses it.
        if (check(TokenKind::Ellipsis)) {
            const Token& dots = advance();
            auto spread = std::make_unique<SpreadElement>();
            spread->argument = parseAssign();
            if (!spread->argument) return nullptr;
            spread->span = {dots.span.begin, spread->argument->span.end};
            arr->elements.push_back(std::move(spread));
        } else {
            auto elemExpr = parseAssign();
            if (!elemExpr) return nullptr;
            arr->elements.push_back(std::move(elemExpr));
        }
        if (!match(TokenKind::Comma)) break;
        if (ast::exactAs<const SpreadElement*>(arr->elements.back().get())) arr->commaAfterSpread = true;
    }

    if (!expect(TokenKind::RBracket, "']' after array literal")) return nullptr;
    arr->span.end = peek().span.begin;
    return arr;
}

// `/ab+/gi` — one token, holding both delimiters and the flags.
//
// The pattern is taken VERBATIM. That is the whole difference between this and
// every other literal in this file: a string literal's `\n` denotes a newline
// and a regular expression's `\n` denotes the two characters the pattern
// grammar reads as one, so decoding here would destroy the pattern. The only
// conversion is UTF-8 to UTF-16, because a pattern speaks in code units.
ast::ExprPtr Parser::parseRegExpLiteral() {
    const Token& t = advance();
    auto lit = std::make_unique<RegExpLit>();
    lit->span = t.span;

    // The closing delimiter is the LAST `/` in the token, because the lexer
    // already found it and everything after it is an IdentifierPart run.
    const size_t close = t.text.rfind('/');
    if (close == std::string_view::npos || close == 0) {
        // Only reachable if the lexer diagnosed the literal and produced a
        // truncated token; the parser still refuses to invent a pattern.
        diags_.error(t.span, "malformed regular expression literal");
        return nullptr;
    }
    lit->pattern = std::string(t.text.substr(1, close - 1));
    lit->flags = std::string(t.text.substr(close + 1));

    // An empty body is `//`, which the lexer cannot produce (that is a line
    // comment). `/(?:)/` is what an empty pattern is spelled as, and a literal
    // that reached here with nothing between the slashes came from a
    // diagnosed token.
    if (lit->pattern.empty()) {
        diags_.error(t.span, "an empty regular expression literal is a line comment; "
                             "write /(?:)/ for a pattern that matches the empty string");
        return nullptr;
    }

    regex::Flags flags;
    std::string error;
    if (!regex::parseFlags(lit->flags, flags, error)) {
        diags_.error(t.span, error);
        return nullptr;
    }
    // UTF-8 to UTF-16, so the pattern compiler sees the code units a JavaScript
    // string is made of. Malformed bytes cannot occur: they would have been
    // rejected as source text long before this.
    regex::Units units;
    for (size_t i = 0; i < lit->pattern.size();) {
        const auto byte = static_cast<unsigned char>(lit->pattern[i]);
        uint32_t cp = byte;
        size_t width = 1;
        if (byte >= 0xF0) { cp = byte & 0x07u; width = 4; }
        else if (byte >= 0xE0) { cp = byte & 0x0Fu; width = 3; }
        else if (byte >= 0xC0) { cp = byte & 0x1Fu; width = 2; }
        if (i + width > lit->pattern.size()) width = 1;
        for (size_t k = 1; k < width; ++k) {
            cp = (cp << 6) | (static_cast<unsigned char>(lit->pattern[i + k]) & 0x3Fu);
        }
        i += width;
        if (cp > 0xFFFF) {
            cp -= 0x10000;
            units.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            units.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            units.push_back(static_cast<char16_t>(cp));
        }
    }
    if (!regex::compile(units, flags, error)) {
        diags_.error(t.span, "invalid regular expression: " + error);
        return nullptr;
    }
    return lit;
}

}  // namespace bronze

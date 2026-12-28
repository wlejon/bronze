#pragma once
#include <string_view>

#include "support/source.h"

namespace bronze {

// Token kinds for the TypeScript core. Grows as the parser grows; the lexer
// hard-errors (via DiagnosticSink) on anything it does not recognize.
enum class TokenKind {
    EndOfFile,
    Identifier,
    NumberLiteral,
    StringLiteral,
    // Template literals. A template is lexed as a SEQUENCE — the pieces
    // between the substitutions, with the substitutions' own tokens in
    // between — because a substitution holds an arbitrary expression, which
    // may itself contain a template. One token per whole template would
    // mean re-lexing its interior from a detached string, and every span
    // inside it would point at the wrong place.
    //   `abc`            -> TemplateWhole
    //   `a${x}b${y}c`    -> TemplateHead x TemplateMiddle y TemplateTail
    TemplateWhole,
    TemplateHead,
    TemplateMiddle,
    TemplateTail,
    // A regular expression literal, delimiters and flags included, as ONE
    // token: `/ab+/gi`. Its body is a second grammar and none of its characters
    // mean here what they mean in JavaScript, so the lexer's only job is to
    // find where it ends. Whether a `/` starts one at all is decided by the
    // PREVIOUS token — see `Lexer::regexAllowedAfter`.
    RegExpLiteral,

    // A PrivateIdentifier (ECMA-262 12.7.2): `#` immediately followed by an
    // IdentifierName, with no whitespace between them. ONE token rather than
    // `#` plus an identifier, because the two are only ever legal together and
    // the `#` is part of the name — `#x` and `x` are different names, and a
    // parser handed two tokens would have to re-check the adjacency the lexer
    // already knows. `text` keeps the `#`, so the name a diagnostic prints and
    // the name the class body declared are the same string.
    PrivateName,

    // JSX (lexer_jsx.cpp). A name in a tag, which may hold hyphens; an
    // attribute's string, which has entities instead of escapes; the text
    // between two tags; and the `>` that ends a whole element, a kind of its
    // own because an operand ends there and at no other `>`.
    JsxName,
    JsxString,
    JsxText,
    JsxElementEnd,
    At,  // @, which begins a decorator

    // A reserved word written with a unicode escape (`cl\u0061ss`). It is an
    // IdentifierName, so it may be a property's name, and nothing else: neither
    // the keyword it spells nor an identifier (ECMA-262 12.7.2).
    EscapedKeyword,

    // Keywords (kept alphabetical).
    KwBreak,
    KwCase,
    KwCatch,
    KwConst,
    KwContinue,
    KwDebugger,
    KwDefault,
    KwDo,
    KwElse,
    KwExport,
    KwFalse,
    KwFinally,
    KwFor,
    KwFunction,
    KwIf,
    KwImport,
    KwIn,
    KwInstanceof,
    KwLet,
    KwNew,
    KwNull,
    KwOf,
    KwReturn,
    KwSwitch,
    KwThrow,
    KwTrue,
    KwTry,
    KwTypeof,
    KwVoid,
    KwDelete,
    KwClass,
    KwExtends,
    KwSuper,
    KwThis,
    KwUndefined,
    KwVar,
    KwWhile,

    // Punctuation / operators.
    LParen,
    RParen,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    Comma,
    Semicolon,
    Ellipsis,  // ...
    Colon,
    Dot,
    Arrow,        // =>
    Assign,       // =
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    Less,
    Greater,
    LessEqual,
    GreaterEqual,
    EqualEqual,   // ==
    EqualEqualEqual,  // ===
    BangEqual,    // !=
    BangEqualEqual,   // !==
    AmpAmp,       // &&
    PipePipe,     // ||
    Question,     // ?
    QuestionQuestion, // ??
    QuestionDot,  // ?.
    Bang,         // !
    PlusPlus,     // ++
    MinusMinus,   // --
    PlusAssign,   // +=
    MinusAssign,  // -=
    StarAssign,   // *=
    SlashAssign,  // /=
    PercentAssign,// %=
    // Bitwise and shifts. `&` and `|` were previously lexed only as the second
    // character of `&&` and `||`, so `a & b` reported an unrecognized character
    // and named nothing.
    Amp,          // &
    Pipe,         // |
    Caret,        // ^
    Tilde,        // ~
    LessLess,     // <<
    GreaterGreater,        // >>
    GreaterGreaterGreater, // >>>
    AmpAssign,             // &=
    PipeAssign,            // |=
    CaretAssign,           // ^=
    LessLessAssign,        // <<=
    GreaterGreaterAssign,  // >>=
    GreaterGreaterGreaterAssign,  // >>>=
    StarStar,       // **
    StarStarAssign, // **=
    PipePipeAssign, // ||=
    AmpAmpAssign,   // &&=
    QuestionQuestionAssign, // ??=
};

const char* tokenKindName(TokenKind kind);

struct Token {
    TokenKind kind;
    Span span;
    std::string_view text;  // view into the SourceBuffer
    // Whether a line terminator separates this token from the one before it.
    // Trivia is discarded here, so the lexer is the only place that can still
    // see it, and automatic semicolon insertion is the only thing that needs it
    // — the grammar is otherwise whitespace-insensitive.
    bool newlineBefore = false;
    // A name written with a unicode escape, whose `text` is what it spells.
    bool escaped = false;

    // Whether this is the word a production reads (`async`, `get`, `from`).
    // Such a word is one only when written plainly (ECMA-262 5.1.5).
    bool isWord(std::string_view word) const {
        return kind == TokenKind::Identifier && !escaped && text == word;
    }
};

}  // namespace bronze

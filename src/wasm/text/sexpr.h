#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The text format's lexical layer: a source as a tree of parenthesized lists.

namespace bronze::wasm::wat {

class TextError : public std::runtime_error {
public:
    TextError(const std::string& message, uint32_t atLine, uint32_t atColumn)
        : std::runtime_error(message), line(atLine), column(atColumn) {}

    uint32_t line;
    uint32_t column;
};

struct Note;

struct Node {
    enum class Kind : uint8_t { Atom, String, List };

    Kind kind = Kind::Atom;
    uint32_t line = 0;  // from 1
    uint32_t column = 0;
    // An atom's characters (an identifier's with its `$`, a quoted one
    // unquoted), or a string's bytes.
    std::string text;
    std::vector<Node> items;
    // The annotations between the items that mean something here: `custom` and
    // `name`. Others are checked and left out.
    std::vector<Note> notes;

    bool isAtom() const { return kind == Kind::Atom; }
    bool isAtom(std::string_view what) const { return kind == Kind::Atom && text == what; }
    bool isId() const { return kind == Kind::Atom && !text.empty() && text[0] == '$'; }
    bool isString() const { return kind == Kind::String; }
    bool isList() const { return kind == Kind::List; }
    // Whether it is a list whose first item is the atom.
    bool isList(std::string_view first) const { return head() == first && isList(); }
    // A list's first item when that is an atom; empty otherwise.
    std::string_view head() const {
        return isList() && !items.empty() && items[0].isAtom() ? std::string_view(items[0].text) : std::string_view();
    }
};

struct Note {
    size_t before = 0;  // the index of the item it stands before
    Node node;          // a list whose first item is the annotation's name
};

// The top-level items of a source. Throws a TextError for a malformed one.
Node parseSource(std::string_view source);

[[noreturn]] void fail(const Node& at, const std::string& message);

// Walks a list's items.
class Cursor {
public:
    explicit Cursor(const Node& list, size_t first = 1) : list_(&list), at_(first) {}

    bool done() const { return at_ >= list_->items.size(); }
    size_t position() const { return at_; }
    size_t left() const { return done() ? 0 : list_->items.size() - at_; }
    const Node& list() const { return *list_; }
    // The next item, or the one `ahead` of it; null past the end.
    const Node* peek(size_t ahead = 0) const {
        return at_ + ahead < list_->items.size() ? &list_->items[at_ + ahead] : nullptr;
    }
    // Takes the next item, `what` naming what is missing when there is none.
    const Node& next(const char* what);
    // Takes the next item if it is such a one; null and nothing taken if not.
    const Node* takeList(std::string_view head);
    const Node* takeId();
    bool takeAtom(std::string_view text);
    const std::string& string(const char* what);
    // Fails unless everything has been taken.
    void finish() const;

private:
    const Node* list_;
    size_t at_;
};

// ---------------------------------------------------------------- Numbers

// Whether the atom starts as an integer would: a digit.
bool isNumeric(const Node& atom);
// An unsigned integer below 2^bits.
uint64_t parseUnsigned(const Node& atom, uint32_t bits);
// The two's complement of an integer in [-2^(bits-1), 2^bits).
uint64_t parseInteger(const Node& atom, uint32_t bits);
// The bits of a float literal, `nan` and `inf` included.
uint32_t parseF32(const Node& atom);
uint64_t parseF64(const Node& atom);

}  // namespace bronze::wasm::wat

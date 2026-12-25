#include "wasm/text/sexpr.h"

#include "wasm/reader.h"

namespace bronze::wasm::wat {

namespace {

// What the parser and the writer after it may recurse through.
constexpr size_t kMaxNesting = 4000;

bool isIdChar(char c) {
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return true;
    return std::string_view("!#$%&'*+-./:<=>?@\\^_`|~").find(c) != std::string_view::npos && c != '\0';
}

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void appendUtf8(std::string& out, uint32_t point) {
    const auto byte = [&](uint32_t b) { out += static_cast<char>(static_cast<unsigned char>(b)); };
    if (point < 0x80) {
        byte(point);
    } else if (point < 0x800) {
        byte(0xC0 | point >> 6);
        byte(0x80 | (point & 0x3F));
    } else if (point < 0x10000) {
        byte(0xE0 | point >> 12);
        byte(0x80 | (point >> 6 & 0x3F));
        byte(0x80 | (point & 0x3F));
    } else {
        byte(0xF0 | point >> 18);
        byte(0x80 | (point >> 12 & 0x3F));
        byte(0x80 | (point >> 6 & 0x3F));
        byte(0x80 | (point & 0x3F));
    }
}

bool validUtf8(std::string_view text) {
    return isValidUtf8(reinterpret_cast<const uint8_t*>(text.data()), static_cast<uint32_t>(text.size()));
}

class SourceParser {
public:
    explicit SourceParser(std::string_view source) : source_(source) {}

    Node run() {
        if (source_.size() > 0x7FFFFFFF) error("the source is too long");
        if (!validUtf8(source_)) error("malformed UTF-8 encoding");
        Node root;
        root.kind = Node::Kind::List;
        // The lists that are open, by the path of items to each.
        std::vector<Node*> open{&root};
        while (true) {
            skipBlank();
            if (atEnd()) break;
            Node& list = *open.back();
            const char c = source_[at_];
            if (c == ')') {
                if (open.size() == 1) error("unexpected token )");
                advance();
                open.pop_back();
                continue;
            }
            if (c == '(') {
                if (at_ + 1 < source_.size() && source_[at_ + 1] == '@') {
                    annotation(list);
                    continue;
                }
                Node made = here(Node::Kind::List);
                advance();
                if (open.size() >= kMaxNesting) error("lists are nested too deeply");
                list.items.push_back(std::move(made));
                open.push_back(&list.items.back());
                continue;
            }
            list.items.push_back(token(false));
        }
        if (open.size() != 1) error("unexpected end: a list is not closed");
        return root;
    }

private:
    [[noreturn]] void error(const std::string& message) const { throw TextError(message, line_, column_); }

    bool atEnd() const { return at_ >= source_.size(); }
    char current() const { return atEnd() ? '\0' : source_[at_]; }
    bool startsWith(std::string_view text) const { return source_.substr(at_, text.size()) == text; }

    void advance() {
        if (source_[at_] == '\n') {
            ++line_;
            column_ = 1;
        } else {
            ++column_;
        }
        ++at_;
    }

    Node here(Node::Kind kind) const {
        Node node;
        node.kind = kind;
        node.line = line_;
        node.column = column_;
        return node;
    }

    void skipBlank() {
        while (!atEnd()) {
            if (isSpace(source_[at_])) {
                advance();
            } else if (startsWith(";;")) {
                while (!atEnd() && source_[at_] != '\n' && source_[at_] != '\r') advance();
            } else if (startsWith("(;")) {
                uint32_t depth = 0;
                do {
                    if (atEnd()) error("unclosed comment");
                    const int step = startsWith("(;") ? 1 : startsWith(";)") ? -1 : 0;
                    advance();
                    if (step != 0) advance();
                    depth = step > 0 ? depth + 1 : step < 0 ? depth - 1 : depth;
                } while (depth != 0);
            } else {
                return;
            }
        }
    }

    // A string's bytes, from its opening quote.
    std::string quoted() {
        std::string out;
        advance();
        while (true) {
            if (atEnd()) error("unclosed string");
            const char c = source_[at_];
            if (c == '"') {
                advance();
                return out;
            }
            if (c == '\n') error("unclosed string");
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte == 0x7F) error("illegal control character");
            advance();
            if (c != '\\') {
                out += c;
                continue;
            }
            escape(out);
        }
    }

    void escape(std::string& out) {
        if (atEnd()) error("unclosed string");
        const char c = source_[at_];
        const int high = hexDigit(c);
        advance();
        if (high >= 0) {
            const int low = hexDigit(current());
            if (low < 0) error("illegal escape");
            advance();
            out += static_cast<char>(static_cast<unsigned char>(high * 16 + low));
            return;
        }
        switch (c) {
            case 't': out += '\t'; return;
            case 'n': out += '\n'; return;
            case 'r': out += '\r'; return;
            case '"':
            case '\'':
            case '\\': out += c; return;
            case 'u': break;
            default: error("illegal escape");
        }
        if (current() != '{') error("illegal escape");
        advance();
        uint32_t point = 0;
        bool digit = false;
        while (current() != '}') {
            const int value = hexDigit(current());
            if (value < 0 && !(current() == '_' && digit)) error("illegal escape");
            digit = value >= 0;
            if (digit) point = point * 16 + static_cast<uint32_t>(value);
            if (point > 0x10FFFF) error("illegal escape");
            advance();
        }
        if (!digit || (point >= 0xD800 && point < 0xE000)) error("illegal escape");
        advance();
        appendUtf8(out, point);
    }

    // An atom or a string. Tokens that touch are one reserved token, which
    // only an annotation may hold.
    Node token(bool inAnnotation) {
        const char first = source_[at_];
        Node node = here(Node::Kind::Atom);
        if (!isIdChar(first) && first != '"') {
            const bool punctuation = std::string_view(",;[]{}").find(first) != std::string_view::npos && first != '\0';
            if (!punctuation) error("illegal character");
            if (!inAnnotation) error("unknown operator");
            node.text = first;
            advance();
            return node;
        }
        const bool quotedId = startsWith("$\"");
        uint32_t strings = 0;
        uint32_t runs = 0;
        while (!atEnd() && (isIdChar(source_[at_]) || source_[at_] == '"')) {
            if (source_[at_] == '"') {
                node.text += quoted();
                ++strings;
            } else {
                while (!atEnd() && isIdChar(source_[at_])) {
                    node.text += source_[at_];
                    advance();
                }
                ++runs;
            }
        }
        if (strings == 0) {
            if (node.text == "$" && !inAnnotation) throw TextError("empty identifier", node.line, node.column);
            return node;
        }
        if (strings == 1 && runs == 0) {
            node.kind = Node::Kind::String;
            return node;
        }
        if (inAnnotation) return node;
        if (strings == 1 && runs == 1 && quotedId) {
            if (node.text == "$") throw TextError("empty identifier", node.line, node.column);
            if (!validUtf8(node.text)) throw TextError("malformed UTF-8 encoding", node.line, node.column);
            return node;
        }
        throw TextError("unknown operator " + node.text, node.line, node.column);
    }

    // From `(@`.
    void annotation(Node& into) {
        Node made = here(Node::Kind::List);
        advance();
        advance();
        Node name = here(Node::Kind::Atom);
        if (current() == '"') {
            name.text = quoted();
            if (!validUtf8(name.text)) error("malformed UTF-8 encoding");
        } else {
            while (!atEnd() && isIdChar(source_[at_])) {
                name.text += source_[at_];
                advance();
            }
        }
        if (name.text.empty()) error("empty annotation id");
        made.items.push_back(std::move(name));
        std::vector<Node*> open{&made};
        while (!open.empty()) {
            skipBlank();
            if (atEnd()) error("unclosed annotation");
            if (source_[at_] == ')') {
                advance();
                open.pop_back();
            } else if (source_[at_] == '(') {
                if (open.size() >= kMaxNesting) error("lists are nested too deeply");
                Node list = here(Node::Kind::List);
                advance();
                open.back()->items.push_back(std::move(list));
                open.push_back(&open.back()->items.back());
            } else {
                open.back()->items.push_back(token(true));
            }
        }
        const std::string& kind = made.items[0].text;
        if (kind == "custom" || kind == "name") into.notes.push_back({into.items.size(), std::move(made)});
    }

    std::string_view source_;
    size_t at_ = 0;
    uint32_t line_ = 1;
    uint32_t column_ = 1;
};

}  // namespace

Node parseSource(std::string_view source) { return SourceParser(source).run(); }

void fail(const Node& at, const std::string& message) { throw TextError(message, at.line, at.column); }

const Node& Cursor::next(const char* what) {
    if (done()) fail(*list_, std::string("unexpected end of a list: expected ") + what);
    return list_->items[at_++];
}

const Node* Cursor::takeList(std::string_view head) {
    const Node* node = peek();
    if (!node || !node->isList(head)) return nullptr;
    ++at_;
    return node;
}

const Node* Cursor::takeId() {
    const Node* node = peek();
    if (!node || !node->isId()) return nullptr;
    ++at_;
    return node;
}

bool Cursor::takeAtom(std::string_view text) {
    const Node* node = peek();
    if (!node || !node->isAtom(text)) return false;
    ++at_;
    return true;
}

const std::string& Cursor::string(const char* what) {
    const Node& node = next(what);
    if (!node.isString()) fail(node, std::string("unexpected token: expected ") + what);
    return node.text;
}

void Cursor::finish() const {
    if (const Node* extra = peek()) {
        fail(*extra, extra->isList() ? "unexpected token (" + std::string(extra->head())
                                     : "unexpected token " + extra->text);
    }
}

}  // namespace bronze::wasm::wat

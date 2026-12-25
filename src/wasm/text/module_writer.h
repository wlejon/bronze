#pragma once

#include "wasm/opcodes.h"
#include "wasm/text/sexpr.h"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Encodes a module's list in the binary format. Internal to text/.

namespace bronze::wasm::wat {

class Bytes {
public:
    void u8(uint32_t v) { data.push_back(static_cast<uint8_t>(v)); }
    void u32(uint64_t v) { unsignedLeb(v); }
    void unsignedLeb(uint64_t v) {
        do {
            const auto low = static_cast<uint32_t>(v & 0x7F);
            v >>= 7;
            u8(v != 0 ? low | 0x80 : low);
        } while (v != 0);
    }
    void signedLeb(int64_t v) {
        while (true) {
            const auto low = static_cast<uint32_t>(v & 0x7F);
            v >>= 7;
            const bool last = (v == 0 && (low & 0x40) == 0) || (v == -1 && (low & 0x40) != 0);
            u8(last ? low : low | 0x80);
            if (last) return;
        }
    }
    void fixed(uint64_t v, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) u8(static_cast<uint32_t>(v >> (8 * i) & 0xFF));
    }
    void append(const Bytes& other) { data.insert(data.end(), other.data.begin(), other.data.end()); }
    void text(std::string_view s) {
        u32(s.size());
        data.insert(data.end(), s.begin(), s.end());
    }
    // An instruction's opcode, by its number in opcodes.inc.
    void op(Op which);

    std::vector<uint8_t> data;
};

// An index space: how many entries it has, and their identifiers.
struct Space {
    explicit Space(const char* what) : kind(what) {}

    const char* kind;
    uint32_t count = 0;
    std::unordered_map<std::string, uint32_t> names;

    // The next entry, named by `id` when there is one.
    uint32_t add(const Node* id);
    uint32_t find(const Node& index) const;
};

// A signature as the type section has it, and the parameters' identifiers.
struct TypeUse {
    uint32_t type = 0;
    std::vector<const Node*> paramIds;  // null for an unnamed one; empty when not listed here
    uint32_t paramCount = 0;
};

class ModuleWriter {
public:
    ModuleWriter() = default;
    std::vector<uint8_t> write(const Node& list, size_t first);

private:
    friend class CodeWriter;

    enum Section : uint32_t {
        kCustomSection,
        kType,
        kImport,
        kFunction,
        kTable,
        kMemory,
        kGlobal,
        kExport,
        kStart,
        kElement,
        kCode,
        kData,
        kDataCount,
        kTag,
        kSections,
    };
    struct SectionBytes {
        uint32_t count = 0;
        Bytes bytes;
    };
    // `(@custom ...)`: before or after a section, by its place in the order.
    struct Custom {
        uint32_t place = 0;  // twice the section's order, one more for after
        std::string name;
        std::string payload;
    };
    // What the text says of a type: enough to look up fields and to compare.
    struct TypeInfo {
        std::string function;  // a function type's encoding after its form; empty for others
        uint32_t paramCount = 0;
        std::map<std::string, uint32_t> fields;
        uint32_t fieldCount = 0;
        bool isFunction = false;
    };

    // module_writer.cpp
    void declare(const Node& field);
    void declareInline(const Node& node, Space& space);
    void encode(const Node& node);
    void importField(const Node& node);
    void functionField(const Node& node);
    void tableField(const Node& node);
    void memoryField(const Node& node);
    void globalField(const Node& node);
    void tagField(const Node& node);
    void exportField(const Node& node);
    void elementField(const Node& node);
    void dataField(const Node& node);
    void custom(const Node& note);
    // The `(export "name")`s, and the `(import "m" "n")` if there is one, whose
    // names are then in the import section.
    bool inlineNames(Cursor& c, uint32_t externKind, uint32_t index);
    void addExport(const Node& at, const std::string& name, uint32_t externKind, uint32_t index);
    void name(Bytes& out, const Node& at, const std::string& text);
    // Takes `i32` or `i64` before limits; whether it is i64.
    static bool addressType(Cursor& c);
    static void limits(Cursor& c, Bytes& out, bool is64, bool isMemory);
    // Of `count` pages or entries and no more.
    static void exactLimits(Bytes& out, bool is64, uint64_t count);
    void tableType(Cursor& c, Bytes& out);
    void globalType(Cursor& c, Bytes& out);
    // The rest of an import: the type after its kind.
    void externType(Cursor& c, uint32_t externKind, Bytes& out);
    // `(offset e)` or one folded instruction, with its end; false for neither.
    bool offset(Cursor& c, Bytes& out);
    // Everything left, as an expression with its end.
    void constExpr(Cursor& c, Bytes& out);
    static void zeroOffset(Bytes& out, bool is64);
    // An element segment's entries: function indices, or expressions.
    struct Elements {
        bool expressions = false;
        Bytes type;
        std::vector<uint32_t> functions;
        std::vector<Bytes> entries;
        uint64_t count() const { return expressions ? entries.size() : functions.size(); }
        // Whether the type is the one the shorter encodings leave out.
        bool plainType() const { return type.data.size() == 1 && type.data[0] == 0x70; }
    };
    void elementItems(Cursor& c, Elements& out);
    // `at` is null for a segment that is not active.
    void writeElements(const Bytes* at, uint32_t table, bool declarative, const Elements& items);
    void writeData(const Bytes* at, uint32_t memory, const std::string& bytes);
    static std::string strings(Cursor& c);
    void nameSection(Bytes& out) const;
    std::vector<uint8_t> finish();

    // type_writer.cpp
    void declareTypes(const Node& node);
    void typeDefinition(const Node& node, Bytes& out);
    void compositeType(const Node& node, Bytes& out, TypeInfo& info);
    void fieldType(const Node& node, Bytes& out);
    void valueType(const Node& node, Bytes& out);
    void referenceType(const Node& node, Bytes& out);
    static bool isReferenceType(const Node& node);
    // As a signed LEB: a type index or an abstract heap type.
    void heapType(const Node& node, Bytes& out);
    // `(type x)? (param ...)* (result ...)*`. `named`: whether parameters may
    // have identifiers.
    TypeUse typeUse(Cursor& c, bool named);
    struct Signature {
        Bytes params;
        Bytes results;
        uint32_t paramCount = 0;
        uint32_t resultCount = 0;
        std::vector<const Node*> ids;
        std::string encoding() const;
    };
    void signature(Cursor& c, Signature& out, bool named);
    uint32_t internFunction(const Signature& s);

    std::array<SectionBytes, kSections> sections_;
    std::vector<Custom> customs_;
    std::vector<TypeInfo> types_;
    // Of the plain function types: where a type use without `(type x)` finds
    // its own.
    std::unordered_map<std::string, uint32_t> plainFunctions_;
    Bytes implicitTypes_;
    uint32_t implicitCount_ = 0;
    Space typeSpace_{"type"};
    Space functions_{"function"};
    Space tables_{"table"};
    Space memories_{"memory"};
    Space globals_{"global"};
    Space tags_{"tag"};
    Space elements_{"elem segment"};
    Space datas_{"data segment"};
    std::map<uint32_t, std::string> functionNotes_;  // `(@name "...")`
    std::string moduleName_;
    std::vector<std::vector<std::pair<uint32_t, std::string>>> localNames_;  // by function
    // The entries of each space the fields have taken so far.
    uint32_t nextFunction_ = 0;
    uint32_t nextTable_ = 0;
    uint32_t nextMemory_ = 0;
    uint32_t nextGlobal_ = 0;
    uint32_t nextTag_ = 0;
    bool started_ = false;
    bool defined_ = false;  // whether anything but an import has been declared
};

// Encodes instructions: a function's body or a constant expression.
class CodeWriter {
public:
    CodeWriter(ModuleWriter& owner, Bytes& out) : m_(owner), out_(&out), locals_("local") {}

    // The items from `c` on, without the `end` after them.
    void instructions(Cursor& c);
    // One folded instruction.
    void folded(const Node& node);

    Space& locals() { return locals_; }

private:
    struct Label {
        std::string id;
        bool isIf = false;
        bool isTry = false;
    };

    void plain(Cursor& c, std::vector<size_t>& open);
    // The opcode and immediates of the instruction `name`, whose immediates are
    // next.
    void instruction(const Node& name, Cursor& c);
    void blockType(Cursor& c);
    void openLabel(Cursor& c, bool isIf);
    void catches(Cursor& c);
    void foldedIf(const Node& node);
    // `(try (do ...) (catch x ...)* (catch_all ...)?)`, or `(delegate l)` in
    // place of the catches.
    void foldedTry(const Node& node);
    uint32_t label(const Node& index) const;
    void memoryAccess(const Node& name, const OpInfo& info, Cursor& c);
    // Takes the next item as an index of the space if it is one.
    bool takeIndex(Cursor& c, const Space& space, uint32_t& index);
    uint32_t needIndex(Cursor& c, const Space& space);
    void vectorConst(Cursor& c);
    void castTarget(const Node& name, Op op, Cursor& c);
    static bool isIndex(const Node* node) { return node && (node->isId() || isNumeric(*node)); }

    ModuleWriter& m_;
    Bytes* out_;
    Space locals_;
    std::vector<Label> labels_;
};

}  // namespace bronze::wasm::wat

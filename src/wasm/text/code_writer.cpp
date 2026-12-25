#include "wasm/text/module_writer.h"

#include <bit>

// Instructions, flat and folded.

namespace bronze::wasm::wat {

namespace {

// The instructions by their text names. Of two with one name (`select`,
// `ref.test`, `ref.cast`), the first.
const std::unordered_map<std::string_view, Op>& opsByName() {
    static const std::unordered_map<std::string_view, Op> table = [] {
        std::unordered_map<std::string_view, Op> made;
#define X(id, code, text, sig, imm, arg) made.emplace(text, Op::id);
#include "wasm/opcodes.inc"
#undef X
        return made;
    }();
    return table;
}

bool hasPrefix(const Node* node, std::string_view prefix) {
    return node && node->isAtom() && std::string_view(node->text).substr(0, prefix.size()) == prefix;
}

// The number after `offset=` or `align=`.
uint64_t keyed(const Node& node, size_t prefix) {
    Node number;
    number.line = node.line;
    number.column = node.column;
    number.text = node.text.substr(prefix);
    return parseUnsigned(number, 64);
}

}  // namespace

void Bytes::op(Op which) {
    const auto code = static_cast<uint32_t>(which);
    if (code < 0x100) return u8(code);
    if (code >= 0x500) {
        u8(0xFD);
        return u32(code - 0x400);
    }
    static constexpr uint8_t kPrefix[5] = {0, 0xFC, 0xFD, 0xFE, 0xFB};
    u8(kPrefix[code >> 8]);
    u32(code & 0xFF);
}

bool CodeWriter::takeIndex(Cursor& c, const Space& space, uint32_t& index) {
    if (!isIndex(c.peek())) return false;
    index = space.find(c.next("an index"));
    return true;
}

uint32_t CodeWriter::needIndex(Cursor& c, const Space& space) { return space.find(c.next("an index")); }

uint32_t CodeWriter::label(const Node& index) const {
    if (!index.isId()) return static_cast<uint32_t>(parseUnsigned(index, 32));
    for (size_t i = labels_.size(); i-- > 0;) {
        if (labels_[i].id == index.text) return static_cast<uint32_t>(labels_.size() - 1 - i);
    }
    fail(index, "unknown label " + index.text);
}

void CodeWriter::openLabel(Cursor& c, bool isIf) {
    const Node* id = c.takeId();
    labels_.push_back({id ? id->text : std::string(), isIf, false});
}

void CodeWriter::blockType(Cursor& c) {
    const Node* next = c.peek();
    if (next && next->isList("type")) {
        out_->signedLeb(m_.typeUse(c, false).type);
        return;
    }
    ModuleWriter::Signature s;
    m_.signature(c, s, false);
    if (s.paramCount == 0 && s.resultCount == 0) {
        out_->u8(0x40);
    } else if (s.paramCount == 0 && s.resultCount == 1) {
        out_->append(s.results);
    } else {
        out_->signedLeb(m_.internFunction(s));
    }
}

void CodeWriter::catches(Cursor& c) {
    static constexpr std::string_view kKinds[4] = {"catch", "catch_ref", "catch_all", "catch_all_ref"};
    Bytes clauses;
    uint32_t count = 0;
    // A clause's label is outside the try_table's own.
    const Label own = labels_.back();
    labels_.pop_back();
    for (bool found = true; found;) {
        found = false;
        for (uint32_t kind = 0; kind < 4 && !found; ++kind) {
            const Node* clause = c.takeList(kKinds[kind]);
            if (!clause) continue;
            found = true;
            Cursor items(*clause);
            clauses.u8(kind);
            if (kind < 2) clauses.u32(needIndex(items, m_.tags_));
            clauses.u32(label(items.next("a label")));
            items.finish();
            ++count;
        }
    }
    labels_.push_back(own);
    out_->u32(count);
    out_->append(clauses);
}

void CodeWriter::instructions(Cursor& c) {
    const size_t before = labels_.size();
    std::vector<size_t> open;
    while (!c.done()) {
        const Node* node = c.peek();
        if (node->isList()) {
            folded(c.next("an instruction"));
        } else {
            plain(c, open);
        }
    }
    if (labels_.size() != before) fail(c.list(), "unexpected end: a block has no end");
}

// One instruction of the flat form. `open` holds the blocks this list opened.
void CodeWriter::plain(Cursor& c, std::vector<size_t>& open) {
    const Node& name = c.next("an instruction");
    if (!name.isAtom()) fail(name, "unexpected token: expected an instruction");
    const bool isIf = name.text == "if";
    const bool isTry = name.text == "try";
    if (!open.empty() && labels_.back().isTry) {
        if (name.text == "catch" || name.text == "catch_all") {
            out_->op(opsByName().at(name.text));
            if (name.text == "catch") out_->u32(needIndex(c, m_.tags_));
            return;
        }
        if (name.text == "delegate") {
            open.pop_back();
            labels_.pop_back();
            out_->op(Op::Delegate);
            return out_->u32(label(c.next("a label")));
        }
    }
    if (isIf || isTry || name.text == "block" || name.text == "loop" || name.text == "try_table") {
        out_->op(opsByName().at(name.text));
        openLabel(c, isIf);
        labels_.back().isTry = isTry;
        open.push_back(labels_.size());
        blockType(c);
        if (name.text == "try_table") catches(c);
        return;
    }
    if (name.text == "end" || name.text == "else") {
        const bool isEnd = name.text == "end";
        if (open.empty() || (!isEnd && !labels_.back().isIf)) fail(name, "unexpected token " + name.text);
        if (const Node* id = c.takeId()) {
            if (id->text != labels_.back().id) fail(*id, "mismatching label " + id->text);
        }
        out_->u8(isEnd ? 0x0B : 0x05);
        if (isEnd) {
            open.pop_back();
            labels_.pop_back();
        } else {
            labels_.back().isIf = false;
        }
        return;
    }
    instruction(name, c);
}

void CodeWriter::foldedIf(const Node& node) {
    Cursor c(node);
    openLabel(c, true);
    // The type goes after the condition, which is outside the label.
    Bytes type;
    Bytes* const out = out_;
    out_ = &type;
    blockType(c);
    out_ = out;
    const Label own = labels_.back();
    labels_.pop_back();
    while (c.peek() && !c.peek()->isList("then")) {
        const Node& operand = c.next("(then");
        if (!operand.isList()) fail(operand, "unexpected token " + operand.text);
        folded(operand);
    }
    labels_.push_back(own);
    out_->op(Op::If);
    out_->append(type);
    const Node* then = c.takeList("then");
    if (!then) fail(node, "unexpected token: an if without (then");
    Cursor thenItems(*then);
    instructions(thenItems);
    if (const Node* otherwise = c.takeList("else")) {
        out_->u8(0x05);
        Cursor elseItems(*otherwise);
        instructions(elseItems);
    }
    c.finish();
    out_->u8(0x0B);
    labels_.pop_back();
}

void CodeWriter::foldedTry(const Node& node) {
    Cursor c(node);
    out_->op(Op::Try);
    openLabel(c, false);
    blockType(c);
    const Node* body = c.takeList("do");
    if (!body) fail(node, "unexpected token: a try without (do");
    Cursor bodyItems(*body);
    instructions(bodyItems);
    if (const Node* outer = c.takeList("delegate")) {
        labels_.pop_back();
        Cursor items(*outer);
        out_->op(Op::Delegate);
        out_->u32(label(items.next("a label")));
        items.finish();
        return c.finish();
    }
    while (const Node* clause = c.takeList("catch")) {
        Cursor items(*clause);
        out_->op(Op::Catch);
        out_->u32(needIndex(items, m_.tags_));
        instructions(items);
    }
    if (const Node* clause = c.takeList("catch_all")) {
        Cursor items(*clause);
        out_->op(Op::CatchAll);
        instructions(items);
    }
    c.finish();
    out_->op(Op::End);
    labels_.pop_back();
}

void CodeWriter::folded(const Node& node) {
    if (!node.isList() || node.items.empty() || !node.items[0].isAtom()) {
        fail(node, "unexpected token: expected an instruction");
    }
    const Node& name = node.items[0];
    if (name.text == "if") return foldedIf(node);
    if (name.text == "try") return foldedTry(node);
    if (name.text == "end" || name.text == "else" || name.text == "then") fail(name, "unexpected token " + name.text);
    Cursor c(node);
    if (name.text == "block" || name.text == "loop" || name.text == "try_table") {
        out_->op(opsByName().at(name.text));
        openLabel(c, false);
        blockType(c);
        if (name.text == "try_table") catches(c);
        instructions(c);
        out_->u8(0x0B);
        labels_.pop_back();
        return;
    }
    Bytes own;
    Bytes* const out = out_;
    out_ = &own;
    instruction(name, c);
    out_ = out;
    while (!c.done()) {
        const Node& operand = c.next("an operand");
        if (!operand.isList()) fail(operand, "unexpected token " + operand.text);
        folded(operand);
    }
    out_->append(own);
}

void CodeWriter::memoryAccess(const Node& name, const OpInfo& info, Cursor& c) {
    const Node* first = c.peek();
    const Node* second = c.peek(1);
    // A number alone before a lane operation's end is its lane.
    const bool isLane = info.imm == Imm::MemoryLane && first && !first->isId() &&
                        !(second && isNumeric(*second)) && !hasPrefix(second, "offset=") &&
                        !hasPrefix(second, "align=");
    uint32_t memory = 0;
    if (!isLane) takeIndex(c, m_.memories_, memory);
    uint64_t offset = 0;
    uint32_t align = info.arg;
    if (hasPrefix(c.peek(), "offset=")) offset = keyed(c.next("an offset"), 7);
    if (hasPrefix(c.peek(), "align=")) {
        const Node& node = c.next("an alignment");
        const uint64_t bytes = keyed(node, 6);
        if (!std::has_single_bit(bytes)) fail(node, "alignment must be a power of two");
        align = static_cast<uint32_t>(std::countr_zero(bytes));
    }
    if (align > 31) fail(name, "alignment must not be larger than natural");
    out_->u32(memory != 0 ? align | 0x40 : align);
    if (memory != 0) out_->u32(memory);
    out_->u32(offset);
}

void CodeWriter::vectorConst(Cursor& c) {
    const Node& shape = c.next("a vector shape");
    static constexpr struct {
        std::string_view text;
        uint32_t lanes;
        bool isFloat;
    } kShapes[] = {{"i8x16", 16, false}, {"i16x8", 8, false}, {"i32x4", 4, false},
                   {"i64x2", 2, false},  {"f32x4", 4, true},  {"f64x2", 2, true}};
    for (const auto& entry : kShapes) {
        if (!shape.isAtom(entry.text)) continue;
        const uint32_t bytes = 16 / entry.lanes;
        for (uint32_t i = 0; i < entry.lanes; ++i) {
            const Node& lane = c.next("a lane");
            if (!lane.isAtom()) fail(lane, "wrong number of lane literals");
            out_->fixed(!entry.isFloat ? parseInteger(lane, bytes * 8)
                        : bytes == 4   ? parseF32(lane)
                                       : parseF64(lane),
                        bytes);
        }
        return;
    }
    fail(shape, "unexpected token: expected a vector shape");
}

// ref.test and ref.cast have an opcode for each nullability; the branches have
// it in a byte of flags.
void CodeWriter::castTarget(const Node& name, Op op, Cursor& c) {
    const bool branch = op == Op::BrOnCast || op == Op::BrOnCastFail;
    uint32_t target = 0;
    if (branch) target = label(c.next("a label"));
    Bytes heaps;
    uint32_t flags = 0;
    for (uint32_t i = 0; i < (branch ? 2u : 1u); ++i) {
        Bytes type;
        m_.referenceType(c.next("a reference type"), type);
        const uint32_t lead = type.data[0];
        if (lead != 0x63 && lead != 0x64) {
            heaps.u8(lead);  // the abstract nullable types' shorthand is their heap type
        } else {
            heaps.data.insert(heaps.data.end(), type.data.begin() + 1, type.data.end());
        }
        if (lead != 0x64) flags |= 1u << i;
    }
    if (branch) {
        out_->op(op);
        out_->u8(flags);
        out_->u32(target);
    } else if (op == Op::RefTest || op == Op::RefCast) {
        const Op nullable = op == Op::RefTest ? Op::RefTestNull : Op::RefCastNull;
        out_->op(flags != 0 ? nullable : op);
    } else {
        fail(name, "unknown operator " + name.text);
    }
    out_->append(heaps);
}

void CodeWriter::instruction(const Node& name, Cursor& c) {
    const auto found = opsByName().find(name.text);
    if (found == opsByName().end()) fail(name, "unknown operator " + name.text);
    const Op op = found->second;
    if (op == Op::Catch || op == Op::CatchAll || op == Op::Delegate) fail(name, "unexpected token " + name.text);
    const OpInfo& info = opInfo(op);
    const auto number = static_cast<uint32_t>(op);
    if (number >= static_cast<uint32_t>(Op::RefTest) && number <= static_cast<uint32_t>(Op::BrOnCastFail)) {
        return castTarget(name, op, c);
    }
    if (op == Op::Select) {
        const Node* next = c.peek();
        if (!next || !next->isList("result")) return out_->op(Op::Select);
        ModuleWriter::Signature s;
        m_.signature(c, s, false);
        out_->op(Op::SelectTyped);
        out_->u32(s.resultCount);
        return out_->append(s.results);
    }
    out_->op(op);

    switch (info.imm) {
        case Imm::None: return;
        case Imm::Memory:
        case Imm::AtomicMemory: return memoryAccess(name, info, c);
        case Imm::MemoryLane:
            memoryAccess(name, info, c);
            return out_->u8(static_cast<uint32_t>(parseUnsigned(c.next("a lane index"), 8)));
        case Imm::Lane: return out_->u8(static_cast<uint32_t>(parseUnsigned(c.next("a lane index"), 8)));
        case Imm::Bytes16:
            if (op == Op::V128Const) return vectorConst(c);
            for (uint32_t i = 0; i < 16; ++i) {
                out_->u8(static_cast<uint32_t>(parseUnsigned(c.next("a lane index"), 8)));
            }
            return;
        case Imm::Special: break;
    }

    // A segment or table instruction's two indices, the first of which may be
    // left out.
    const auto pair = [&](const Space& outer, uint32_t& outerIndex) {
        outerIndex = 0;
        if (isIndex(c.peek(1))) takeIndex(c, outer, outerIndex);
    };
    // Both or neither.
    const auto both = [&](const Space& space) {
        uint32_t to = 0;
        uint32_t from = 0;
        if (takeIndex(c, space, to)) from = needIndex(c, space);
        out_->u32(to);
        out_->u32(from);
    };
    uint32_t index = 0;
    switch (op) {
        case Op::Br:
        case Op::BrIf:
        case Op::Rethrow:
        case Op::BrOnNull:
        case Op::BrOnNonNull: return out_->u32(label(c.next("a label")));
        case Op::BrTable: {
            std::vector<uint32_t> targets{label(c.next("a label"))};
            while (isIndex(c.peek())) targets.push_back(label(c.next("a label")));
            out_->u32(targets.size() - 1);
            for (const uint32_t target : targets) out_->u32(target);
            return;
        }
        case Op::Call:
        case Op::ReturnCall:
        case Op::RefFunc: return out_->u32(needIndex(c, m_.functions_));
        case Op::CallRef:
        case Op::ReturnCallRef: return out_->u32(needIndex(c, m_.typeSpace_));
        case Op::CallIndirect:
        case Op::ReturnCallIndirect: {
            takeIndex(c, m_.tables_, index);
            out_->u32(m_.typeUse(c, false).type);
            return out_->u32(index);
        }
        case Op::Throw: return out_->u32(needIndex(c, m_.tags_));
        case Op::LocalGet:
        case Op::LocalSet:
        case Op::LocalTee: return out_->u32(needIndex(c, locals_));
        case Op::GlobalGet:
        case Op::GlobalSet: return out_->u32(needIndex(c, m_.globals_));
        case Op::TableGet:
        case Op::TableSet:
        case Op::TableSize:
        case Op::TableGrow:
        case Op::TableFill:
            takeIndex(c, m_.tables_, index);
            return out_->u32(index);
        case Op::TableCopy: return both(m_.tables_);
        case Op::MemoryCopy: return both(m_.memories_);
        case Op::TableInit: {
            pair(m_.tables_, index);
            out_->u32(needIndex(c, m_.elements_));
            return out_->u32(index);
        }
        case Op::MemoryInit: {
            pair(m_.memories_, index);
            out_->u32(needIndex(c, m_.datas_));
            return out_->u32(index);
        }
        case Op::ElemDrop: return out_->u32(needIndex(c, m_.elements_));
        case Op::DataDrop: return out_->u32(needIndex(c, m_.datas_));
        case Op::MemorySize:
        case Op::MemoryGrow:
        case Op::MemoryFill:
            takeIndex(c, m_.memories_, index);
            return out_->u32(index);
        case Op::AtomicFence: return out_->u8(0);
        case Op::RefNull: return m_.heapType(c.next("a heap type"), *out_);
        case Op::I32Const:
            return out_->signedLeb(static_cast<int32_t>(static_cast<uint32_t>(parseInteger(c.next("a number"), 32))));
        case Op::I64Const: return out_->signedLeb(static_cast<int64_t>(parseInteger(c.next("a number"), 64)));
        case Op::F32Const: return out_->fixed(parseF32(c.next("a number")), 4);
        case Op::F64Const: return out_->fixed(parseF64(c.next("a number")), 8);
        case Op::StructNew:
        case Op::StructNewDefault:
        case Op::ArrayNew:
        case Op::ArrayNewDefault:
        case Op::ArrayGet:
        case Op::ArrayGetS:
        case Op::ArrayGetU:
        case Op::ArraySet:
        case Op::ArrayFill: return out_->u32(needIndex(c, m_.typeSpace_));
        case Op::StructGet:
        case Op::StructGetS:
        case Op::StructGetU:
        case Op::StructSet: {
            const uint32_t type = needIndex(c, m_.typeSpace_);
            const Node& field = c.next("a field index");
            out_->u32(type);
            if (!field.isId()) return out_->u32(parseUnsigned(field, 32));
            if (type < m_.types_.size()) {
                const auto place = m_.types_[type].fields.find(field.text);
                if (place != m_.types_[type].fields.end()) return out_->u32(place->second);
            }
            fail(field, "unknown field " + field.text);
        }
        case Op::ArrayNewFixed:
            out_->u32(needIndex(c, m_.typeSpace_));
            return out_->u32(parseUnsigned(c.next("a length"), 32));
        case Op::ArrayCopy:
            out_->u32(needIndex(c, m_.typeSpace_));
            return out_->u32(needIndex(c, m_.typeSpace_));
        case Op::ArrayNewData:
        case Op::ArrayInitData:
            out_->u32(needIndex(c, m_.typeSpace_));
            return out_->u32(needIndex(c, m_.datas_));
        case Op::ArrayNewElem:
        case Op::ArrayInitElem:
            out_->u32(needIndex(c, m_.typeSpace_));
            return out_->u32(needIndex(c, m_.elements_));
        default: return;  // no immediates
    }
}

}  // namespace bronze::wasm::wat

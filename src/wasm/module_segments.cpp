#include "wasm/module_decoder.h"

#include <cstring>

// The sections that hold constant expressions: globals and the two kinds of
// segment.

namespace bronze::wasm {

template <typename TypeAt>
bool ModuleDecoder::popConst(Op op, uint32_t at, uint32_t need, TypeAt typeAt) {
    const size_t have = constStack_.size();
    if (have < need) {
        return r_.fail(at, formatMessage("not enough arguments on the stack for %s (need %u, got %u)", opName(op),
                                         need, static_cast<uint32_t>(have)));
    }
    for (uint32_t i = 0; i < need; ++i) {
        const ValType want = typeAt(i);
        const ValType got = constStack_[have - need + i];
        if (!isSubtype(got, want)) {
            return r_.fail(at, formatMessage("%s[%u] expected type %s, found type %s", opName(op), i,
                                             valTypeName(want), valTypeName(got)));
        }
    }
    constStack_.resize(have - need);
    return true;
}

bool ModuleDecoder::constAggregate(Op op, Instr& in) {
    const uint32_t at = in.offset;
    const bool isStruct = op == Op::StructNew || op == Op::StructNewDefault;
    const uint32_t typeAt = r_.pos();
    if (!index(in.index, m_.types.size(), "type index")) return false;
    const FuncType& type = m_.types[in.index];
    if (type.kind != (isStruct ? TypeKind::Struct : TypeKind::Array)) {
        return r_.fail(typeAt, formatMessage("invalid %s index: #%u", isStruct ? "struct" : "array", in.index));
    }
    const std::vector<FieldType>& fields = typeInfo(type.id).fields;
    const auto count = static_cast<uint32_t>(fields.size());
    if (op == Op::StructNewDefault || op == Op::ArrayNewDefault) {
        for (const FieldType& field : fields) {
            if (!isNonNull(field.type)) continue;
            return r_.fail(at, formatMessage("%s: type %s has no default value", opName(op), valTypeName(field.type)));
        }
    }
    const auto elements = [&](uint32_t) { return fields[0].type; };
    bool popped = true;
    if (op == Op::StructNew) {
        popped = popConst(op, at, count, [&](uint32_t i) { return fields[i].type; });
    } else if (op == Op::ArrayNew) {
        popped = popConst(op, at, 2, [&](uint32_t i) { return i == 0 ? fields[0].type : ValType::I32; });
    } else if (op == Op::ArrayNewDefault) {
        popped = popConst(op, at, 1, [](uint32_t) { return ValType::I32; });
    } else if (op == Op::ArrayNewFixed) {
        const uint32_t length = r_.u32("array length");
        if (!r_.ok()) return false;
        in.value = length;
        popped = popConst(op, at, length, elements);
    }
    if (!popped) return false;
    constStack_.push_back(refTo(type.kind, type.id, false));
    return r_.ok();
}

bool ModuleDecoder::constInstr(Op op, Instr& in) {
    const uint32_t at = in.offset;
    const auto push = [&](ValType t) {
        constStack_.push_back(t);
        return r_.ok();
    };
    const auto binary = [&](ValType t) {
        const size_t n = constStack_.size();
        if (n < 2) {
            return r_.fail(at, formatMessage("not enough arguments on the stack for %s "
                                             "(need 2, got %u)",
                                             opName(op), static_cast<uint32_t>(n)));
        }
        for (size_t k = 0; k < 2; ++k) {
            const ValType got = constStack_[n - 2 + k];
            if (got != t) {
                return r_.fail(at, formatMessage("%s[%u] expected type %s, found type %s",
                                                 opName(op), static_cast<uint32_t>(k),
                                                 valTypeName(t), valTypeName(got)));
            }
        }
        constStack_.pop_back();
        return true;
    };

    switch (op) {
        case Op::I32Const:
            in.value = static_cast<uint64_t>(static_cast<int64_t>(r_.s32("i32.const")));
            return push(ValType::I32);
        case Op::I64Const:
            in.value = static_cast<uint64_t>(r_.s64("i64.const"));
            return push(ValType::I64);
        case Op::F32Const:
            in.value = r_.fixed32("f32.const");
            return push(ValType::F32);
        case Op::F64Const:
            in.value = r_.fixed64("f64.const");
            return push(ValType::F64);
        case Op::V128Const: {
            const ByteRange raw = r_.bytes(16, "v128.const");
            if (!r_.ok()) return false;
            V128 v{};
            std::memcpy(v.data(), m_.bytes.data() + raw.offset, v.size());
            in.index = static_cast<uint32_t>(m_.constV128s.size());
            m_.constV128s.push_back(v);
            return push(ValType::V128);
        }
        case Op::GlobalGet: {
            if (!index(in.index, m_.globals.size(), "global index")) return false;
            const Global& g = m_.globals[in.index];
            if (g.isMutable) {
                return r_.fail(at, formatMessage("mutable global #%u cannot be used in constant "
                                                 "expressions",
                                                 in.index));
            }
            in.setType(g.type);
            return push(g.type);
        }
        case Op::RefNull: {
            const ValType t = r_.heapType(true);
            in.setType(t);
            return push(t);
        }
        case Op::RefFunc:
            if (!index(in.index, m_.functions.size(), "function index")) return false;
            m_.functions[in.index].referenced = true;
            return push(refTo(TypeKind::Func, m_.types[m_.functions[in.index].type].id, false));
        case Op::StructNew:
        case Op::StructNewDefault:
        case Op::ArrayNew:
        case Op::ArrayNewDefault:
        case Op::ArrayNewFixed:
            return constAggregate(op, in);
        case Op::RefI31:
            return popConst(op, at, 1, [](uint32_t) { return ValType::I32; }) && push(asNonNull(ValType::I31Ref));
        case Op::AnyConvertExtern:
        case Op::ExternConvertAny: {
            const bool toAny = op == Op::AnyConvertExtern;
            const bool never = !constStack_.empty() && isNonNull(constStack_.back());
            const ValType from = toAny ? ValType::ExternRef : ValType::AnyRef;
            const ValType to = toAny ? ValType::AnyRef : ValType::ExternRef;
            return popConst(op, at, 1, [&](uint32_t) { return from; }) && push(never ? asNonNull(to) : to);
        }
        case Op::I32Add:
        case Op::I32Sub:
        case Op::I32Mul:
            return binary(ValType::I32);
        case Op::I64Add:
        case Op::I64Sub:
        case Op::I64Mul:
            return binary(ValType::I64);
        default:
            return r_.fail(at, formatMessage("opcode %s is not allowed in constant expressions",
                                             opName(op)));
    }
}

bool ModuleDecoder::constExpr(ValType expected, ConstExpr& out) {
    out.first = static_cast<uint32_t>(m_.constCode.size());
    constStack_.clear();
    while (true) {
        Instr in;
        in.offset = r_.pos();
        in.height = static_cast<uint32_t>(constStack_.size());
        uint32_t code = r_.u8("opcode");
        if (code == 0xFD) {
            const uint32_t sub = r_.u32("prefixed opcode index");
            code = sub < 0x100 ? 0x200 + sub : kOpTableSize;
        } else if (code == 0xFB) {
            const uint32_t sub = r_.u32("prefixed opcode index");
            code = sub < 0x100 ? 0x400 + sub : kOpTableSize;
        }
        if (!r_.ok()) return false;
        if (code >= kOpTableSize || kOpTable[code].name == nullptr) {
            return r_.fail(in.offset, "invalid opcode in constant expression");
        }
        in.op = static_cast<Op>(code);
        if (in.op == Op::End) {
            out.count = static_cast<uint32_t>(m_.constCode.size()) - out.first;
            if (constStack_.size() != 1) {
                return r_.fail(in.offset, formatMessage("expected 1 elements on the stack for "
                                                        "constant expression, found %u",
                                                        in.height));
            }
            if (!isSubtype(constStack_[0], expected)) {
                return r_.fail(in.offset, formatMessage("type error in constant expression[0] "
                                                        "(expected %s, got %s)",
                                                        valTypeName(expected),
                                                        valTypeName(constStack_[0])));
            }
            return true;
        }
        if (!constInstr(in.op, in)) return false;
        m_.constCode.push_back(in);
    }
}

void ModuleDecoder::globalSection() {
    const uint32_t n = count("globals count", kMaxGlobals - m_.importedGlobals);
    m_.globals.reserve(m_.globals.size() + n);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) {
        // In the list only once its initializer is read, which may name the
        // globals before it.
        Global g;
        if (globalType(g) && constExpr(g.type, g.init)) m_.globals.push_back(g);
    }
}

void ModuleDecoder::elementSection() {
    const uint32_t n = count("segment count", kMaxElementSegments);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) elementSegment();
}

void ModuleDecoder::elementSegment() {
    const uint32_t at = r_.pos();
    const uint32_t flags = r_.u32("flag");
    if (!r_.ok()) return;
    if (flags > 7) {
        r_.fail(at, formatMessage("illegal flag value %u", flags));
        return;
    }
    const bool notActive = (flags & 1) != 0;
    const bool explicitIndex = (flags & 2) != 0;  // declarative, when not active
    ElementSegment segment;
    segment.usesExprs = (flags & 4) != 0;
    if (!segment.usesExprs) segment.type = asNonNull(ValType::FuncRef);
    segment.mode = !notActive     ? SegmentMode::Active
                   : explicitIndex ? SegmentMode::Declarative
                                   : SegmentMode::Passive;
    const uint32_t tableAt = r_.pos();
    if (!notActive) {
        if (explicitIndex) {
            if (!index(segment.table, m_.tables.size(), "table index")) return;
        } else if (m_.tables.empty()) {
            r_.fail(tableAt, "table index 0 out of bounds (0 entries)");
            return;
        }
        if (!constExpr(m_.tables[segment.table].limits.addressType(), segment.offset)) return;
    }
    if ((flags & 3) != 0) {
        const uint32_t kindAt = r_.pos();
        if (segment.usesExprs) {
            segment.type = r_.refType();
        } else if (r_.u8("element kind") != 0 && r_.ok()) {
            r_.fail(kindAt, "illegal element kind, must be 0x00");
        }
        if (!r_.ok()) return;
    }
    if (!notActive && !isSubtype(segment.type, m_.tables[segment.table].element)) {
        r_.fail(tableAt, formatMessage("element segment of type %s is not a subtype of referenced "
                                       "table %u (type %s)",
                                       valTypeName(segment.type), segment.table,
                                       valTypeName(m_.tables[segment.table].element)));
        return;
    }

    segment.count = count("number of elements", kMaxElementEntries);
    if (!r_.ok()) return;
    if (segment.usesExprs) {
        segment.first = static_cast<uint32_t>(m_.elementExprs.size());
        for (uint32_t i = 0; i < segment.count; ++i) {
            ConstExpr e;
            if (!constExpr(segment.type, e)) return;
            m_.elementExprs.push_back(e);
        }
    } else {
        segment.first = static_cast<uint32_t>(m_.elementFunctions.size());
        for (uint32_t i = 0; i < segment.count; ++i) {
            uint32_t f = 0;
            if (!index(f, m_.functions.size(), "function index")) return;
            m_.functions[f].referenced = true;
            m_.elementFunctions.push_back(f);
        }
    }
    m_.elements.push_back(segment);
}

void ModuleDecoder::dataCountSection() {
    const uint32_t at = r_.pos();
    const uint32_t n = r_.u32("data segments count");
    if (!r_.ok()) return;
    if (n > kMaxDataSegments) {
        r_.fail(at, formatMessage("data segments count of %u exceeds internal limit of %u", n,
                                  kMaxDataSegments));
        return;
    }
    m_.dataCount = n;
}

void ModuleDecoder::dataSection() {
    const uint32_t at = r_.pos();
    const uint32_t n = count("data segments count", kMaxDataSegments);
    if (!r_.ok()) return;
    if (m_.dataCount.has_value() && *m_.dataCount != n) {
        r_.fail(at, formatMessage("number of data segments (%u) does not match declared count (%u)",
                                  n, *m_.dataCount));
        return;
    }
    m_.data.reserve(n);
    for (uint32_t i = 0; i < n && r_.ok(); ++i) dataSegment();
}

void ModuleDecoder::dataSegment() {
    const uint32_t at = r_.pos();
    const uint32_t flags = r_.u32("flag");
    if (!r_.ok()) return;
    if (flags > 2) {
        r_.fail(at, formatMessage("illegal flag value %u", flags));
        return;
    }
    DataSegment segment;
    segment.mode = flags == 1 ? SegmentMode::Passive : SegmentMode::Active;
    if (flags != 1) {
        const uint32_t memoryAt = r_.pos();
        const uint32_t memory = flags == 2 ? r_.u32("memory index") : 0;
        if (!r_.ok()) return;
        if (memory >= m_.memories.size()) {
            r_.fail(memoryAt, formatMessage("invalid memory index: %u (having %u memories)", memory,
                                            static_cast<uint32_t>(m_.memories.size())));
            return;
        }
        segment.memory = memory;
        if (!constExpr(m_.memories[memory].limits.addressType(), segment.offset)) return;
    }
    const uint32_t size = r_.u32("source size");
    segment.bytes = r_.bytes(size, "data segment");
    if (r_.ok()) m_.data.push_back(segment);
}

}  // namespace bronze::wasm

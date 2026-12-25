#include "wasm/function_decoder.h"

#include <algorithm>
#include <cstring>

// The operand stack, and every instruction that is not control flow.

namespace bronze::wasm {

namespace {

constexpr ValType kI32 = ValType::I32;

// The instruction of fixed meaning a relaxed one may be, where there is one.
Op strictForm(Op op) {
    switch (op) {
        case Op::I8x16RelaxedSwizzle: return Op::I8x16Swizzle;
        case Op::I32x4RelaxedTruncF32x4S: return Op::I32x4TruncSatF32x4S;
        case Op::I32x4RelaxedTruncF32x4U: return Op::I32x4TruncSatF32x4U;
        case Op::I32x4RelaxedTruncF64x2SZero: return Op::I32x4TruncSatF64x2SZero;
        case Op::I32x4RelaxedTruncF64x2UZero: return Op::I32x4TruncSatF64x2UZero;
        case Op::I8x16RelaxedLaneselect:
        case Op::I16x8RelaxedLaneselect:
        case Op::I32x4RelaxedLaneselect:
        case Op::I64x2RelaxedLaneselect: return Op::V128Bitselect;
        case Op::F32x4RelaxedMin: return Op::F32x4Min;
        case Op::F32x4RelaxedMax: return Op::F32x4Max;
        case Op::F64x2RelaxedMin: return Op::F64x2Min;
        case Op::F64x2RelaxedMax: return Op::F64x2Max;
        case Op::I16x8RelaxedQ15mulrS: return Op::I16x8Q15mulrSatS;
        default: return op;
    }
}

}  // namespace

bool FunctionDecoder::push(ValType t) {
    if (stack_.size() >= kMaxOperandStack) {
        return fail(formatMessage("operand stack exceeds internal limit of %u", kMaxOperandStack));
    }
    if (origins_.size() <= stack_.size()) origins_.resize(stack_.size() * 2 + 16);
    origins_[stack_.size()] = cur_.offset;
    stack_.push_back(t);
    return true;
}

bool FunctionDecoder::push(std::span<const ValType> types, uint32_t origin) {
    if (types.size() > kMaxOperandStack - stack_.size()) {
        return fail(formatMessage("operand stack exceeds internal limit of %u", kMaxOperandStack));
    }
    const size_t height = stack_.size();
    stack_.insert(stack_.end(), types.begin(), types.end());
    if (origins_.size() < stack_.size()) origins_.resize(stack_.size() * 2);
    for (size_t i = height; i < stack_.size(); ++i) origins_[i] = origin;
    return true;
}

bool FunctionDecoder::typeError(uint32_t position, const std::string& expected, ValType got, uint32_t origin) {
    return r_->fail(origin, formatMessage("%s[%u] expected %s, found %s of type %s", opName(cur_.op), position,
                                          expected.c_str(), nameAt(origin), valTypeName(got)));
}

bool FunctionDecoder::checkArguments(std::span<const ValType> types) {
    const Frame& frame = frames_.back();
    const size_t have = stack_.size() - frame.height;
    const size_t want = types.size();
    if (want == 0) return true;
    if (have < want && !frame.unreachable) {
        return fail(formatMessage("not enough arguments on the stack for %s (need %u, got %u)", opName(cur_.op),
                                  static_cast<uint32_t>(want), static_cast<uint32_t>(have)));
    }
    const size_t known = std::min(have, want);
    if (known == want &&
        std::memcmp(stack_.data() + (stack_.size() - want), types.data(), want * sizeof(ValType)) == 0) {
        return true;
    }
    for (size_t i = want - known; i < want; ++i) {
        const size_t at = stack_.size() - want + i;
        if (isSubtype(stack_[at], types[i])) continue;
        return typeError(static_cast<uint32_t>(i), std::string("type ") + valTypeName(types[i]), stack_[at],
                         origins_[at]);
    }
    return true;
}

bool FunctionDecoder::popAny(uint32_t position, uint32_t need, ValType& out) {
    const Frame& frame = frames_.back();
    if (stack_.size() == frame.height) {
        if (frame.unreachable) {
            out = ValType::Bottom;
            return true;
        }
        return fail(formatMessage("not enough arguments on the stack for %s (need %u, got %u)",
                                  opName(cur_.op), need, need - 1 - position));
    }
    out = stack_.back();
    stack_.pop_back();
    return true;
}

bool FunctionDecoder::pop(ValType expected, uint32_t position, uint32_t need) {
    ValType got = ValType::Bottom;
    if (!popAny(position, need, got)) return false;
    if (isSubtype(got, expected)) return true;
    return typeError(position, std::string("type ") + valTypeName(expected), got, origins_[stack_.size()]);
}

bool FunctionDecoder::checkTop(std::span<const ValType> types, const char* what) {
    const Frame& frame = frames_.back();
    const size_t have = stack_.size() - frame.height;
    const size_t want = types.size();
    if (want == 0) return true;
    if (have >= want &&
        std::memcmp(stack_.data() + (stack_.size() - want), types.data(), want * sizeof(ValType)) == 0) {
        return true;
    }
    if (have < want && !frame.unreachable) {
        return fail(formatMessage("expected %u elements on the stack for %s, found %u",
                                  static_cast<uint32_t>(want), what,
                                  static_cast<uint32_t>(have)));
    }
    const size_t known = std::min(have, want);
    for (size_t i = want - known; i < want; ++i) {
        const ValType got = stack_[stack_.size() - want + i];
        if (!isSubtype(got, types[i])) {
            return fail(formatMessage("type error in %s[%u] (expected %s, got %s)", what,
                                      static_cast<uint32_t>(i), valTypeName(types[i]),
                                      valTypeName(got)));
        }
    }
    return true;
}

void FunctionDecoder::dropTop(size_t count) {
    const size_t have = stack_.size() - frames_.back().height;
    stack_.resize(stack_.size() - std::min(have, count));
}

void FunctionDecoder::emit() {
    if (!live_) return;
    out_.maxHeight = std::max(out_.maxHeight, cur_.height);
    out_.code.push_back(cur_);
}

bool FunctionDecoder::checkMemory(uint32_t memory, uint32_t at) {
    if (memory < m_.memories.size()) {
        out_.usesMemory = out_.usesMemory || live_;
        return true;
    }
    return r_->fail(at, formatMessage("memory index %u exceeds number of declared memories (%u)", memory,
                                      static_cast<uint32_t>(m_.memories.size())));
}

bool FunctionDecoder::memoryIndex(uint32_t& out) {
    const uint32_t at = r_->pos();
    out = r_->u32("memory index");
    return r_->ok() && checkMemory(out, at);
}

bool FunctionDecoder::memoryImmediate(const OpInfo& info) {
    const uint32_t at = r_->pos();
    if (m_.memories.empty()) return checkMemory(0, at);
    uint32_t align = r_->u32("alignment");
    if (!r_->ok()) return false;
    // Bit 6 says that a memory's index follows.
    if (align >= 0x40 && align < 0x80) {
        align -= 0x40;
        if (!memoryIndex(cur_.index)) return false;
    } else if (!checkMemory(0, at)) {
        return false;
    }
    if (info.imm == Imm::AtomicMemory && align != info.arg) {
        return fail(formatMessage("invalid alignment for atomic operation; expected alignment is %u, actual "
                                  "alignment is %u",
                                  static_cast<unsigned>(info.arg), align));
    }
    if (align > info.arg) {
        return r_->fail(at, formatMessage("invalid alignment; expected maximum alignment is %u, actual "
                                          "alignment is %u",
                                          static_cast<unsigned>(info.arg), align));
    }
    cur_.aux = align;
    cur_.value = m_.memories[cur_.index].limits.is64 ? r_->u64("offset") : r_->u32("offset");
    return r_->ok();
}

bool FunctionDecoder::laneImmediate(uint32_t lanes) {
    const uint32_t at = r_->pos();
    cur_.lane = r_->u8("lane");
    if (!r_->ok() || cur_.lane < lanes) return r_->ok();
    return r_->fail(at, "invalid lane index");
}

void FunctionDecoder::bytes16() {
    const ByteRange raw = r_->bytes(16, opName(cur_.op));
    if (!r_->ok()) return;
    cur_.index = static_cast<uint32_t>(out_.v128s.size());
    if (!live_) return;
    V128 v{};
    std::memcpy(v.data(), m_.bytes.data() + raw.offset, v.size());
    out_.v128s.push_back(v);
}

bool FunctionDecoder::simple(const OpInfo& info) {
    const uint32_t at = r_->pos();
    switch (info.imm) {
        case Imm::None:
        case Imm::Special:
            break;
        case Imm::Memory:
        case Imm::AtomicMemory:
            if (!memoryImmediate(info)) return false;
            break;
        case Imm::MemoryLane:
            if (!memoryImmediate(info) || !laneImmediate(16u >> info.arg)) return false;
            break;
        case Imm::Lane:
            if (!laneImmediate(info.arg)) return false;
            break;
        case Imm::Bytes16:
            bytes16();
            if (!r_->ok()) return false;
            if (cur_.op == Op::I8x16Shuffle) {
                for (uint32_t i = 0; i < 16; ++i) {
                    if (m_.bytes[at + i] >= 32) return r_->fail(at, "invalid shuffle mask");
                }
            }
            break;
    }
    for (uint32_t k = info.paramCount; k-- > 0;) {
        ValType t = info.params[k];
        if (t == kAddressOperand) t = addressType(cur_.index);
        if (!pop(t, k, info.paramCount)) return false;
    }
    if (info.result != ValType::Bottom && !push(info.result)) return false;
    cur_.op = strictForm(cur_.op);
    emit();
    return true;
}

bool FunctionDecoder::zeroByte(const char* what) {
    const uint32_t at = r_->pos();
    const uint8_t b = r_->u8(what);
    if (!r_->ok()) return false;
    if (b == 0) return true;
    return r_->fail(at, formatMessage("expected %s 0, found %u", what, static_cast<unsigned>(b)));
}

bool FunctionDecoder::dataIndex() {
    const uint32_t at = r_->pos();
    cur_.index = r_->u32("data segment index");
    if (!r_->ok()) return false;
    // Without a data count section, none is declared this far.
    if (cur_.index < m_.dataCount.value_or(0)) return true;
    return r_->fail(at, formatMessage("invalid data segment index: %u", cur_.index));
}

bool FunctionDecoder::elementIndex() {
    const uint32_t at = r_->pos();
    cur_.index = r_->u32("element segment index");
    if (!r_->ok()) return false;
    if (cur_.index < m_.elements.size()) return true;
    return r_->fail(at, formatMessage("invalid element segment index: %u", cur_.index));
}

bool FunctionDecoder::tableIndex(uint32_t& out) {
    const uint32_t at = r_->pos();
    out = r_->u32("table index");
    if (!r_->ok()) return false;
    if (out < m_.tables.size()) return true;
    return r_->fail(at, formatMessage("table index %u exceeds number of tables (%u)", out,
                                      static_cast<uint32_t>(m_.tables.size())));
}

bool FunctionDecoder::select(bool typed) {
    cur_.op = Op::Select;
    ValType type = ValType::Bottom;
    if (typed) {
        const uint32_t at = r_->pos();
        const uint32_t n = r_->u32("number of select types");
        if (r_->ok() && n != 1) {
            r_->fail(at, "Invalid number of types. Select accepts exactly one type");
        }
        type = r_->valType();
        if (!r_->ok()) return false;
        if (!pop(kI32, 2, 3) || !pop(type, 1, 3) || !pop(type, 0, 3)) return false;
    } else {
        ValType second = ValType::Bottom;
        ValType first = ValType::Bottom;
        if (!pop(kI32, 2, 3) || !popAny(1, 3, second) || !popAny(0, 3, first)) return false;
        if (isRefType(first) || isRefType(second) || first == kBottomRef || second == kBottomRef) {
            return fail("select without type is only valid for value type inputs");
        }
        if (first != second && first != ValType::Bottom && second != ValType::Bottom) {
            return typeError(1, std::string("type ") + valTypeName(first), second, origins_[stack_.size() + 1]);
        }
        type = first == ValType::Bottom ? second : first;
    }
    cur_.setType(type);
    emit();
    return push(type);
}

bool FunctionDecoder::localOp(Op op) {
    const uint32_t at = r_->pos();
    cur_.index = r_->u32("local index");
    if (!r_->ok()) return false;
    if (cur_.index >= readable_.size()) {
        return r_->fail(at, formatMessage("invalid local index: %u", cur_.index));
    }
    const ValType type = out_.locals[cur_.index];
    cur_.setType(type);
    if (op == Op::LocalGet) {
        if (!readable_[cur_.index]) {
            return fail(formatMessage("uninitialized non-defaultable local: %u", cur_.index));
        }
    } else {
        if (!pop(type, 0, 1)) return false;
        if (!readable_[cur_.index]) {
            readable_[cur_.index] = true;
            inits_.push_back(cur_.index);
        }
        if (live_) {
            out_.localWrites.push_back({static_cast<uint32_t>(out_.code.size()), cur_.index});
        }
    }
    emit();
    return op == Op::LocalSet || push(type);
}

bool FunctionDecoder::globalOp(Op op) {
    const uint32_t at = r_->pos();
    cur_.index = r_->u32("global index");
    if (!r_->ok()) return false;
    if (cur_.index >= m_.globals.size()) {
        return r_->fail(at, formatMessage("Invalid global index: %u", cur_.index));
    }
    const Global& global = m_.globals[cur_.index];
    cur_.setType(global.type);
    if (op == Op::GlobalGet) {
        emit();
        return push(global.type);
    }
    if (!global.isMutable) {
        return fail(formatMessage("immutable global #%u cannot be assigned", cur_.index));
    }
    if (!pop(global.type, 0, 1)) return false;
    emit();
    return true;
}

bool FunctionDecoder::tableOp(Op op) {
    const uint32_t at = r_->pos();
    if (op == Op::TableInit) {
        uint32_t table = 0;
        if (!elementIndex() || !tableIndex(table)) return false;
        cur_.value = table;
        const ValType type = m_.elements[cur_.index].type;
        if (!isSubtype(type, m_.tables[table].element)) {
            return r_->fail(at, formatMessage("table %u is not a super-type of %s", table, valTypeName(type)));
        }
        if (!pop(kI32, 2, 3) || !pop(kI32, 1, 3) ||
            !pop(m_.tables[table].limits.addressType(), 0, 3)) {
            return false;
        }
        emit();
        return true;
    }
    if (op == Op::TableCopy) {
        uint32_t from = 0;
        if (!tableIndex(cur_.index) || !tableIndex(from)) return false;
        cur_.value = from;
        const Table& dst = m_.tables[cur_.index];
        const Table& src = m_.tables[from];
        if (!isSubtype(src.element, dst.element)) {
            return r_->fail(at, formatMessage("table %u is not a super-type of %s", cur_.index,
                                              valTypeName(src.element)));
        }
        const bool bothWide = src.limits.is64 && dst.limits.is64;
        if (!pop(bothWide ? ValType::I64 : kI32, 2, 3) ||
            !pop(src.limits.addressType(), 1, 3) || !pop(dst.limits.addressType(), 0, 3)) {
            return false;
        }
        emit();
        return true;
    }

    if (!tableIndex(cur_.index)) return false;
    const ValType type = m_.tables[cur_.index].element;
    const ValType address = m_.tables[cur_.index].limits.addressType();
    cur_.setType(type);
    ValType result = ValType::Bottom;
    switch (op) {
        case Op::TableGet:
            if (!pop(address, 0, 1)) return false;
            result = type;
            break;
        case Op::TableSet:
            if (!pop(type, 1, 2) || !pop(address, 0, 2)) return false;
            break;
        case Op::TableGrow:
            if (!pop(address, 1, 2) || !pop(type, 0, 2)) return false;
            result = address;
            break;
        case Op::TableSize:
            result = address;
            break;
        default:  // table.fill
            if (!pop(address, 2, 3) || !pop(type, 1, 3) || !pop(address, 0, 3)) return false;
            break;
    }
    emit();
    return result == ValType::Bottom || push(result);
}

bool FunctionDecoder::special(Op op) {
    switch (op) {
        case Op::Drop: {
            ValType type = ValType::Bottom;
            if (!popAny(0, 1, type)) return false;
            cur_.setType(type);
            emit();
            return true;
        }
        case Op::Select: return select(false);
        case Op::SelectTyped: return select(true);
        case Op::LocalGet:
        case Op::LocalSet:
        case Op::LocalTee:
            return localOp(op);
        case Op::GlobalGet:
        case Op::GlobalSet:
            return globalOp(op);
        case Op::TableGet:
        case Op::TableSet:
        case Op::TableInit:
        case Op::TableCopy:
        case Op::TableGrow:
        case Op::TableSize:
        case Op::TableFill:
            return tableOp(op);
        case Op::ElemDrop:
            if (!elementIndex()) return false;
            emit();
            return true;

        case Op::I32Const:
            cur_.value = static_cast<uint64_t>(static_cast<int64_t>(r_->s32("i32.const")));
            emit();
            return push(kI32);
        case Op::I64Const:
            cur_.value = static_cast<uint64_t>(r_->s64("i64.const"));
            emit();
            return push(ValType::I64);
        case Op::F32Const:
            cur_.value = r_->fixed32("f32.const");
            emit();
            return push(ValType::F32);
        case Op::F64Const:
            cur_.value = r_->fixed64("f64.const");
            emit();
            return push(ValType::F64);

        case Op::RefNull: {
            const ValType type = r_->heapType(true);
            if (!r_->ok()) return false;
            cur_.setType(type);
            emit();
            return push(type);
        }
        case Op::RefIsNull: {
            ValType type = ValType::Bottom;
            if (!popAny(0, 1, type)) return false;
            if (type != ValType::Bottom && !isRefType(type)) {
                return typeError(0, "reference type", type, origins_[stack_.size()]);
            }
            cur_.setType(type);
            emit();
            return push(kI32);
        }
        case Op::RefFunc: {
            const uint32_t at = r_->pos();
            cur_.index = r_->u32("function index");
            if (!r_->ok()) return false;
            if (cur_.index >= m_.functions.size()) {
                return r_->fail(at, formatMessage("function index #%u is out of bounds",
                                                  cur_.index));
            }
            if (!m_.functions[cur_.index].referenced) {
                return r_->fail(at, formatMessage("undeclared reference to function #%u",
                                                  cur_.index));
            }
            emit();
            return push(declaredRef(m_.functions[cur_.index].type, false));
        }

        case Op::MemorySize:
            if (!memoryIndex(cur_.index)) return false;
            emit();
            return push(addressType(cur_.index));
        case Op::MemoryGrow: {
            if (!memoryIndex(cur_.index)) return false;
            const ValType address = addressType(cur_.index);
            if (!pop(address, 0, 1)) return false;
            emit();
            return push(address);
        }
        case Op::MemoryInit: {
            uint32_t memory = 0;
            if (!dataIndex() || !memoryIndex(memory)) return false;
            cur_.value = memory;
            if (!pop(kI32, 2, 3) || !pop(kI32, 1, 3) || !pop(addressType(memory), 0, 3)) return false;
            emit();
            return true;
        }
        case Op::DataDrop:
            if (!dataIndex()) return false;
            emit();
            return true;
        case Op::MemoryCopy: {
            uint32_t source = 0;
            if (!memoryIndex(cur_.index) || !memoryIndex(source)) return false;
            cur_.value = source;
            const ValType to = addressType(cur_.index);
            const ValType from = addressType(source);
            const ValType length = to == from ? to : kI32;
            if (!pop(length, 2, 3) || !pop(from, 1, 3) || !pop(to, 0, 3)) return false;
            emit();
            return true;
        }
        case Op::MemoryFill: {
            if (!memoryIndex(cur_.index)) return false;
            const ValType address = addressType(cur_.index);
            if (!pop(address, 2, 3) || !pop(kI32, 1, 3) || !pop(address, 0, 3)) return false;
            emit();
            return true;
        }
        case Op::AtomicFence:
            if (!zeroByte("fence ordering")) return false;
            emit();
            return true;
        case Op::CallRef:
        case Op::ReturnCallRef:
        case Op::RefEq:
        case Op::RefAsNonNull:
        case Op::BrOnNull:
        case Op::BrOnNonNull:
            return gc(op);
        default: {
            const auto code = static_cast<uint32_t>(op);
            return code >= 0x400 && code < 0x500 ? gc(op) : control(op);
        }
    }
}

}  // namespace bronze::wasm

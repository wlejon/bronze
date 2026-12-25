#include "wasm/compile/lower.h"

#include <algorithm>
#include <cstdint>
#include <limits>

// Linear memory: bounds checks, scalar loads and stores, atomics and the bulk
// operations.
//
// Every access is checked in the code before it, by addressOf alone.

namespace bronze::wasm {

namespace {

constexpr uint64_t kPage = 65536;
// How many of the latest facts an access looks through for its address.
constexpr size_t kFactWindow = 16;

uint64_t pagesToBytes(uint64_t pages) { return std::min(pages, uint64_t{1} << 40) * kPage; }

// What the seven forms of an atomic operation act on, in opcode order.
struct AtomicForm {
    uint32_t bytes;
    bool wide;  // i64 operands
};
constexpr AtomicForm kAtomicForms[7] = {{4, false}, {8, true}, {1, false}, {2, false},
                                        {1, true},  {2, true}, {4, true}};

}  // namespace

Ir* FunctionLowering::memoryData(uint32_t memory) {
    return memory == 0 ? memoryData_ : instanceWord(IrType::i64(), layout_.memories + memory * sizeof(void*));
}

Ir* FunctionLowering::memoryBase(uint32_t memory) {
    return memory == 0 ? memoryBase_ : loadFixed(IrType::ptr(), memoryData(memory), offsetof(MemoryData, base));
}

Ir* FunctionLowering::bound(uint32_t memory) {
    const Limits& limits = module_.memories[memory].limits;
    if (limits.hasMax && limits.min == limits.max) return u64(pagesToBytes(limits.min));
    if (memory == 0 && bound_) return bound_;
    Ir* length = nullptr;
    if (limits.shared) {
        Ir* cell = loadFixed(IrType::ptr(), memoryData(memory), offsetof(MemoryData, sharedBytes));
        length = b_.build_zext_i64(b_.build_atomic_load(IrType::i32(), cell));
    } else {
        length = loadAlias(IrType::i64(), memoryData(memory), offsetof(MemoryData, bytes), kAliasMemorySize);
    }
    if (memory == 0) bound_ = length;
    return length;
}

FunctionLowering::Address FunctionLowering::addressOf(Ir* address, uint64_t offset, uint32_t bytes,
                                                      uint32_t memory) {
    constexpr uint64_t kMaxDisplacement = std::numeric_limits<int32_t>::max() - 16;
    const Limits& limits = module_.memories[memory].limits;
    const uint64_t least = pagesToBytes(limits.min);
    const bool inLoop = frames_[control_].inLoop;
    const auto displaced = [&](Ir* pointer, uint64_t by, bool checkedInLoop) -> Address {
        if (by <= kMaxDisplacement) return {pointer, static_cast<int32_t>(by), checkedInLoop};
        return {b_.build_add(pointer, u64(by)), 0, checkedInLoop};
    };

    const uint64_t end = offset + bytes;
    int64_t constant = 0;
    const bool known = isConstant(address, constant);
    const uint64_t at = limits.is64 ? static_cast<uint64_t>(constant) : static_cast<uint32_t>(constant);
    if (end < offset || (known && at + end < end)) {
        // Past any memory: the trap is unconditional, the access after it dead.
        trapIf(b_.build_eq(i32(0), i32(0)), Trap::MemoryOutOfBounds);
        return {memoryBase(memory), 0, true};
    }
    if (known) {
        const bool checked = at + end > least;
        if (checked) trapIf(b_.build_ugt(u64(at + end), bound(memory)), Trap::MemoryOutOfBounds);
        return displaced(memoryBase(memory), at + offset, checked && inLoop);
    }

    Ir* pointer = nullptr;
    const size_t oldest = facts_.size() > kFactWindow ? facts_.size() - kFactWindow : 0;
    for (size_t i = memory == 0 ? facts_.size() : oldest; i > oldest; --i) {
        const Fact& fact = facts_[i - 1];
        if (fact.address != address) continue;
        if (fact.end >= end) return displaced(fact.pointer, offset, fact.inLoop);
        pointer = fact.pointer;
        break;
    }

    Ir* wide = b_.build_zext_i64(address);
    Ir* outside = nullptr;
    if (end <= least) {
        // No memory is shorter than `end`, so the subtraction cannot wrap.
        outside = b_.build_ugt(wide, b_.build_sub(bound(memory), u64(end)));
    } else {
        Ir* limit = b_.build_add(wide, u64(end));
        outside = b_.build_ugt(limit, bound(memory));
        if (limits.is64) outside = b_.build_or(b_.build_ult(limit, wide), outside);
    }
    trapIf(outside, Trap::MemoryOutOfBounds);
    if (!pointer) pointer = b_.build_add(memoryBase(memory), wide);
    if (memory == 0) facts_.push_back({address, pointer, end, inLoop});
    return displaced(pointer, offset, inLoop);
}

Ir* FunctionLowering::loadMemory(IrType type, const Address& at) {
    Ir* value = type.is_vector() ? b_.build_vload(type, at.pointer, at.offset)
                                 : b_.build_load(type, at.pointer, at.offset);
    value->defining_instruction()->set_alias_class(kAliasMemory);
    value->defining_instruction()->set_checked_load(at.checkedInLoop);
    return value;
}

void FunctionLowering::storeMemory(IrType type, const Address& at, Ir* value) {
    brass::Instruction* store = type.is_vector() ? b_.build_vstore(type, at.pointer, at.offset, value)
                                                 : b_.build_store(type, at.pointer, at.offset, value);
    store->set_alias_class(kAliasMemory);
}

Ir* FunctionLowering::loadNarrow(const Address& at, uint32_t bytes, bool isSigned, bool toI64) {
    Ir* value = b_.build_zext_i64(loadMemory(bytes == 1 ? IrType::i8() : IrType::i16(), at));
    if (!toI64) value = b_.build_trunc_i32(value);
    return isSigned ? signExtend(value, bytes * 8) : value;
}

void FunctionLowering::lowerMemoryAccess(const Instr& in) {
    const uint32_t bytes = opInfo(in.op).accessBytes();
    switch (in.op) {
        case Op::I32Load: return push(loadMemory(IrType::i32(), operandAddress(in)));
        case Op::I64Load: return push(loadMemory(IrType::i64(), operandAddress(in)));
        case Op::F32Load: return push(loadMemory(IrType::f32(), operandAddress(in)));
        case Op::F64Load: return push(loadMemory(IrType::f64(), operandAddress(in)));
        case Op::I32Load8S:
        case Op::I32Load16S: return push(loadNarrow(operandAddress(in), bytes, true, false));
        case Op::I32Load8U:
        case Op::I32Load16U: return push(loadNarrow(operandAddress(in), bytes, false, false));
        case Op::I64Load8S:
        case Op::I64Load16S: return push(loadNarrow(operandAddress(in), bytes, true, true));
        case Op::I64Load8U:
        case Op::I64Load16U: return push(loadNarrow(operandAddress(in), bytes, false, true));
        case Op::I64Load32S: return push(b_.build_sext_i64(loadMemory(IrType::i32(), operandAddress(in))));
        case Op::I64Load32U: return push(b_.build_zext_i64(loadMemory(IrType::i32(), operandAddress(in))));
        default: break;
    }
    Ir* value = pop();
    const Address at = operandAddress(in);
    switch (in.op) {
        case Op::I32Store8:
        case Op::I64Store8: return storeMemory(IrType::i8(), at, value);
        case Op::I32Store16:
        case Op::I64Store16: return storeMemory(IrType::i16(), at, value);
        case Op::I64Store32: return storeMemory(IrType::i32(), at, b_.build_trunc_i32(value));
        default: return storeMemory(value->type(), at, value);
    }
}

void FunctionLowering::lowerMemoryOp(const Instr& in) {
    const auto wide = [&](Ir* v) { return b_.build_zext_i64(v); };
    const auto addressResult = [&](Ir* v) {
        push(module_.memories[in.index].limits.is64 ? v : b_.build_trunc_i32(v));
    };
    const auto number = [&](uint64_t v) { return i32(static_cast<int32_t>(v)); };
    const IrType none = IrType::void_type();
    switch (in.op) {
        case Op::MemorySize: return addressResult(b_.build_lshr(bound(in.index), i64(16)));
        case Op::MemoryGrow: {
            Ir* pages = helper("memoryGrow", IrType::i64(), {instance_, number(in.index), wide(pop())});
            forgetBound();
            return addressResult(pages);
        }
        case Op::DataDrop:
            helper("dataDrop", none, {instance_, i32(static_cast<int32_t>(in.index))});
            return;
        default: break;
    }
    Ir* count = wide(pop());
    Ir* second = pop();
    Ir* to = wide(pop());
    if (in.op == Op::MemoryFill) {
        helper("memoryFill", none, {instance_, number(in.index), to, second, count});
    } else if (in.op == Op::MemoryCopy) {
        helper("memoryCopy", none, {instance_, number(in.index), number(in.value), to, wide(second), count});
    } else {
        helper("memoryInit", none, {instance_, number(in.value), number(in.index), to, wide(second), count});
    }
}

// ---------------------------------------------------------------- Atomics

// The checked and aligned address in one register.
Ir* FunctionLowering::atomicPointer(const Instr& in, Ir* address) {
    const uint32_t bytes = opInfo(in.op).accessBytes();
    const Address at = addressOf(address, in.value, bytes, in.index);
    if (bytes > 1) {
        Ir* effective = b_.build_zext_i64(address);
        if (in.value % bytes != 0) effective = b_.build_add(effective, u64(in.value));
        trapIf(b_.build_ne(b_.build_and(effective, i64(bytes - 1)), i64(0)), Trap::UnalignedAccess);
    }
    return at.offset == 0 ? at.pointer : b_.build_add(at.pointer, i64(at.offset));
}

void FunctionLowering::lowerAtomic(const Instr& in) {
    const auto op = static_cast<uint32_t>(in.op);
    const auto from = [&](Op first) { return op - static_cast<uint32_t>(first); };

    if (in.op == Op::AtomicFence) {
        Ir* cell = b_.build_add(context(), i64(offsetof(ThreadContext, reserved)));
        b_.build_atomic_add(IrType::i64(), cell, i64(0));
    } else if (in.op == Op::AtomicNotify) {
        Ir* count = pop();
        Ir* at = atomicPointer(in, pop());
        push(helper("atomicNotify", IrType::i32(), {instance_, i32(static_cast<int32_t>(in.index)), at, count}));
    } else if (in.op == Op::AtomicWait32 || in.op == Op::AtomicWait64) {
        Ir* timeout = pop();
        Ir* expected = pop();
        Ir* at = atomicPointer(in, pop());
        push(helper(in.op == Op::AtomicWait32 ? "atomicWait32" : "atomicWait64", IrType::i32(),
                    {instance_, i32(static_cast<int32_t>(in.index)), at, expected, timeout}));
    } else if (op < static_cast<uint32_t>(Op::I32AtomicStore)) {
        const AtomicForm form = kAtomicForms[from(Op::I32AtomicLoad)];
        Ir* at = atomicPointer(in, pop());
        if (form.bytes == 8) {
            push(b_.build_atomic_load(IrType::i64(), at));
        } else {
            Ir* value = form.bytes == 4 ? b_.build_atomic_load(IrType::i32(), at)
                                        : helper("atomicLoad", IrType::i64(), {at, i32(static_cast<int32_t>(form.bytes))});
            push(form.wide ? b_.build_zext_i64(value) : b_.build_trunc_i32(value));
        }
    } else if (op < static_cast<uint32_t>(Op::I32AtomicRmwAdd)) {
        const AtomicForm form = kAtomicForms[from(Op::I32AtomicStore)];
        Ir* value = pop();
        Ir* at = atomicPointer(in, pop());
        if (form.bytes == 8) {
            b_.build_atomic_store(IrType::i64(), at, value);
        } else if (form.bytes == 4) {
            b_.build_atomic_store(IrType::i32(), at, b_.build_trunc_i32(value));
        } else {
            helper("atomicStore", IrType::void_type(),
                   {at, i32(static_cast<int32_t>(form.bytes)), b_.build_zext_i64(value)});
        }
    } else if (op < static_cast<uint32_t>(Op::I32AtomicRmwCmpxchg)) {
        static constexpr brass::Opcode kOps[6] = {brass::Opcode::atomic_add, brass::Opcode::atomic_sub,
                                                  brass::Opcode::atomic_and, brass::Opcode::atomic_or,
                                                  brass::Opcode::atomic_xor, brass::Opcode::atomic_xchg};
        const uint32_t which = from(Op::I32AtomicRmwAdd) / 7;
        const AtomicForm form = kAtomicForms[from(Op::I32AtomicRmwAdd) % 7];
        Ir* value = pop();
        Ir* at = atomicPointer(in, pop());
        if (form.bytes == 8) {
            push(b_.build_atomic_rmw(kOps[which], IrType::i64(), at, value));
        } else {
            Ir* old = form.bytes == 4
                          ? b_.build_atomic_rmw(kOps[which], IrType::i32(), at, b_.build_trunc_i32(value))
                          : helper("atomicRmw", IrType::i64(),
                                   {at, i32(static_cast<int32_t>(form.bytes)), i32(static_cast<int32_t>(which)),
                                    b_.build_zext_i64(value)});
            push(form.wide ? b_.build_zext_i64(old) : b_.build_trunc_i32(old));
        }
    } else {
        const AtomicForm form = kAtomicForms[from(Op::I32AtomicRmwCmpxchg)];
        Ir* replacement = pop();
        Ir* expected = pop();
        Ir* at = atomicPointer(in, pop());
        if (form.bytes == 8) {
            push(b_.build_atomic_cmpxchg(IrType::i64(), at, expected, replacement));
        } else if (form.bytes == 4) {
            Ir* low = b_.build_trunc_i32(expected);
            Ir* desired = b_.build_trunc_i32(replacement);
            if (form.wide) {
                // An expected value past 32 bits matches nothing: whatever is
                // found is put back.
                Ir* past = b_.build_ne(b_.build_lshr(expected, i64(32)), i64(0));
                desired = b_.build_select(past, low, desired);
            }
            Ir* old = b_.build_atomic_cmpxchg(IrType::i32(), at, low, desired);
            push(form.wide ? b_.build_zext_i64(old) : old);
        } else {
            Ir* old = helper("atomicCmpxchg", IrType::i64(),
                             {at, i32(static_cast<int32_t>(form.bytes)), b_.build_zext_i64(expected),
                              b_.build_zext_i64(replacement)});
            push(form.wide ? old : b_.build_trunc_i32(old));
        }
    }
    if (clobbersBound(in)) forgetBound();
}

}  // namespace bronze::wasm

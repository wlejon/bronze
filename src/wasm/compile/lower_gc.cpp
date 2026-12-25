#include "wasm/compile/lower.h"

#include "runtime/heap.h"

#include <bit>
#include <stdexcept>
#include <string>

// Structs, arrays, i31 and casts, and calls and branches by a typed reference.
//
// A cell moves when anything allocates, so its address is taken from the
// reference anew at each access and used at once.

namespace bronze::wasm {

namespace {

constexpr uint64_t kAddressMask = 0x0000FFFFFFFFFFFFull;

}  // namespace

Ir* FunctionLowering::bitsOf(Ir* v) {
    return v->type() == IrType::tagged() ? b_.build_bitcast_i64_tagged(v) : v;
}

Ir* FunctionLowering::isNull(Ir* reference, ValType type) {
    return b_.build_eq(bitsOf(reference), u64(nullRefBits(type)));
}

Ir* FunctionLowering::cellBits(Ir* reference, bool neverNull) {
    Ir* bits = bitsOf(reference);
    if (!neverNull) trapIf(b_.build_eq(bits, u64(kNullExternBits)), Trap::NullReference);
    return bits;
}

FunctionLowering::Place FunctionLowering::fieldPlace(Ir* cell, const TypeInfo& info, uint32_t field) {
    return {cell, b_.build_and(cell, u64(kAddressMask)), static_cast<int32_t>(info.offsets[field]), nullptr};
}

Ir* FunctionLowering::elementOffset(const TypeInfo& info, Ir* index) {
    return b_.build_shl(b_.build_zext_i64(index), i64(std::countr_zero(info.stride)));
}

FunctionLowering::Place FunctionLowering::elementPlace(Ir* cell, const TypeInfo& info, Ir* index, bool checked) {
    Ir* base = b_.build_and(cell, u64(kAddressMask));
    if (!checked) {
        Ir* length = loadCell(IrType::i32(), base, static_cast<int32_t>(kCellLengthOffset));
        trapIf(b_.build_uge(index, length), Trap::ArrayOutOfBounds);
    }
    Ir* along = elementOffset(info, index);
    return {cell, b_.build_add(base, along), static_cast<int32_t>(kCellDataOffset), along};
}

Ir* FunctionLowering::loadCell(IrType type, Ir* base, int32_t offset) {
    Ir* value = type.is_vector() ? b_.build_vload(type, base, offset) : b_.build_load(type, base, offset);
    value->defining_instruction()->set_alias_class(kAliasCells);
    value->defining_instruction()->set_checked_load(frames_[control_].inLoop);
    return value;
}

void FunctionLowering::storeCell(IrType type, Ir* base, int32_t offset, Ir* value) {
    brass::Instruction* store = type.is_vector() ? b_.build_vstore(value->type(), base, offset, value)
                                                 : b_.build_store(type, base, offset, value);
    store->set_alias_class(kAliasCells);
}

Ir* FunctionLowering::loadField(const Place& place, const FieldType& field, bool traced, bool isSigned) {
    if (field.packedBytes != 0) {
        const IrType narrow = field.packedBytes == 1 ? IrType::i8() : IrType::i16();
        Ir* value = b_.build_trunc_i32(b_.build_zext_i64(loadCell(narrow, place.at, place.offset)));
        return isSigned ? signExtend(value, field.packedBytes * 8u) : value;
    }
    const bool narrow = isRefType(field.type) || field.type == ValType::I32 || field.type == ValType::F32;
    if (!traced || narrow) return loadCell(irType(field.type), place.at, place.offset);

    // 32 bits to a word.
    const auto half = [&](int32_t offset) {
        Ir* low = b_.build_zext_i64(loadCell(IrType::i32(), place.at, offset));
        Ir* high = b_.build_zext_i64(loadCell(IrType::i32(), place.at, offset + 8));
        return b_.build_or(low, b_.build_shl(high, i64(32)));
    };
    Ir* low = half(place.offset);
    if (field.type == ValType::I64) return low;
    if (field.type == ValType::F64) return b_.build_bitcast_f64_i64(low);
    return joinHalves(low, half(place.offset + 16));
}

void FunctionLowering::storeField(const Place& place, const FieldType& field, bool traced, Ir* value) {
    if (isRefType(field.type)) {
        Ir* offset = place.along ? b_.build_add(place.along, i64(place.offset)) : i64(place.offset);
        helper(isFuncFamily(field.type) ? "storeFunc" : "storeRef", IrType::void_type(),
               {place.cell, offset, bitsOf(value)});
        return;
    }
    if (field.packedBytes != 0) {
        return storeCell(field.packedBytes == 1 ? IrType::i8() : IrType::i16(), place.at, place.offset, value);
    }
    if (!traced || field.type == ValType::I32 || field.type == ValType::F32) {
        return storeCell(irType(field.type), place.at, place.offset, value);
    }
    const auto half = [&](int32_t offset, Ir* bits) {
        storeCell(IrType::i32(), place.at, offset, b_.build_trunc_i32(bits));
        storeCell(IrType::i32(), place.at, offset + 8, b_.build_trunc_i32(b_.build_lshr(bits, i64(32))));
    };
    if (field.type == ValType::V128) {
        Ir* low = nullptr;
        Ir* high = nullptr;
        split(value, low, high);
        half(place.offset, low);
        half(place.offset + 16, high);
    } else {
        half(place.offset, field.type == ValType::F64 ? b_.build_bitcast_i64_f64(value) : value);
    }
}

void FunctionLowering::slotBits(ValType type, Ir* value, Ir*& low, Ir*& high) {
    high = i64(0);
    switch (type) {
        case ValType::I32: low = b_.build_zext_i64(value); return;
        case ValType::F32: low = b_.build_zext_i64(b_.build_bitcast_i32_f32(value)); return;
        case ValType::F64: low = b_.build_bitcast_i64_f64(value); return;
        case ValType::V128: split(value, low, high); return;
        default: low = bitsOf(value); return;
    }
}

void FunctionLowering::lowerGc(const Instr& in) {
    switch (in.op) {
        case Op::StructNew:
        case Op::StructNewDefault:
        case Op::StructGet:
        case Op::StructGetS:
        case Op::StructGetU:
        case Op::StructSet: return lowerStruct(in);

        case Op::RefTest:
        case Op::RefTestNull: return push(matchesType(pop(), in.type()));
        case Op::RefCast:
        case Op::RefCastNull: {
            Ir* reference = pop();
            Ir* matches = matchesType(reference, in.type());
            trapIf(b_.build_eq(matches, i32(0)), Trap::IllegalCast);
            return push(reference);
        }
        case Op::BrOnCast:
        case Op::BrOnCastFail: {
            Ir* matches = matchesType(stack_.back(), in.type());
            branchIf(in.op == Op::BrOnCast ? b_.build_ne(matches, i32(0)) : b_.build_eq(matches, i32(0)), in.index);
            return;
        }

        case Op::AnyConvertExtern: return push(helper("internalize", IrType::tagged(), {bitsOf(pop())}));
        case Op::ExternConvertAny: return push(helper("externalize", IrType::tagged(), {bitsOf(pop())}));

        case Op::RefI31: {
            Ir* number = signExtend(pop(), 31);
            return push(tagged(b_.build_bitcast_i64_f64(b_.build_sitofp_f64_i32(number))));
        }
        case Op::I31GetS:
        case Op::I31GetU: {
            Ir* bits = cellBits(pop(), in.lane != 0);
            Ir* number = b_.build_fptosi_i32(b_.build_bitcast_f64_i64(bits));
            return push(in.op == Op::I31GetS ? number : b_.build_and(number, i32(0x7FFFFFFF)));
        }
        default: return lowerArray(in);
    }
}

Ir* FunctionLowering::matchesType(Ir* reference, ValType target) {
    Ir* bits = bitsOf(reference);
    Ir* wanted = i32(static_cast<int32_t>(typeBits(target)));
    if (isFuncFamily(target)) return helper("funcTest", IrType::i32(), {bits, wanted});
    if (!isDeclaredRef(target)) return helper("refTest", IrType::i32(), {bits, wanted});

    // A cell of just the type is told by its header and its type's id. The
    // helper decides on anything else, but for another cell of the same header
    // when the type has no subtypes.
    const TypeInfo& info = typeInfo(typeIdOf(target));
    const uint32_t header = uint32_t{info.traced ? HeapKind::ValueBlock : HeapKind::NumberBlock} << 16 |
                            static_cast<uint32_t>(bronze::Tag::Object);
    IrBlock* object = newBlock();
    IrBlock* cell = newBlock();
    IrBlock* ask = newBlock();
    IrBlock* done = newBlock();
    Ir* matches = b_.add_block_param(done, IrType::i32());
    const auto load = [&](Ir* base, uint32_t offset) {
        Ir* word = loadCell(IrType::i32(), base, static_cast<int32_t>(offset));
        word->defining_instruction()->set_checked_load(true);
        return word;
    };

    b_.build_br_if(b_.build_eq(b_.build_lshr(bits, i64(48)), u64(static_cast<uint64_t>(bronze::Tag::Object))), object,
                   ask);
    startBlock(object);
    Ir* base = b_.build_and(bits, u64(kAddressMask));
    b_.build_br_if(b_.build_eq(load(base, 0), i32(static_cast<int32_t>(header))), cell, ask);
    startBlock(cell);
    Ir* same = b_.build_eq(load(base, kCellTypeOffset), i32(static_cast<int32_t>(info.id)));
    if (info.isFinal) {
        b_.build_br(done, {b_.build_select(same, i32(1), i32(0))});
    } else {
        IrBlock* yes = newBlock();
        b_.build_br_if(same, yes, ask);
        startBlock(yes);
        b_.build_br(done, {i32(1)});
    }
    startBlock(ask);
    b_.build_br(done, {helper("refTest", IrType::i32(), {bits, wanted})});
    startBlock(done);
    return matches;
}

void FunctionLowering::lowerStruct(const Instr& in) {
    const TypeInfo& info = typeInfo(module_.types[in.index].id);
    if (in.op == Op::StructNew || in.op == Op::StructNewDefault) {
        Ir* made = helper("newStruct", IrType::tagged(), {i32(static_cast<int32_t>(info.id))});
        if (in.op == Op::StructNew) {
            const size_t count = info.fields.size();
            const size_t first = stack_.size() - count;
            Ir* cell = count == 0 ? nullptr : bitsOf(made);
            for (size_t i = 0; i < count; ++i) {
                storeField(fieldPlace(cell, info, static_cast<uint32_t>(i)), info.fields[i], info.traced,
                           stack_[first + i]);
            }
            stack_.resize(first);
        }
        return push(made);
    }
    const auto index = static_cast<uint32_t>(in.value);
    const FieldType& field = info.fields[index];
    if (in.op == Op::StructSet) {
        Ir* value = pop();
        Ir* cell = cellBits(pop(), in.lane != 0);
        return storeField(fieldPlace(cell, info, index), field, info.traced, value);
    }
    Ir* cell = cellBits(pop(), in.lane != 0);
    push(loadField(fieldPlace(cell, info, index), field, info.traced, in.op == Op::StructGetS));
}

void FunctionLowering::lowerArray(const Instr& in) {
    const IrType none = IrType::void_type();
    const auto number = [&](uint64_t v) { return i32(static_cast<int32_t>(v)); };
    if (in.op == Op::ArrayLen) {
        Ir* cell = cellBits(pop(), in.lane != 0);
        return push(loadCell(IrType::i32(), b_.build_and(cell, u64(kAddressMask)),
                             static_cast<int32_t>(kCellLengthOffset)));
    }
    const TypeInfo& info = typeInfo(module_.types[in.index].id);
    const FieldType& element = info.fields[0];
    Ir* type = number(info.id);
    switch (in.op) {
        case Op::ArrayNewDefault: return push(helper("newArray", IrType::tagged(), {type, pop()}));
        case Op::ArrayNew: {
            Ir* length = pop();
            Ir* value = pop();
            Ir* made = helper("newArray", IrType::tagged(), {type, length});
            Ir* low = nullptr;
            Ir* high = nullptr;
            slotBits(element.type, value, low, high);
            helper("arrayFill", none, {bitsOf(made), i32(0), low, high, length});
            return push(made);
        }
        case Op::ArrayNewFixed: {
            const auto count = static_cast<uint32_t>(in.value);
            Ir* made = helper("newArray", IrType::tagged(), {type, number(count)});
            const size_t first = stack_.size() - count;
            Ir* cell = count == 0 ? nullptr : bitsOf(made);
            for (uint32_t i = 0; i < count; ++i) {
                storeField(elementPlace(cell, info, number(i), true), element, info.traced, stack_[first + i]);
            }
            stack_.resize(first);
            return push(made);
        }
        case Op::ArrayNewData:
        case Op::ArrayNewElem: {
            Ir* count = pop();
            Ir* from = pop();
            return push(helper(in.op == Op::ArrayNewData ? "newArrayData" : "newArrayElem", IrType::tagged(),
                               {instance_, type, number(in.value), from, count}));
        }
        case Op::ArrayGet:
        case Op::ArrayGetS:
        case Op::ArrayGetU: {
            Ir* index = pop();
            Ir* cell = cellBits(pop(), in.lane != 0);
            return push(loadField(elementPlace(cell, info, index, false), element, info.traced,
                                  in.op == Op::ArrayGetS));
        }
        case Op::ArraySet: {
            Ir* value = pop();
            Ir* index = pop();
            Ir* cell = cellBits(pop(), in.lane != 0);
            return storeField(elementPlace(cell, info, index, false), element, info.traced, value);
        }
        case Op::ArrayFill: {
            Ir* count = pop();
            Ir* low = nullptr;
            Ir* high = nullptr;
            slotBits(element.type, pop(), low, high);
            Ir* at = pop();
            helper("arrayFill", none, {bitsOf(pop()), at, low, high, count});
            return;
        }
        case Op::ArrayCopy: {
            Ir* count = pop();
            Ir* from = pop();
            Ir* source = bitsOf(pop());
            Ir* to = pop();
            helper("arrayCopy", none, {bitsOf(pop()), to, source, from, count});
            return;
        }
        case Op::ArrayInitData:
        case Op::ArrayInitElem: {
            Ir* count = pop();
            Ir* from = pop();
            Ir* at = pop();
            helper(in.op == Op::ArrayInitData ? "arrayInitData" : "arrayInitElem", none,
                   {instance_, bitsOf(pop()), at, number(in.value), from, count});
            return;
        }
        default: throw std::logic_error(std::string("no lowering for ") + opName(in.op));
    }
}

// ---------------------------------------------------------------- Typed references

void FunctionLowering::lowerBrOnNull(const Instr& in) {
    Ir* reference = pop();
    branchIf(isNull(reference, in.type()), in.index);
    push(reference);
}

void FunctionLowering::lowerBrOnNonNull(const Instr& in) {
    branchIf(b_.build_ne(bitsOf(stack_.back()), u64(nullRefBits(in.type()))), in.index);
    pop();
}

void FunctionLowering::lowerRefAsNonNull(const Instr& in) {
    trapIf(isNull(stack_.back(), in.type()), Trap::NullReference);
}

void FunctionLowering::lowerCallRef(const Instr& in) {
    const Signature& signature = *batch_.compiled.signature(in.index);
    Ir* func = pop();
    trapIf(b_.build_eq(func, i64(0)), Trap::NullReference);
    Ir* instance = loadFixed(IrType::i64(), func, offsetof(Func, instance));
    if (in.op == Op::ReturnCallRef) {
        return leaveTailCall(signature, instance, loadFixed(IrType::i64(), func, offsetof(Func, tailCode)));
    }
    Ir* code = loadFixed(IrType::ptr(), func, offsetof(Func, code));
    Ir* first = callPointer(code, in.index, popArguments(signature, instance));
    forgetBound();
    pushResults(signature, first);
}

}  // namespace bronze::wasm

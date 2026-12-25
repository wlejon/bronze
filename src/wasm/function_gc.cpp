#include "wasm/function_decoder.h"

// Typed references, structs, arrays, i31 and casts.

namespace bronze::wasm {

namespace {

constexpr ValType kI32 = ValType::I32;

bool hasDefault(const FieldType& field) { return !isNonNull(field.type); }

const char* storageName(const FieldType& field) {
    return field.packedBytes == 0 ? valTypeName(field.type) : field.packedBytes == 1 ? "i8" : "i16";
}

// The widest type of the reference's family.
ValType topOf(ValType t) {
    switch (familyOf(t)) {
        case RefFamily::Func: return ValType::FuncRef;
        case RefFamily::Extern: return ValType::ExternRef;
        case RefFamily::Exn: return ValType::ExnRef;
        default: return ValType::AnyRef;
    }
}

}  // namespace

bool FunctionDecoder::popRef(uint32_t position, uint32_t need, ValType& out) {
    if (!popAny(position, need, out)) return false;
    if (out == ValType::Bottom) out = kBottomRef;
    if (out == kBottomRef || isRefType(out)) return true;
    return typeError(position, "reference type", out, origins_[stack_.size()]);
}

bool FunctionDecoder::gc(Op op) {
    switch (op) {
        case Op::CallRef: return callRef(false);
        case Op::ReturnCallRef: return callRef(true);
        case Op::BrOnNull: return branchOnNull(true);
        case Op::BrOnNonNull: return branchOnNull(false);
        case Op::BrOnCast: return branchOnCast(false);
        case Op::BrOnCastFail: return branchOnCast(true);

        case Op::RefEq:
            if (!pop(ValType::EqRef, 1, 2) || !pop(ValType::EqRef, 0, 2)) return false;
            emit();
            return push(kI32);
        case Op::RefAsNonNull: {
            ValType type = ValType::Bottom;
            if (!popRef(0, 1, type)) return false;
            cur_.setType(type);
            emit();
            return push(asNonNull(type));
        }
        case Op::RefTest:
        case Op::RefTestNull:
        case Op::RefCast:
        case Op::RefCastNull:
            return castOp(op);
        case Op::AnyConvertExtern:
        case Op::ExternConvertAny: {
            const bool toAny = op == Op::AnyConvertExtern;
            ValType type = ValType::Bottom;
            if (!popRef(0, 1, type)) return false;
            const ValType wanted = toAny ? ValType::ExternRef : ValType::AnyRef;
            if (!isSubtype(type, wanted)) {
                return typeError(0, std::string("type ") + valTypeName(wanted), type, origins_[stack_.size()]);
            }
            emit();
            const ValType result = toAny ? ValType::AnyRef : ValType::ExternRef;
            return push(isNonNull(type) ? asNonNull(result) : result);
        }
        case Op::RefI31:
            if (!pop(kI32, 0, 1)) return false;
            emit();
            return push(asNonNull(ValType::I31Ref));
        case Op::I31GetS:
        case Op::I31GetU:
            if (!pop(ValType::I31Ref, 0, 1)) return false;
            emit();
            return push(kI32);

        case Op::StructNew:
        case Op::StructNewDefault:
        case Op::StructGet:
        case Op::StructGetS:
        case Op::StructGetU:
        case Op::StructSet:
            return structOp(op);
        case Op::ArrayNew:
        case Op::ArrayNewDefault:
        case Op::ArrayNewFixed:
        case Op::ArrayNewData:
        case Op::ArrayNewElem:
            return newArray(op);
        case Op::ArrayInitData:
        case Op::ArrayInitElem:
            return initArray(op);
        default:
            return arrayOp(op);
    }
}

bool FunctionDecoder::callRef(bool tail) {
    if (!typeIndex(cur_.index, TypeKind::Func)) return false;
    const uint32_t params = m_.types[cur_.index].paramCount;
    return pop(declaredRef(cur_.index, true), params, params + 1) && finishCall(cur_.index, tail);
}

bool FunctionDecoder::branchKeeping(uint32_t frame, size_t kept, ValType result) {
    const std::span<const ValType> types = frames_[frame].labelTypes().first(kept);
    if (!checkTop(types, "branch")) return false;
    cur_.index = frames_[frame].control;
    emit();
    noteBranch(frame);
    dropTop(kept);
    return push(types) && (result == ValType::Bottom || push(result));
}

bool FunctionDecoder::branchOnNull(bool branchIfNull) {
    uint32_t frame = 0;
    ValType type = ValType::Bottom;
    if (!label(frame) || !popRef(0, 1, type)) return false;
    cur_.setType(type);
    const std::span<const ValType> types = frames_[frame].labelTypes();
    if (branchIfNull) {
        if (!branchKeeping(frame, types.size(), ValType::Bottom)) return false;
        return push(asNonNull(type));
    }
    if (types.empty()) return fail("br_on_non_null must target a branch of arity at least 1");
    if (!isRefType(types.back()) || !isSubtype(asNonNull(type), types.back())) {
        return fail(formatMessage("type error in branch[%u] (expected %s, got %s)",
                                  static_cast<uint32_t>(types.size() - 1), valTypeName(types.back()),
                                  valTypeName(asNonNull(type))));
    }
    return branchKeeping(frame, types.size() - 1, ValType::Bottom);
}

bool FunctionDecoder::branchOnCast(bool branchIfFails) {
    const uint32_t at = r_->pos();
    const uint8_t flags = r_->u8("cast flags");
    uint32_t frame = 0;
    if (!r_->ok()) return false;
    if (flags > 3) return r_->fail(at, formatMessage("invalid br_on_cast flags %u", unsigned{flags}));
    if (!label(frame)) return false;
    const ValType from = r_->heapType((flags & 1) != 0);
    const ValType to = r_->heapType((flags & 2) != 0);
    if (!r_->ok()) return false;
    if (!isSubtype(to, from)) {
        return fail(formatMessage("invalid types for %s: %s is not a subtype of %s", opName(cur_.op),
                                  valTypeName(to), valTypeName(from)));
    }
    if (!pop(from, 0, 1)) return false;
    // What is left when the cast fails: no null, if the target takes null.
    const ValType rest = isNonNull(to) ? from : asNonNull(from);
    const ValType carried = branchIfFails ? rest : to;
    const std::span<const ValType> types = frames_[frame].labelTypes();
    if (types.empty()) return fail(formatMessage("%s must target a branch of arity at least 1", opName(cur_.op)));
    if (!isSubtype(carried, types.back())) {
        return fail(formatMessage("type error in branch[%u] (expected %s, got %s)",
                                  static_cast<uint32_t>(types.size() - 1), valTypeName(types.back()),
                                  valTypeName(carried)));
    }
    cur_.setType(to);
    return branchKeeping(frame, types.size() - 1, branchIfFails ? to : rest);
}

bool FunctionDecoder::castOp(Op op) {
    const bool nullable = op == Op::RefTestNull || op == Op::RefCastNull;
    const ValType target = r_->heapType(nullable);
    if (!r_->ok() || !pop(topOf(target), 0, 1)) return false;
    cur_.setType(target);
    emit();
    return push(op == Op::RefTest || op == Op::RefTestNull ? kI32 : target);
}

bool FunctionDecoder::structOp(Op op) {
    if (!typeIndex(cur_.index, TypeKind::Struct)) return false;
    const std::vector<FieldType>& fields = typeInfo(m_.types[cur_.index].id).fields;
    if (op == Op::StructNew || op == Op::StructNewDefault) {
        const auto count = static_cast<uint32_t>(fields.size());
        for (uint32_t i = count; i-- > 0;) {
            if (op == Op::StructNewDefault) {
                if (hasDefault(fields[i])) continue;
                return fail(formatMessage("struct.new_default: struct type %u has field %u of non-defaultable type %s",
                                          cur_.index, i, valTypeName(fields[i].type)));
            }
            if (!pop(fields[i].type, i, count)) return false;
        }
        emit();
        return push(declaredRef(cur_.index, false));
    }

    const uint32_t at = r_->pos();
    const uint32_t index = r_->u32("field index");
    if (!r_->ok()) return false;
    if (index >= fields.size()) return r_->fail(at, formatMessage("invalid field index: %u", index));
    const FieldType& field = fields[index];
    cur_.value = index;
    cur_.setType(field.type);
    if (op == Op::StructSet) {
        if (!field.isMutable) {
            return fail(formatMessage("struct.set: Field %u of type %u is immutable.", index, cur_.index));
        }
        if (!pop(field.type, 1, 2) || !pop(declaredRef(cur_.index, true), 0, 2)) return false;
        emit();
        return true;
    }
    if ((op == Op::StructGet) != (field.packedBytes == 0)) {
        return fail(formatMessage("%s: Field %u of type %u has type %s. Use %s instead.", opName(op), index,
                                  cur_.index, storageName(field),
                                  field.packedBytes != 0 ? "struct.get_s or struct.get_u" : "struct.get"));
    }
    if (!pop(declaredRef(cur_.index, true), 0, 1)) return false;
    emit();
    return push(field.type);
}

bool FunctionDecoder::segmentMatches(const char* what, const FieldType& element, uint32_t type) {
    if (!isRefType(element.type)) {
        return fail(formatMessage("%s can only be used with reference-type arrays, found array type #%u instead",
                                  what, type));
    }
    const ValType given = m_.elements[cur_.index].type;
    if (isSubtype(given, element.type)) return true;
    return fail(formatMessage("%s: segment type %s is not a subtype of array element type %s", what,
                              valTypeName(given), valTypeName(element.type)));
}

bool FunctionDecoder::newArray(Op op) {
    uint32_t type = 0;
    if (!typeIndex(type, TypeKind::Array)) return false;
    const FieldType& element = typeInfo(m_.types[type].id).fields[0];
    if (op == Op::ArrayNewData || op == Op::ArrayNewElem) {
        // Each reads its segment's index into cur_.index.
        if (op == Op::ArrayNewData) {
            if (!dataIndex()) return false;
            if (isRefType(element.type)) {
                return fail(formatMessage("array.new_data can only be used with numeric-type arrays, "
                                          "found array type #%u instead",
                                          type));
            }
        } else if (!elementIndex() || !segmentMatches("array.new_elem", element, type)) {
            return false;
        }
        cur_.value = cur_.index;
        cur_.index = type;
        if (!pop(kI32, 1, 2) || !pop(kI32, 0, 2)) return false;
        emit();
        return push(declaredRef(type, false));
    }

    cur_.index = type;
    cur_.setType(element.type);
    if (op == Op::ArrayNewFixed) {
        const uint32_t at = r_->pos();
        const uint32_t count = r_->u32("array length");
        if (!r_->ok()) return false;
        if (count > kMaxFixedArray) {
            return r_->fail(at, formatMessage("Requested length %u for array.new_fixed too large, maximum is %u",
                                              count, kMaxFixedArray));
        }
        for (uint32_t i = count; i-- > 0;) {
            if (!pop(element.type, i, count)) return false;
        }
        cur_.value = count;
    } else if (op == Op::ArrayNew) {
        if (!pop(kI32, 1, 2) || !pop(element.type, 0, 2)) return false;
    } else {
        if (!hasDefault(element)) {
            return fail(formatMessage("array.new_default: array type %u has non-defaultable element type %s", type,
                                      valTypeName(element.type)));
        }
        if (!pop(kI32, 0, 1)) return false;
    }
    emit();
    return push(declaredRef(type, false));
}

bool FunctionDecoder::initArray(Op op) {
    uint32_t type = 0;
    if (!typeIndex(type, TypeKind::Array)) return false;
    const FieldType& element = typeInfo(m_.types[type].id).fields[0];
    if (!element.isMutable) {
        return fail(formatMessage("%s can only be used with mutable arrays, found array type #%u instead",
                                  opName(op), type));
    }
    if (op == Op::ArrayInitData) {
        if (!dataIndex()) return false;
        if (isRefType(element.type)) {
            return fail(formatMessage("array.init_data can only be used with numeric-type arrays, "
                                      "found array type #%u instead",
                                      type));
        }
    } else if (!elementIndex() || !segmentMatches("array.init_elem", element, type)) {
        return false;
    }
    cur_.value = cur_.index;
    cur_.index = type;
    if (!pop(kI32, 3, 4) || !pop(kI32, 2, 4) || !pop(kI32, 1, 4) || !pop(declaredRef(type, true), 0, 4)) {
        return false;
    }
    emit();
    return true;
}

bool FunctionDecoder::arrayOp(Op op) {
    if (op == Op::ArrayLen) {
        if (!pop(ValType::ArrayRef, 0, 1)) return false;
        emit();
        return push(kI32);
    }
    if (!typeIndex(cur_.index, TypeKind::Array)) return false;
    const FieldType& element = typeInfo(m_.types[cur_.index].id).fields[0];
    const ValType array = declaredRef(cur_.index, true);
    cur_.setType(element.type);
    const bool writes = op == Op::ArraySet || op == Op::ArrayFill || op == Op::ArrayCopy;
    if (writes && !element.isMutable) {
        const char* format = op == Op::ArraySet    ? "array.set: Array type %u is immutable"
                             : op == Op::ArrayFill ? "array.init: Array type #%u is immutable"
                                                   : "array.copy: immediate destination array type #%u is immutable";
        return fail(formatMessage(format, cur_.index));
    }
    switch (op) {
        case Op::ArrayGet:
        case Op::ArrayGetS:
        case Op::ArrayGetU:
            if ((op == Op::ArrayGet) != (element.packedBytes == 0)) {
                return fail(formatMessage("%s: Array type %u has type %s. Use %s instead.", opName(op), cur_.index,
                                          storageName(element),
                                          element.packedBytes != 0 ? "array.get_s or array.get_u" : "array.get"));
            }
            if (!pop(kI32, 1, 2) || !pop(array, 0, 2)) return false;
            emit();
            return push(element.type);
        case Op::ArraySet:
            if (!pop(element.type, 2, 3) || !pop(kI32, 1, 3) || !pop(array, 0, 3)) return false;
            break;
        case Op::ArrayFill:
            if (!pop(kI32, 3, 4) || !pop(element.type, 2, 4) || !pop(kI32, 1, 4) || !pop(array, 0, 4)) {
                return false;
            }
            break;
        case Op::ArrayCopy: {
            uint32_t source = 0;
            if (!typeIndex(source, TypeKind::Array)) return false;
            const FieldType& from = typeInfo(m_.types[source].id).fields[0];
            if (from.packedBytes != element.packedBytes || !isSubtype(from.type, element.type)) {
                return fail(formatMessage("array.copy: source array's #%u element type is not a subtype of "
                                          "destination array's #%u element type",
                                          source, cur_.index));
            }
            cur_.value = source;
            if (!pop(kI32, 4, 5) || !pop(kI32, 3, 5) || !pop(declaredRef(source, true), 2, 5) ||
                !pop(kI32, 1, 5) || !pop(array, 0, 5)) {
                return false;
            }
            break;
        }
        default:
            return fail(formatMessage("Invalid opcode 0x%x", static_cast<unsigned>(op)));
    }
    emit();
    return true;
}

}  // namespace bronze::wasm

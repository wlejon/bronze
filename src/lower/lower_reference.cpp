// A property as the target of a read, a write, or both: `o.k`, `o[k]`,
// `super.k`, `super[k]` and `o.#k` (ECMA-262 6.2.5, the Reference Record).
//
// What names the property is evaluated once, whatever is then done with it:
// `f().k += 1` calls `f` once and `a[i++]++` increments `i` once. Assignment
// (lower_expr_assign.cpp), update (lower_update.cpp) and the reads of `super`
// (lower_class.cpp) all go through the four functions here, so a form of
// target cannot be known to one of them and missing from another.

#include <optional>
#include <utility>
#include <vector>

#include "ast/ast.h"
#include "lower/lowerer.h"

namespace bronze::lower {

// The reference `target` evaluates to; `known` says whether it is a property's.
// `again`: it is read and then written. GetValue turns the name into a property
// key and the reference keeps the key (6.2.5.5 step 3.c), so an object key's
// `toString` runs once, before the read, and not again for the write.
std::optional<Lowerer::PropertyReference> Lowerer::lowerPropertyReference(const ast::Expr& target, bool again,
                                                                          bool& known, il::Function& ilFn) {
    known = true;
    PropertyReference ref;
    if (const auto* mem = ast::exactAs<const ast::MemberAccess*>(&target)) {
        auto objVal = lowerExpr(*mem->object, ilFn);
        if (!objVal) return std::nullopt;
        ref.base = boxValueIfNeeded(*objVal, ilFn);
        if (mem->isPrivate) {
            ref.kind = PropertyReference::Kind::Private;
            ref.privateMember = mem;
        } else {
            ref.keyIndex = getKeyConstantIndex(mem->property);
        }
        return ref;
    }
    if (const auto* idx = ast::exactAs<const ast::IndexAccess*>(&target)) {
        auto objVal = lowerExpr(*idx->object, ilFn);
        if (!objVal) return std::nullopt;
        ref.base = boxValueIfNeeded(*objVal, ilFn);
        // A literal key is a name known here, so it takes the inline-cached
        // path a member access does.
        if (const std::optional<uint32_t> literalKey = literalIndexKey(*idx->index)) {
            ref.keyIndex = *literalKey;
            return ref;
        }
        ref.kind = PropertyReference::Kind::Keyed;
        auto keyVal = lowerExpr(*idx->index, ilFn);
        if (!keyVal) return std::nullopt;
        ref.key = again ? emitReferenceKey(ref.base, *keyVal, ilFn) : boxValueIfNeeded(*keyVal, ilFn);
        return ref;
    }
    if (const auto* sm = ast::exactAs<const ast::SuperMember*>(&target)) {
        // 13.3.7.1: the receiver binding is read first, and throws first; then
        // the key's expression; and only then the home object's prototype
        // (13.3.7.3 step 3), which that expression may have changed.
        if (!emitThisBindingCheck(sm, sm->span, ilFn)) return std::nullopt;
        auto thisVal = lowerThisValue(sm->span, ilFn);
        if (!thisVal) return std::nullopt;
        ref.receiver = boxValueIfNeeded(*thisVal, ilFn);
        std::optional<Value> keyVal;
        if (sm->propertyExpr != nullptr) {
            keyVal = lowerExpr(*sm->propertyExpr, ilFn);
            if (!keyVal) return std::nullopt;
        }
        auto base = lowerSuperLookupStart(*sm, ilFn);
        if (!base) return std::nullopt;
        ref.base = *base;
        if (keyVal) {
            ref.kind = PropertyReference::Kind::SuperKeyed;
            ref.key = again ? emitReferenceKey(ref.base, *keyVal, ilFn) : boxValueIfNeeded(*keyVal, ilFn);
        } else {
            ref.kind = PropertyReference::Kind::SuperNamed;
            ref.keyIndex = getKeyConstantIndex(sm->property);
        }
        return ref;
    }
    known = false;
    return std::nullopt;
}

// The key a reference is read and then written with. A key of a type that is
// no object's is its own; the helper runs ToObject of the base first, as
// GetValue does.
Lowerer::Value Lowerer::emitReferenceKey(Value base, Value key, il::Function& ilFn) {
    if (key.type != il::Type::Dynamic) return boxValueIfNeeded(key, ilFn);
    il::Instruction inst;
    inst.op = il::Op::ToPropertyKey;
    inst.type = il::Type::Dynamic;
    inst.result = ilFn.valueCount++;
    inst.operands = {base.id, key.id};
    emitInst(ilFn, inst);
    return Value{inst.result, il::Type::Dynamic};
}

// 6.2.5.5 GetValue.
std::optional<Lowerer::Value> Lowerer::readReference(const PropertyReference& ref, il::Function& ilFn) {
    il::Instruction inst;
    inst.type = il::Type::Dynamic;
    switch (ref.kind) {
        case PropertyReference::Kind::Private:
            return lowerPrivateRead(*ref.privateMember, ref.base, ilFn);
        case PropertyReference::Kind::Named:
            inst.op = il::Op::PropGet;
            inst.operands = {ref.base.id};
            inst.keyIndex = ref.keyIndex;
            inst.icIndex = icSiteCounter_++;
            break;
        case PropertyReference::Kind::Keyed:
            inst.op = il::Op::ElemGet;
            inst.operands = {ref.base.id, ref.key.id};
            break;
        case PropertyReference::Kind::SuperNamed:
            inst.op = il::Op::SuperGet;
            inst.operands = {ref.base.id, ref.receiver.id};
            inst.keyIndex = ref.keyIndex;
            break;
        case PropertyReference::Kind::SuperKeyed:
            inst.op = il::Op::Call;
            inst.operands = {ref.base.id, ref.key.id, ref.receiver.id};
            inst.calleeIndex = registerExternalFunction(
                "bronze_super_elem_get", il::Type::Dynamic,
                {il::Type::Dynamic, il::Type::Dynamic, il::Type::Dynamic});
            break;
    }
    inst.result = ilFn.valueCount++;
    emitInst(ilFn, inst);
    return Value{inst.result, il::Type::Dynamic};
}

// 6.2.5.6 PutValue of a boxed value. The reference is strict exactly when the
// code it is written in is, and that alone decides whether a refused write
// throws (step 3.d).
bool Lowerer::writeReference(const PropertyReference& ref, Value stored, il::Function& ilFn) {
    il::Instruction inst;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.immI32 = strictFlag();
    switch (ref.kind) {
        case PropertyReference::Kind::Private:
            return lowerPrivateWrite(*ref.privateMember, ref.base, stored, ilFn);
        case PropertyReference::Kind::Named:
            inst.op = il::Op::PropSet;
            inst.operands = {ref.base.id, stored.id};
            inst.keyIndex = ref.keyIndex;
            inst.icIndex = icSiteCounter_++;
            break;
        case PropertyReference::Kind::Keyed:
            inst.op = il::Op::ElemSet;
            inst.operands = {ref.base.id, ref.key.id, stored.id};
            break;
        case PropertyReference::Kind::SuperNamed:
            inst.op = il::Op::SuperSet;
            inst.operands = {ref.base.id, ref.receiver.id, stored.id};
            inst.keyIndex = ref.keyIndex;
            break;
        case PropertyReference::Kind::SuperKeyed: {
            il::Instruction strict;
            strict.op = il::Op::ConstBool;
            strict.type = il::Type::Bool;
            strict.result = ilFn.valueCount++;
            strict.immI32 = strictFlag() ? 1 : 0;
            emitInst(ilFn, strict);
            inst.op = il::Op::Call;
            inst.immI32 = 0;
            inst.operands = {ref.base.id, ref.key.id, ref.receiver.id, stored.id, strict.result};
            inst.calleeIndex = registerExternalFunction(
                "bronze_super_elem_set", il::Type::Void,
                {il::Type::Dynamic, il::Type::Dynamic, il::Type::Dynamic, il::Type::Dynamic, il::Type::Bool});
            break;
        }
    }
    emitInst(ilFn, inst);
    return true;
}

// `x &&= v`, `x ||= v`, `x ??= v` (13.15.2) once `x` is read: `assign` lowers
// `v` and the write, and answers the value written; it runs only where the
// operator's test of `current` says so.
std::optional<Lowerer::Value> Lowerer::emitLogicalAssign(ast::BinaryOp op, Value current,
                                                         const std::function<std::optional<Value>()>& assign,
                                                         il::Function& ilFn) {
    il::ValueId condId = il::kNoValue;
    if (op == ast::BinaryOp::NullishAssign) {
        // An unboxed value is neither null nor undefined.
        if (current.type != il::Type::Dynamic) return current;
        condId = ilFn.valueCount++;
        il::Instruction nullish;
        nullish.op = il::Op::IsNullish;
        nullish.type = il::Type::Bool;
        nullish.result = condId;
        nullish.operands = {current.id};
        emitInst(ilFn, nullish);
    } else {
        condId = lowerConditionFromVal(current, ilFn).id;
    }

    const il::BlockId bRhs = createBlock(ilFn);
    const il::BlockId bJoin = createBlock(ilFn);
    const size_t entryBlockIdx = currentBlockIdx_;
    auto stateEntry = snapshotVarStates();

    setCurrentBlock(bRhs);
    const std::optional<Value> assigned = assign();
    if (!assigned) return std::nullopt;
    auto stateRhs = snapshotVarStates();
    const bool rhsReaches = !currentBlockIsTerminated(ilFn);
    const size_t rhsEndBlockIdx = currentBlockIdx_;

    const il::Type joinType = current.type == assigned->type ? current.type : il::Type::Dynamic;
    const auto joined = [&](Value v) {
        return joinType == il::Type::Dynamic ? boxValueIfNeeded(v, ilFn) : unboxValueIfNeeded(v, joinType, ilFn);
    };
    const il::ValueId result = ilFn.valueCount++;
    ilFn.blocks[bJoin].params.push_back({result, joinType});
    ExprJoin join = makeExprJoin(stateEntry, stateRhs, bJoin, ilFn);

    setCurrentBlock(entryBlockIdx);
    std::vector<il::ValueId> skipArgs{joined(current).id};
    appendExprJoinArgs(skipArgs, join, stateEntry, ilFn);
    il::BlockTarget write{.block = bRhs, .args = {}};
    il::BlockTarget skip{.block = bJoin, .args = std::move(skipArgs)};
    il::Instruction br;
    br.op = il::Op::Branch;
    br.type = il::Type::Void;
    br.result = il::kNoValue;
    br.operands = {condId};
    br.target = write;
    br.elseTarget = skip;
    if (op == ast::BinaryOp::LogicalOrAssign) std::swap(br.target, br.elseTarget);
    ilFn.blocks[entryBlockIdx].instructions.push_back(br);

    if (rhsReaches) {
        setCurrentBlock(rhsEndBlockIdx);
        std::vector<il::ValueId> args{joined(*assigned).id};
        appendExprJoinArgs(args, join, stateRhs, ilFn);
        il::Instruction jmp;
        jmp.op = il::Op::Jump;
        jmp.type = il::Type::Void;
        jmp.result = il::kNoValue;
        jmp.target = il::BlockTarget{.block = bJoin, .args = std::move(args)};
        emitInst(ilFn, jmp);
    }

    setCurrentBlock(bJoin);
    restoreVarStates(stateEntry);
    bindExprJoinParams(join);
    return Value{result, joinType};
}

}  // namespace bronze::lower

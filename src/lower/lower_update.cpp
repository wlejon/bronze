// Update expressions — `++x`, `x--`, `o.k++`, `a[i]--` (ECMA-262 13.4).
//
// One production, three reference kinds, and a single shared shape: evaluate
// the reference ONCE, read it, ToNumeric the old value, add or subtract one,
// write it back through the same reference. The postfix form yields the old
// value and the prefix form the new one, and the difference between them is
// only which of the two values is returned — never a second read.
//
// It lives apart from `lower_expr.cpp` because the reference part is what
// makes it hard: `f().k++` may call `f` once and `a[i++]++` may increment `i`
// once, which is the same evaluation-order contract compound assignment signs
// (13.15.2) and nothing else in the unary family has.

#include <optional>
#include <string>

#include "lower/lowerer.h"
#include "ast/ast.h"

namespace bronze::lower {

namespace {
bool isIncrement(ast::UnaryOp op) {
    return op == ast::UnaryOp::PreInc || op == ast::UnaryOp::PostInc;
}
bool isPrefix(ast::UnaryOp op) {
    return op == ast::UnaryOp::PreInc || op == ast::UnaryOp::PreDec;
}
}  // namespace

// ToNumeric(oldValue), which every reference kind runs BEFORE the arithmetic
// (13.4.2.1 step 2) so that `o.k = "5"; o.k++` and `let k = "5"; k++` agree
// about what the old value was — and, for a postfix update, about what the
// expression yields.
//
// A typed operand is unboxed and the whole update stays in f64s. A BOXED one
// keeps its box: ToNumeric answers with a Number *or a BigInt*, and
// `unbox.f64` is ToNumber, which refuses the second.
Lowerer::Value Lowerer::emitUpdateOld(Value oldVal, il::Function& ilFn) {
    if (oldVal.type != il::Type::Dynamic) {
        return unboxValueIfNeeded(oldVal, il::Type::F64, ilFn);
    }
    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::ToNumeric;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.operands = {oldVal.id};
    emitInst(ilFn, inst);
    return Value{res, il::Type::Dynamic};
}

// ToNumeric(oldValue) ± 1. On a proven number that is an f64 add against a
// constant; on a boxed value it is `numeric.step`, because the ONE to add has
// the operand's own type — 1n for a BigInt — and no constant is right for both.
Lowerer::Value Lowerer::emitUpdateStep(Value oldNumeric, ast::UnaryOp op, il::Function& ilFn) {
    if (oldNumeric.type == il::Type::Dynamic) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::NumericStep;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.immI32 = isIncrement(op) ? 1 : -1;
        inst.operands = {oldNumeric.id};
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }
    il::ValueId oneRes = ilFn.valueCount++;
    il::Instruction oneInst;
    oneInst.op = il::Op::ConstF64;
    oneInst.type = il::Type::F64;
    oneInst.result = oneRes;
    oneInst.immF64 = 1.0;
    emitInst(ilFn, oneInst);

    il::ValueId newValId = ilFn.valueCount++;
    il::Instruction calcInst;
    calcInst.op = isIncrement(op) ? il::Op::Add : il::Op::Sub;
    calcInst.type = il::Type::F64;
    calcInst.result = newValId;
    calcInst.operands = {oldNumeric.id, oneRes};
    emitInst(ilFn, calcInst);
    return Value{newValId, il::Type::F64};
}

std::optional<Lowerer::Value> Lowerer::lowerUpdate(const ast::Unary& un, il::Function& ilFn) {
    // A property (lower_reference.cpp): an accessor pair sees one receiver for
    // its getter and its setter.
    bool isProperty = false;
    const auto ref = lowerPropertyReference(*un.operand, /*again=*/true, isProperty, ilFn);
    if (isProperty) {
        if (!ref) return std::nullopt;
        const auto current = readReference(*ref, ilFn);
        if (!current) return std::nullopt;
        const Value numOld = emitUpdateOld(*current, ilFn);
        const Value newVal = emitUpdateStep(numOld, un.op, ilFn);
        if (!writeReference(*ref, boxValueIfNeeded(newVal, ilFn), ilFn)) return std::nullopt;
        return isPrefix(un.op) ? newVal : numOld;
    }
    const auto* ident = ast::exactAs<const ast::Ident*>(un.operand.get());
    if (!ident) {
        diags_.error(un.span, "invalid update operand: ++/-- needs a variable or a property");
        return std::nullopt;
    }
    // An update expression is a read and a write of the same target, so it
    // resolves the target exactly as assignment does: a binding of this
    // function, or — failing that — a slot in an enclosing scope's environment
    // record. Looking only in `activeVarMap_` made `() => ++n` report
    // `undefined variable: n` for the very binding `n = n + 1` two lines away
    // resolves through the environment.
    auto it = activeVarMap_.find(ident->name);
    const bool isLocal = it != activeVarMap_.end();
    // An index rather than a reference, for the reason the assignment
    // path records: nothing between here and the write may lower a
    // closure, but the two paths must not differ in a way that only
    // holds by accident.
    const size_t bindingIdx = isLocal ? it->second : 0;
    uint32_t depth = 0;
    uint32_t index = 0;
    if (!isLocal &&
        (currentEnvValue_ == il::kNoValue || !findEnclosingEnvVar(ident->name, depth, index))) {
        if (writesGlobalObject(ident->name)) {
            // A global reference: read through ResolveName, which throws
            // when the global object lacks the name (13.4.4.1 step 1 is
            // GetValue), then written back as `x = v` writes one.
            Value numOld = emitUpdateOld(emitReferenceError(ident->name, ident->span, ilFn), ilFn);
            Value newVal = emitUpdateStep(numOld, un.op, ilFn);
            emitUnresolvedPut(ident->name, newVal, ident->span, ilFn);
            return isPrefix(un.op) ? newVal : numOld;
        }
        // A name the ladder DOES resolve, but not to something an
        // update can write: a module function, or a provided global.
        diags_.error(ident->span, "cannot assign to '" + ident->name + "'");
        return std::nullopt;
    }
    Value oldVal =
        isLocal ? readBinding(varBindings_[bindingIdx], ilFn) : emitEnvGet(depth, index, ilFn);
    Value numOld = emitUpdateOld(oldVal, ilFn);
    Value newVal = emitUpdateStep(numOld, un.op, ilFn);

    if (isLocal) {
        if (!refuseConstAssignment(varBindings_[bindingIdx], ilFn)) {
            writeBinding(varBindings_[bindingIdx], newVal, ilFn);
        }
    } else {
        emitEnvSet(depth, index, newVal, ilFn, /*assigning=*/true);
    }
    return isPrefix(un.op) ? newVal : numOld;
}

}  // namespace bronze::lower

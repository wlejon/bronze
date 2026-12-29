// The assignment operators: `=`, the compound forms, and the three logical
// ones, over a property (lower_reference.cpp), a local binding, an environment
// slot or a global.
//
// Everything here evaluates a REFERENCE, reads through it, combines, and
// writes back (13.15.2). Nothing in lower_expr.cpp writes to anything.

#include <string>
#include <vector>

#include "lower/lowerer.h"
#include "ast/ast.h"

namespace bronze::lower {

std::optional<Lowerer::Value> Lowerer::lowerAssignment(const ast::Binary* bin,
                                                       il::Function& ilFn) {
    // A class field's synthesized statement is a definition, never any of the
    // assignments below (lower_class_fields.cpp).
    if (const auto* mem = ast::exactAs<const ast::MemberAccess*>(bin->lhs.get());
        mem != nullptr && mem->isFieldDefine) {
        return lowerFieldDefinition(*mem, *bin->rhs, ilFn);
    }
    if (const auto* idx = ast::exactAs<const ast::IndexAccess*>(bin->lhs.get());
        idx != nullptr && idx->isFieldDefine) {
        return lowerComputedFieldDefinition(*idx, *bin->rhs, ilFn);
    }
    if (nativeManifest_) {
        if (auto nativeAssign = tryLowerNativeAssignment(bin, ilFn)) {
            return nativeAssign;
        }
    }

    const bool isLogical = bin->op == ast::BinaryOp::LogicalAndAssign ||
                           bin->op == ast::BinaryOp::LogicalOrAssign ||
                           bin->op == ast::BinaryOp::NullishAssign;
    const bool compound = bin->op != ast::BinaryOp::Assign;

    // A property (lower_reference.cpp). 13.15.2: the reference, its value
    // where the operator reads it, the right-hand side, the write.
    bool isProperty = false;
    const auto ref = lowerPropertyReference(*bin->lhs, /*again=*/compound, isProperty, ilFn);
    if (isProperty) {
        if (!ref) return std::nullopt;
        std::optional<Value> current;
        if (compound) {
            current = readReference(*ref, ilFn);
            if (!current) return std::nullopt;
        }
        const auto assign = [&]() -> std::optional<Value> {
            // A private field's initializer is named like a public one's.
            const auto* mem = ast::exactAs<const ast::MemberAccess*>(bin->lhs.get());
            auto rhsVal = mem && mem->isPrivateDefine ? lowerNamedEvaluation(*bin->rhs, mem->property, ilFn)
                                                      : lowerExpr(*bin->rhs, ilFn);
            if (!rhsVal) return std::nullopt;
            const Value stored = boxValueIfNeeded(
                compound && !isLogical ? emitCompoundCombine(*current, *rhsVal, bin->op, ilFn) : *rhsVal, ilFn);
            if (!writeReference(*ref, stored, ilFn)) return std::nullopt;
            return stored;
        };
        return isLogical ? emitLogicalAssign(bin->op, *current, assign, ilFn) : assign();
    }
    if (const auto* ident = ast::exactAs<const ast::Ident*>(bin->lhs.get())) {
        auto it = activeVarMap_.find(ident->name);
        const bool isLocal = it != activeVarMap_.end();
        const size_t bindingIdx = isLocal ? it->second : 0;
        uint32_t depth = 0;
        uint32_t index = 0;
        // A name no scope declares is a reference to the global environment:
        // read through ResolveName (a ReferenceError when the global object
        // lacks it) and written through emitUnresolvedPut, which creates it
        // in sloppy code.
        bool isGlobal = false;
        if (!isLocal) {
            if (currentEnvValue_ == il::kNoValue ||
                !findEnclosingEnvVar(ident->name, depth, index)) {
                if (!writesGlobalObject(ident->name)) {
                    diags_.error(ident->span, "cannot assign to '" + ident->name + "'");
                    return std::nullopt;
                }
                isGlobal = true;
            }
        }
        auto readTarget = [&]() {
            if (isGlobal) return emitReferenceError(ident->name, ident->span, ilFn);
            return isLocal ? readBinding(varBindings_[bindingIdx], ilFn) : emitEnvGet(depth, index, ilFn);
        };
        auto writeTarget = [&](Value v) {
            if (isGlobal) {
                emitUnresolvedPut(ident->name, v, ident->span, ilFn);
            } else if (isLocal) {
                if (!refuseConstAssignment(varBindings_[bindingIdx], ilFn)) {
                    writeBinding(varBindings_[bindingIdx], v, ilFn);
                }
            } else {
                emitEnvSet(depth, index, v, ilFn, /*assigning=*/true);
            }
        };

        if (isLogical) {
            const auto result = emitLogicalAssign(
                bin->op, readTarget(),
                [&]() -> std::optional<Value> {
                    // 13.15.2: only a target written without parentheses names
                    // the function assigned to it.
                    auto rhsVal = ident->parenthesized ? lowerExpr(*bin->rhs, ilFn)
                                                       : lowerNamedEvaluation(*bin->rhs, sourceSpelling(ident->name), ilFn);
                    if (rhsVal) writeTarget(*rhsVal);
                    return rhsVal;
                },
                ilFn);
            if (result && isLocal && !varBindings_[bindingIdx].inEnv && !varBindings_[bindingIdx].isConst &&
                result->type == il::Type::F64) {
                varBindings_[bindingIdx].valueId = result->id;
                varBindings_[bindingIdx].type = il::Type::F64;
            }
            return result;
        }

        std::optional<Value> curVal;
        if (compound) curVal = readTarget();

        auto rhsVal = compound || ident->parenthesized ? lowerExpr(*bin->rhs, ilFn)
                               : lowerNamedEvaluation(*bin->rhs, sourceSpelling(ident->name), ilFn);
        if (!rhsVal) return std::nullopt;

        Value stored = compound ? emitCompoundCombine(*curVal, *rhsVal, bin->op, ilFn)
                                : *rhsVal;
        writeTarget(stored);
        // The binding now holds this: a handle of a known class, or — for
        // anything else — no longer one.
        noteNativeClassOfBinding(ident->name, stored.nativeClass);
        return stored;
    }
    // An array or object literal on the left never arrives here: the parser
    // refines it into a `DestructuringAssign` the moment it sees the `=`, which
    // is a node of its own and not an assignment with a strange target.
    diags_.error(bin->span, "invalid assignment target");
    return std::nullopt;
}


}  // namespace bronze::lower

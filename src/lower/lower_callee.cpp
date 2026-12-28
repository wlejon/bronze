#include <optional>

#include "ast/ast.h"
#include "lower/lowerer.h"

namespace bronze::lower {

// The function a call calls and the receiver it is given, for the callee of a
// call and the tag of a template (13.3.6.1, 13.3.11.1): a property's base is
// the receiver, evaluated once; any other callee has none.
std::optional<Lowerer::CalleeAndReceiver> Lowerer::lowerCallee(const ast::Expr& callee, il::Function& ilFn,
                                                               bool onSpine) {
    onSpine = onSpine && !callee.parenthesized;
    if (!onSpine && ast::containsOptionalLink(callee)) {
        // `(a?.b)(x)`: the parentheses end the chain, so its short circuit
        // reaches this callee and not the call, and `a` is still the receiver.
        CalleeAndReceiver parts;
        const auto fn = lowerChainJoin(
            [&]() -> std::optional<Value> {
                const auto inner = lowerCalleeParts(callee, ilFn, /*onSpine=*/true);
                if (!inner) return std::nullopt;
                parts = *inner;
                return parts.fn;
            },
            ChainMiss::Undefined, ilFn, &parts.receiver);
        if (!fn) return std::nullopt;
        parts.fn = *fn;
        return parts;
    }
    return lowerCalleeParts(callee, ilFn, onSpine);
}

std::optional<Lowerer::CalleeAndReceiver> Lowerer::lowerCalleeParts(const ast::Expr& callee, il::Function& ilFn,
                                                                    bool onSpine) {
    // `super.m(...)` is the one call whose callee and receiver come from
    // different objects: the function is found on the PARENT prototype, and it
    // runs on the current receiver.
    if (const auto* superMem = ast::exactAs<const ast::SuperMember*>(&callee)) {
        bool isProperty = false;
        const auto ref = lowerPropertyReference(*superMem, /*again=*/false, isProperty, ilFn);
        if (!ref) return std::nullopt;
        const auto fnVal = readReference(*ref, ilFn);
        if (!fnVal) return std::nullopt;
        return CalleeAndReceiver{boxValueIfNeeded(*fnVal, ilFn), ref->receiver};
    }
    if (const auto* mem = ast::exactAs<const ast::MemberAccess*>(&callee)) {
        // The callee is itself a chain link, so its base continues the spine
        // and its own `?.` short-circuits the whole chain — and the RECEIVER
        // is still `mem->object`, which is what keeps `o.m?.()` calling `m`
        // on `o` rather than on undefined.
        auto objVal = lowerChainBase(*mem->object, ilFn, onSpine);
        if (!objVal) return std::nullopt;
        const Value receiver = boxValueIfNeeded(*objVal, ilFn);
        if (mem->optional) emitChainShortCircuit(receiver, ilFn);
        // `o.#m(...)` differs only in where the callee is found.
        if (mem->isPrivate) {
            auto fnVal = lowerPrivateRead(*mem, receiver, ilFn);
            if (!fnVal) return std::nullopt;
            return CalleeAndReceiver{boxValueIfNeeded(*fnVal, ilFn), receiver};
        }
        il::Instruction inst;
        inst.op = il::Op::PropGet;
        inst.type = il::Type::Dynamic;
        inst.result = ilFn.valueCount++;
        inst.operands = {receiver.id};
        inst.keyIndex = getKeyConstantIndex(mem->property);
        inst.icIndex = icSiteCounter_++;
        inst.span = nameSpan(*mem);
        emitInst(ilFn, inst);
        return CalleeAndReceiver{Value{inst.result, il::Type::Dynamic}, receiver};
    }
    if (const auto* idx = ast::exactAs<const ast::IndexAccess*>(&callee)) {
        auto objVal = lowerChainBase(*idx->object, ilFn, onSpine);
        if (!objVal) return std::nullopt;
        const Value receiver = boxValueIfNeeded(*objVal, ilFn);
        if (idx->optional) emitChainShortCircuit(receiver, ilFn);
        auto fnVal = emitIndexRead(*idx, receiver, ilFn);
        if (!fnVal) return std::nullopt;
        return CalleeAndReceiver{boxValueIfNeeded(*fnVal, ilFn), receiver};
    }
    // No receiver: `f()` is a call with no base, so 13.3.6.1 passes `undefined`.
    auto cVal = lowerChainBase(callee, ilFn, onSpine);
    if (!cVal) return std::nullopt;
    const Value fn = boxValueIfNeeded(*cVal, ilFn);
    return CalleeAndReceiver{fn, Value{emitConstUndefined(ilFn), il::Type::Dynamic}};
}

}  // namespace bronze::lower

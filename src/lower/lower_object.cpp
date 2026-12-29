// Object and array literals, property and element access, `new`, and the call
// forms — the expressions that go through the runtime's shapes, prototypes and
// inline caches.

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "ast/ast.h"
#include "lower/lowerer.h"
#include "lower/native_manifest.h"
#include "types/math_builtins.h"

namespace bronze::lower {

namespace {

// `X.p` where `X` is a module-scope object literal whose accessor `p` the
// whole-program proof in types/module_literal.h certified: the key the getter
// would have read, so the site reads that instead of calling the accessor.
//
// A different KEY at the same site, and not a different site. The receiver
// expression is untouched, evaluated once, in the same place, and the read that
// replaces the call is the read the getter's own body performed — so `_q`
// deleted, `_q` turned into an accessor, or `_q` answered off the prototype all
// still answer the way the call would have answered.
//
// Reads only. A write through `X.p` must run the setter, and does: nothing here
// touches the assignment path.
const std::string* devirtualizedKey(const types::InferenceResult* inference,
                                    const ast::Expr& receiver, const std::string& property) {
    if (inference == nullptr) return nullptr;
    const auto* id = ast::exactAs<const ast::Ident*>(&receiver);
    if (id == nullptr) return nullptr;
    return inference->moduleLiterals.backingKey(id->name, property);
}

// The inline slots a literal asks for (create.object's immI32): one per
// property it spells, two per accessor, nothing for a spread or a
// `__proto__:`, capped at the overflow split. 0, the runtime default, for a
// literal that fits it. A repeated key over-counts, which costs a word.
uint32_t literalInlineSlots(const ast::ObjectLit& objLit) {
    uint32_t n = 0;
    for (const auto& prop : objLit.props) {
        if (ast::exactAs<const ast::SpreadElement*>(prop.value.get()) != nullptr) continue;
        if (!prop.computed() && !prop.shorthand && !prop.isMethod && prop.accessor == ast::AccessorKind::None &&
            prop.key == "__proto__") {
            continue;
        }
        n += prop.accessor != ast::AccessorKind::None ? 2u : 1u;
    }
    if (n <= BRONZE_ABI_OBJ_INLINE_SLOTS) return 0;
    return n > BRONZE_ABI_OBJ_OVERFLOW_SLOT ? BRONZE_ABI_OBJ_OVERFLOW_SLOT : n;
}

// The longest array literal made by one `array.literal`; a longer one is
// built element by element.
constexpr size_t kArrayLiteralMax = 64;

// Whether `k` names a property and not an array index (a canonical numeric
// string below 2^32 - 1), whose definition goes to an object's elements.
bool namedKey(const std::string& k) {
    if (k.empty() || k.size() > 10 || (k.size() > 1 && k[0] == '0')) return true;
    uint64_t v = 0;
    for (char c : k) {
        if (c < '0' || c > '9') return true;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    return v >= 4294967295ull;
}

}  // namespace

// The layout `object.literal` makes a literal of spelled data properties
// with: its keys when they are distinct named keys (no index key, which an
// object keeps among its elements, and no `__proto__`, whose own property a
// shape lookup treats like any other but a reader may not expect), each one
// inline. Nullopt sends the literal to `create.object` and its defines.
std::optional<il::Module::ObjectLiteral> Lowerer::literalLayout(const ast::ObjectLit& objLit) {
    il::Module::ObjectLiteral lit;
    for (const auto& prop : objLit.props) {
        if (!namedKey(prop.key) || prop.key == "__proto__") return std::nullopt;
        const uint32_t k = getKeyConstantIndex(prop.key);
        if (std::find(lit.keys.begin(), lit.keys.end(), k) != lit.keys.end()) return std::nullopt;
        lit.keys.push_back(k);
    }
    if (lit.keys.size() > BRONZE_ABI_OBJ_OVERFLOW_SLOT) return std::nullopt;
    lit.inlineSlots = literalInlineSlots(objLit);
    return lit;
}

std::optional<Lowerer::Value> Lowerer::lowerObjectLit(const ast::ObjectLit* objLit,
                                                      il::Function& ilFn) {
    const bool needsHomeEnv = !objLit->homeName.empty();
    if (needsHomeEnv) {
        pushSyntheticEnv({objLit->homeName}, ilFn);
    }
    struct EnvGuard {
        Lowerer* self;
        ~EnvGuard() { if (self) self->exitScope(); }
    } envGuard{needsHomeEnv ? this : nullptr};

    // A literal of nothing but spelled data properties (`{ text: t.text,
    // style: t.style }`) has its values evaluated first, in source order, and
    // is made and filled after the last one. Nothing can tell: no value
    // expression can reach an object that has no name yet. What it buys is
    // the writes standing together, which is what a transition run needs
    // (transition_runs.h): made first, a literal whose values call anything
    // (a getter is enough) was filled one runtime define at a time.
    if (!needsHomeEnv && !objLit->isModuleNamespace && !objLit->props.empty() &&
        std::all_of(objLit->props.begin(), objLit->props.end(), [](const auto& prop) {
            return !prop.coverInitialized && !prop.computed() && prop.accessor == ast::AccessorKind::None &&
                   ast::exactAs<const ast::SpreadElement*>(prop.value.get()) == nullptr &&
                   (prop.shorthand || prop.isMethod || prop.key != "__proto__");
        })) {
        std::vector<il::ValueId> values;
        values.reserve(objLit->props.size());
        for (const auto& prop : objLit->props) {
            std::optional<Value> valOpt;
            if (prop.isMethod) {
                const auto& fn = static_cast<const ast::FunctionExpr&>(*prop.value);
                valOpt = lowerClosure(fn, fn.name, prop.key, fn.params, fn.returnType, fn.body, fn.span, ilFn,
                                      fn.isArrow);
                if (valOpt && lastClosureFnIndex_ < ilModule_.functions.size()) {
                    ilModule_.functions[lastClosureFnIndex_].displayName = "Object." + prop.key;
                    ilModule_.functions[lastClosureFnIndex_].descFlags |= BRONZE_FN_DESC_METHOD;
                }
            } else {
                valOpt = lowerNamedEvaluation(*prop.value, prop.key, ilFn);
            }
            if (!valOpt) return std::nullopt;
            values.push_back(boxValueIfNeeded(*valOpt, ilFn).id);
        }
        const il::ValueId obj = ilFn.valueCount++;
        // Distinct named keys that all fit inline: one `object.literal`,
        // which makes the object with its final shape (il_op.h).
        if (std::optional<il::Module::ObjectLiteral> lit = literalLayout(*objLit)) {
            il::Instruction make;
            make.op = il::Op::ObjectLiteral;
            make.type = il::Type::Dynamic;
            make.result = obj;
            make.operands = values;
            make.immI32 = static_cast<int32_t>(ilModule_.objectLiterals.size());
            ilModule_.objectLiterals.push_back(std::move(*lit));
            emitInst(ilFn, make);
            return Value{obj, il::Type::Dynamic};
        }
        il::Instruction make;
        make.op = il::Op::CreateObject;
        make.type = il::Type::Dynamic;
        make.result = obj;
        make.immI32 = static_cast<int32_t>(literalInlineSlots(*objLit));
        emitInst(ilFn, make);
        for (size_t i = 0; i < values.size(); ++i) {
            il::Instruction setInst;
            setInst.op = il::Op::PropSet;
            setInst.type = il::Type::Void;
            setInst.result = il::kNoValue;
            setInst.operands = {obj, values[i]};
            setInst.keyIndex = getKeyConstantIndex(objLit->props[i].key);
            setInst.icIndex = icSiteCounter_++;
            setInst.immI32 = il::kWriteDefine;  // 13.2.5.5: CreateDataPropertyOrThrow
            emitInst(ilFn, setInst);
        }
        return Value{obj, il::Type::Dynamic};
    }

    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::CreateObject;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.immI32 = static_cast<int32_t>(literalInlineSlots(*objLit));
    emitInst(ilFn, inst);

    if (needsHomeEnv) {
        emitEnvSet(0, 0, Value{res, il::Type::Dynamic}, ilFn);
    }

    // Known here for the reason the initializer below is: a pattern may.
    if (objLit->duplicateProto) {
        diags_.error(objLit->span, "an object literal may set '__proto__' only once (ECMA-262 13.2.5.1)");
        return std::nullopt;
    }
    for (const auto& prop : objLit->props) {
        // `{ x = 1 }` parses only because `{ x = 1 } = o` might follow: it is
        // the cover grammar for an object PATTERN and means nothing on its
        // own (ECMA-262 13.2.5.1). Reaching lowering means no `=` followed.
        if (prop.coverInitialized) {
            diags_.error(prop.value->span,
                         "a shorthand property may not have an initializer outside a "
                         "destructuring pattern");
            return std::nullopt;
        }
        // `{...src }` copies src's own enumerable properties in here, in
        // enumeration order, so a later key overwrites an earlier one exactly
        // as a spelled-out property would.
        if (const auto* spread = ast::exactAs<const ast::SpreadElement*>(prop.value.get())) {
            auto srcOpt = lowerExpr(*spread->argument, ilFn);
            if (!srcOpt) return std::nullopt;
            emitContainerOp(il::Op::ObjectSpread, Value{res, il::Type::Dynamic}, *srcOpt, ilFn);
            continue;
        }

        // `get k() {}` / `set k(v) {}`. ENUMERABLE, unlike a class's: 13.2.5.5
        // defines an object literal's accessor with `enumerable: true`, so it
        // appears in `Object.keys` and its getter runs when the key is read
        // back.
        if (prop.accessor != ast::AccessorKind::None) {
            const auto* fn = ast::exactAs<const ast::FunctionExpr*>(prop.value.get());
            if (!fn) {
                diags_.error(prop.value->span, "internal: an accessor property with no function");
                return std::nullopt;
            }
            if (prop.computed()) {
                auto keyOpt = lowerExpr(*prop.keyExpr, ilFn);
                if (!keyOpt) return std::nullopt;
                auto keyBoxed = boxValueIfNeeded(*keyOpt, ilFn);
                std::optional<std::string> inferredKey;
                if (const auto* strLit = ast::exactAs<const ast::StringLit*>(prop.keyExpr.get())) {
                    inferredKey = (prop.accessor == ast::AccessorKind::Getter ? "get " : "set ") + strLit->value;
                }
                if (!emitAccessorDefComputed(Value{res, il::Type::Dynamic}, keyBoxed,
                                             prop.accessor, *fn, /*enumerable=*/true, ilFn, inferredKey)) {
                    return std::nullopt;
                }
            } else {
                if (!emitAccessorDef(Value{res, il::Type::Dynamic}, prop.key, prop.accessor, *fn,
                                     /*enumerable=*/true, ilFn)) {
                    return std::nullopt;
                }
            }
            continue;
        }

        // `__proto__: v` (B.3.1 / 13.2.5.5 step 6): the one spelling that is not
        // a property. The value is evaluated without NamedEvaluation (step 5
        // sets isProtoSetter, which skips it) and becomes the prototype when
        // it is an object or null. A computed, shorthand or method `__proto__`
        // is an ordinary own property and takes the define below.
        if (!prop.computed() && !prop.shorthand && !prop.isMethod && prop.key == "__proto__") {
            auto protoOpt = lowerExpr(*prop.value, ilFn);
            if (!protoOpt) return std::nullopt;
            emitContainerOp(il::Op::ObjectLitProto, Value{res, il::Type::Dynamic}, *protoOpt, ilFn);
            continue;
        }

        // A computed key is evaluated BEFORE its value, and the properties in
        // source order, so the two lowerings interleave exactly as ECMA-262
        // 13.2.5.5 evaluates them. Getting this backwards is observable the
        // moment either expression has an effect.
        std::optional<Value> keyBoxed;
        if (prop.keyExpr) {
            auto keyOpt = lowerExpr(*prop.keyExpr, ilFn);
            if (!keyOpt) return std::nullopt;
            keyBoxed = boxValueIfNeeded(*keyOpt, ilFn);
            // 13.2.5.5 step 1 is ToPropertyKey of it too, which runs an
            // object's `toString` before the value.
            if (keyOpt->type == il::Type::Dynamic) keyBoxed = emitReferenceKey(Value{res, il::Type::Dynamic}, *keyBoxed, ilFn);
        }

        // 13.2.5.5 PropertyDefinitionEvaluation: an anonymous function value
        // takes the property's name. A name the source WROTE is given here; a
        // computed key is known only to the run, which gives it
        // (runtime/function_naming.h).
        //
        // A shorthand METHOD takes the key too, and needs saying separately:
        // its function already carries a name — the IL symbol the parser
        // synthesized — so NamedEvaluation, which fires only for an anonymous
        // one, would leave `{ m() {} }.m.name` reading "obj.0.m".
        std::optional<Value> valOpt;
        if (prop.computed()) {
            const auto* strLit = ast::exactAs<const ast::StringLit*>(prop.keyExpr.get());
            if (strLit) {
                if (prop.isMethod) {
                    const auto& fn = static_cast<const ast::FunctionExpr&>(*prop.value);
                    valOpt = lowerClosure(fn, fn.name, strLit->value, fn.params, fn.returnType, fn.body,
                                          fn.span, ilFn, fn.isArrow);
                    if (valOpt && lastClosureFnIndex_ < ilModule_.functions.size()) {
                        ilModule_.functions[lastClosureFnIndex_].displayName = "Object." + strLit->value;
                        ilModule_.functions[lastClosureFnIndex_].descFlags |= BRONZE_FN_DESC_METHOD;
                    }
                } else {
                    valOpt = lowerNamedEvaluation(*prop.value, strLit->value, ilFn);
                }
            } else {
                valOpt = lowerExpr(*prop.value, ilFn);
                const auto* fn = ast::exactAs<const ast::FunctionExpr*>(prop.value.get());
                const auto* cls = ast::exactAs<const ast::ClassExpr*>(prop.value.get());
                if (valOpt && (prop.isMethod || (fn && fn->name.empty()) || (cls && cls->name.empty()))) {
                    const Value made = boxValueIfNeeded(*valOpt, ilFn);
                    il::Instruction naming;
                    naming.op = il::Op::GlobalGet;
                    naming.type = il::Type::Dynamic;
                    naming.result = ilFn.valueCount++;
                    naming.keyIndex = getKeyConstantIndex("__bronze_name_function");
                    emitInst(ilFn, naming);
                    const Value none{emitConstUndefined(ilFn), il::Type::Dynamic};
                    emitPrivateCall(Value{naming.result, il::Type::Dynamic}, none, {made.id, keyBoxed->id}, ilFn);
                    valOpt = made;
                }
            }
        } else if (prop.isMethod) {
            const auto& fn = static_cast<const ast::FunctionExpr&>(*prop.value);
            valOpt = lowerClosure(fn, fn.name, prop.key, fn.params, fn.returnType, fn.body,
                                  fn.span, ilFn, fn.isArrow);
            if (valOpt && lastClosureFnIndex_ < ilModule_.functions.size()) {
                ilModule_.functions[lastClosureFnIndex_].displayName = "Object." + prop.key;
                ilModule_.functions[lastClosureFnIndex_].descFlags |= BRONZE_FN_DESC_METHOD;
            }
        } else {
            valOpt = lowerNamedEvaluation(*prop.value, prop.key, ilFn);
        }
        if (!valOpt) return std::nullopt;
        auto valBoxed = boxValueIfNeeded(*valOpt, ilFn);

        // A DEFINITION, not an assignment, on either spelling: 13.2.5.5 is
        // CreateDataPropertyOrThrow on the object just created, so an
        // `Object.prototype` setter or read-only property of the same name is
        // never consulted (il.h kWriteDefine). It is not a reference either,
        // so no strictness enters into it.
        if (keyBoxed) {
            il::Instruction setInst;
            setInst.op = il::Op::ElemSet;
            setInst.type = il::Type::Void;
            setInst.result = il::kNoValue;
            setInst.operands = {res, keyBoxed->id, valBoxed.id};
            setInst.immI32 = il::kWriteDefine;
            emitInst(ilFn, setInst);
        } else {
            uint32_t keyIdx = getKeyConstantIndex(prop.key);
            uint32_t icIdx = icSiteCounter_++;

            il::Instruction setInst;
            setInst.op = il::Op::PropSet;
            setInst.type = il::Type::Void;
            setInst.result = il::kNoValue;
            setInst.operands = {res, valBoxed.id};
            setInst.keyIndex = keyIdx;
            setInst.icIndex = icIdx;
            setInst.immI32 = il::kWriteDefine;
            emitInst(ilFn, setInst);
        }
    }
    // `import * as ns`: the getters are built exactly as any literal's, and the
    // exotic object is made from them here. A second instruction and not a
    // different creation op, because the conversion needs the properties to
    // already be there — a namespace's own-key order is 10.4.6.2's sort over
    // them, so there is nothing to sort until the last one is defined.
    if (objLit->isModuleNamespace) {
        il::ValueId ns = ilFn.valueCount++;
        il::Instruction wrap;
        wrap.op = il::Op::ModuleNamespace;
        wrap.type = il::Type::Dynamic;
        wrap.result = ns;
        wrap.operands = {res};
        emitInst(ilFn, wrap);
        return Value{ns, il::Type::Dynamic};
    }
    return Value{res, il::Type::Dynamic};
}

bool Lowerer::emitAccessorDef(Value target, const std::string& key, ast::AccessorKind kind,
                              const ast::FunctionExpr& fn, bool enumerable, il::Function& ilFn) {
    // 10.2.9's `prefix` argument: an accessor's `name` is "get x" / "set x",
    // which is what distinguishes the two halves of one property in a stack
    // trace and in `Object.getOwnPropertyDescriptor(o, 'x').get.name`.
    const std::string accessorName =
        (kind == ast::AccessorKind::Getter ? "get " : "set ") + key;
    auto fnVal = lowerClosure(fn, fn.name, accessorName, fn.params, fn.returnType, fn.body,
                              fn.span, ilFn);
    if (!fnVal) return false;
    const il::ValueId absent = emitConstUndefined(ilFn);
    const bool isGetter = kind == ast::AccessorKind::Getter;

    il::Instruction inst;
    inst.op = il::Op::AccessorDef;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    // Both halves are operands even though the source wrote one: the runtime
    // needs to know WHICH half this is, and a pair with an `undefined` half
    // is exactly how ECMA-262 6.1.7.1 describes a get-only property.
    inst.operands = {target.id, isGetter ? fnVal->id : absent, isGetter ? absent : fnVal->id};
    inst.keyIndex = getKeyConstantIndex(key);
    inst.immI32 = enumerable ? 1 : 0;
    emitInst(ilFn, inst);
    return true;
}

bool Lowerer::emitAccessorDefComputed(Value target, Value key, ast::AccessorKind kind,
                                      const ast::FunctionExpr& fn, bool enumerable,
                                      il::Function& ilFn,
                                      const std::optional<std::string>& jsName) {
    auto fnVal = lowerClosure(fn, fn.name, jsName, fn.params, fn.returnType, fn.body,
                              fn.span, ilFn);
    if (!fnVal) return false;
    const il::ValueId absent = emitConstUndefined(ilFn);
    const bool isGetter = kind == ast::AccessorKind::Getter;

    il::Instruction inst;
    inst.op = il::Op::AccessorDefComputed;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.operands = {target.id, key.id, isGetter ? fnVal->id : absent,
                     isGetter ? absent : fnVal->id};
    inst.immI32 = enumerable ? 1 : 0;
    emitInst(ilFn, inst);
    return true;
}

// `delete` never READS the property it names — 13.5.1 evaluates its operand
// to a Reference and then asks the object to remove it — so the operand is
// dispatched on here rather than lowered as a value. Lowering it first would
// call a getter the delete is about to remove.
std::optional<Lowerer::Value> Lowerer::lowerDeleteReference(const ast::Unary& del,
                                                            il::Function& ilFn) {
    const ast::Expr& operand = *del.operand;

    if (const auto* mem = ast::exactAs<const ast::MemberAccess*>(&operand)) {
        auto objVal = lowerChainBase(*mem->object, ilFn, /*onSpine=*/true);
        if (!objVal) return std::nullopt;
        auto objBoxed = boxValueIfNeeded(*objVal, ilFn);
        if (mem->optional) emitChainShortCircuit(objBoxed, ilFn);

        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::PropDelete;
        inst.type = il::Type::Bool;
        inst.result = res;
        inst.operands = {objBoxed.id};
        inst.keyIndex = getKeyConstantIndex(mem->property);
        // 13.5.1.2 step 5.b: a delete that answers false is a TypeError in
        // strict code and the boolean `false` in sloppy code.
        inst.immI32 = strictFlag();
        emitInst(ilFn, inst);
        return Value{res, il::Type::Bool};
    }

    if (const auto* idxAccess = ast::exactAs<const ast::IndexAccess*>(&operand)) {
        auto objVal = lowerChainBase(*idxAccess->object, ilFn, /*onSpine=*/true);
        if (!objVal) return std::nullopt;
        auto objBoxed = boxValueIfNeeded(*objVal, ilFn);
        if (idxAccess->optional) emitChainShortCircuit(objBoxed, ilFn);

        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.result = res;
        inst.type = il::Type::Bool;
        inst.immI32 = strictFlag();
        // A literal key folds onto the named form, exactly as the read path
        // folds `o["k"]` onto `o.k` — the same property, so the same op.
        if (const std::optional<uint32_t> literalKey = literalIndexKey(*idxAccess->index)) {
            inst.op = il::Op::PropDelete;
            inst.operands = {objBoxed.id};
            inst.keyIndex = *literalKey;
        } else {
            auto indexVal = lowerExpr(*idxAccess->index, ilFn);
            if (!indexVal) return std::nullopt;
            auto idxBoxed = boxValueIfNeeded(*indexVal, ilFn);
            inst.op = il::Op::ElemDelete;
            inst.operands = {objBoxed.id, idxBoxed.id};
        }
        emitInst(ilFn, inst);
        return Value{res, il::Type::Bool};
    }

    if (const auto* ident = ast::exactAs<const ast::Ident*>(&operand)) {
        // `delete x` names a BINDING, not a property. 13.5.1.1 makes it an
        // early SyntaxError in strict mode. In sloppy code a binding of the
        // program stays and the answer is false; any other name is a property
        // of the global object, removed as one (9.1.1.4.7 DeleteBinding).
        if (strictFlag()) {
            diags_.error(del.span, "`delete " + ident->name +
                                       "` deletes a binding, which is a SyntaxError in strict "
                                       "mode (delete removes a property: write `delete o." +
                                       ident->name + "`)");
            return std::nullopt;
        }
        il::Instruction inst;
        inst.type = il::Type::Bool;
        if (writesGlobalObject(ident->name)) {
            il::Instruction global;
            global.op = il::Op::GlobalGet;
            global.type = il::Type::Dynamic;
            global.result = ilFn.valueCount++;
            global.keyIndex = getKeyConstantIndex("globalThis");
            emitInst(ilFn, global);
            inst.op = il::Op::PropDelete;
            inst.operands = {global.result};
            inst.keyIndex = getKeyConstantIndex(ident->name);
        } else {
            inst.op = il::Op::ConstBool;
        }
        inst.immI32 = 0;
        inst.result = ilFn.valueCount++;
        emitInst(ilFn, inst);
        return Value{inst.result, il::Type::Bool};
    }
    if (ast::exactAs<const ast::SuperMember*>(&operand)) {
        bool isProperty = false;
        const auto ref = lowerPropertyReference(operand, /*again=*/false, isProperty, ilFn);
        if (!ref) return std::nullopt;
        il::Instruction refuse;
        refuse.op = il::Op::Call;
        refuse.type = il::Type::Dynamic;
        refuse.span = del.span;
        refuse.result = ilFn.valueCount++;
        refuse.operands = {ref->base.id};
        refuse.calleeIndex = registerExternalFunction("bronze_delete_super", il::Type::Dynamic, {il::Type::Dynamic});
        emitInst(ilFn, refuse);
        return Value{refuse.result, il::Type::Dynamic};
    }

    // Anything else is not a Reference at all: 13.5.1.2 step 3 evaluates the
    // operand for its effects and answers true. `delete f()` calls `f`.
    if (!lowerExpr(operand, ilFn)) return std::nullopt;
    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::ConstBool;
    inst.type = il::Type::Bool;
    inst.result = res;
    inst.immI32 = 1;
    emitInst(ilFn, inst);
    return Value{res, il::Type::Bool};
}

std::optional<Lowerer::Value> Lowerer::lowerDelete(const ast::Unary& del, il::Function& ilFn) {
    // `delete a?.b` with a nullish `a` is `true`, not `undefined`: the chain
    // short-circuited, so there was no Reference, and 13.5.1.2's step 2 answers
    // true for that. The generic chain join produces `undefined` on its
    // short-circuit edges, so this is the one place that asks for the other
    // value.
    if (ast::containsOptionalLink(*del.operand)) {
        return lowerChainJoin([&] { return lowerDeleteReference(del, ilFn); }, ChainMiss::True,
                              ilFn);
    }
    return lowerDeleteReference(del, ilFn);
}

std::optional<Lowerer::Value> Lowerer::lowerArrayLit(const ast::ArrayLit* arrLit,
                                                     il::Function& ilFn) {
    // A spread makes the length a runtime fact, so the literal is built by
    // appending rather than by writing indices it cannot name.
    if (listHasSpread(arrLit->elements)) return lowerListToArray(arrLit->elements, ilFn);

    // No elision, and short: the elements first, in order, then one
    // `array.literal` that makes the array with them (il_op.h). Nothing can
    // tell the order apart: the array has no name until it is made.
    if (arrLit->elements.size() <= kArrayLiteralMax &&
        std::all_of(arrLit->elements.begin(), arrLit->elements.end(), [](const auto& e) { return e != nullptr; })) {
        std::vector<il::ValueId> values;
        values.reserve(arrLit->elements.size());
        for (const auto& element : arrLit->elements) {
            auto elemOpt = lowerExpr(*element, ilFn);
            if (!elemOpt) return std::nullopt;
            values.push_back(boxValueIfNeeded(*elemOpt, ilFn).id);
        }
        il::Instruction make;
        make.op = il::Op::ArrayLiteral;
        make.type = il::Type::Dynamic;
        make.result = ilFn.valueCount++;
        make.operands = std::move(values);
        emitInst(ilFn, make);
        return Value{make.result, il::Type::Dynamic};
    }

    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::CreateArray;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.immI32 = static_cast<int32_t>(arrLit->elements.size());
    emitInst(ilFn, inst);

    for (size_t i = 0; i < arrLit->elements.size(); ++i) {
        if (!arrLit->elements[i]) continue;  // Hole (elision) in array literal
        auto elemOpt = lowerExpr(*arrLit->elements[i], ilFn);
        if (!elemOpt) return std::nullopt;
        auto elemBoxed = boxValueIfNeeded(*elemOpt, ilFn);

        uint32_t keyIdx = getKeyConstantIndex(std::to_string(i));
        uint32_t icIdx = icSiteCounter_++;

        // An array literal's elements are DEFINED on the fresh array, never
        // assigned (13.2.4.1's CreateDataPropertyOrThrow), so no inherited
        // setter runs for them (il.h kWriteLiteralElement).
        il::Instruction setInst;
        setInst.op = il::Op::PropSet;
        setInst.type = il::Type::Void;
        setInst.result = il::kNoValue;
        setInst.operands = {res, elemBoxed.id};
        setInst.keyIndex = keyIdx;
        setInst.icIndex = icIdx;
        setInst.immI32 = il::kWriteLiteralElement;
        emitInst(ilFn, setInst);
    }
    return Value{res, il::Type::Dynamic};
}

std::optional<Lowerer::Value> Lowerer::lowerNewExpr(const ast::NewExpr* newExpr,
                                                    il::Function& ilFn) {
    if (nativeManifest_) {
        if (auto nativeVal = tryLowerNativeNew(newExpr, ilFn)) {
            return nativeVal;
        }
    }

    // Every callee is an ordinary value: the whole ceremony (prototype,
    // instance shape, receiver, result rule) lives in one runtime helper rather
    // than in codegen. "Is this a constructor" is therefore a check the helper
    // makes on the VALUE, which is what lets the callee be an arbitrary
    // expression at no cost to `new Foo()`: both reach the same `Op::Construct`
    // over one operand, and the only difference is which instructions produced
    // it.
    //
    // Lowered before the arguments, which is the order ECMA-262 13.3.5.1
    // evaluates them in and therefore the order their side effects run.
    auto calleeVal = lowerExpr(*newExpr->callee, ilFn);
    if (!calleeVal) return std::nullopt;

    const bool spreadArgs = argsTakeArrayPath(newExpr->args);
    std::vector<il::ValueId> operands;
    operands.push_back(boxValueIfNeeded(*calleeVal, ilFn).id);
    if (spreadArgs) {
        auto argsArr = lowerListToArray(newExpr->args, ilFn);
        if (!argsArr) return std::nullopt;
        operands.push_back(argsArr->id);
    } else {
        for (const auto& argPtr : newExpr->args) {
            auto argVal = lowerExpr(*argPtr, ilFn);
            if (!argVal) return std::nullopt;
            operands.push_back(boxValueIfNeeded(*argVal, ilFn).id);
        }
    }

    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = spreadArgs ? il::Op::ConstructSpread : il::Op::Construct;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.operands = std::move(operands);
    inst.span = Span{newExpr->span.begin, newExpr->span.begin + 3, newExpr->span.file};
    if (!spreadArgs) {
        if (const auto* ident = ast::exactAs<const ast::Ident*>(newExpr->callee.get())) {
            auto it = functionIndices_.find(ident->name);
            if (it != functionIndices_.end()) {
                inst.directTarget = it->second;
            } else {
                // A class of that name may be lowered later: the name stays
                // on the site for the whole module to answer
                // (direct_method_table.h, resolveConstructs).
                inst.keyIndex = getKeyConstantIndex(ident->name);
                inst.immI32 = il::Instruction::kConstructNamed;
            }
        }
    }
    emitInst(ilFn, inst);
    return Value{res, il::Type::Dynamic};
}

std::optional<Lowerer::Value> Lowerer::lowerMemberAccess(const ast::MemberAccess* mem,
                                                         il::Function& ilFn, bool onSpine) {
    if (nativeManifest_) {
        if (auto nativeProp = tryLowerNativePropertyGet(mem, ilFn, onSpine)) {
            return nativeProp;
        }
    }

    // `arguments.length` where the parameter may hold the count itself.
    if (mem->property == "length" && !mem->isPrivate) {
        if (const std::optional<Value> args = countedArguments(*mem->object, ilFn)) {
            const il::BlockId bList = createBlock(ilFn);
            const il::BlockId bJoin = createBlock(ilFn);
            const il::ValueId res = ilFn.valueCount++;
            ilFn.blocks[bJoin].params.push_back({res, il::Type::Dynamic});
            emitArgumentsIsCountBranch(*args, bJoin, bList, ilFn);
            setCurrentBlock(bList);
            const Value length = emitMemberRead(*mem, *args, ilFn);
            il::Instruction jmp;
            jmp.op = il::Op::Jump;
            jmp.type = il::Type::Void;
            jmp.target = il::BlockTarget{.block = bJoin, .args = {length.id}};
            emitInst(ilFn, jmp);
            setCurrentBlock(bJoin);
            return Value{res, il::Type::Dynamic};
        }
    }

    // `Math.PI`, `Number.EPSILON`: neither the binding (il.h mathPinned) nor
    // the property (21.3.1, 21.1.2) can ever be another.
    if (!mem->isPrivate) {
        const std::optional<double> fixed = isPinnedGlobal(*mem->object, "Math") ? types::mathValueProperty(mem->property)
                                            : isPinnedGlobal(*mem->object, "Number")
                                                ? types::numberValueProperty(mem->property)
                                                : std::nullopt;
        if (fixed) {
            il::Instruction inst;
            inst.op = il::Op::ConstF64;
            inst.type = il::Type::F64;
            inst.result = ilFn.valueCount++;
            inst.immF64 = *fixed;
            emitInst(ilFn, inst);
            return Value{inst.result, il::Type::F64};
        }
    }

    auto objVal = lowerChainBase(*mem->object, ilFn, onSpine);
    if (!objVal) return std::nullopt;
    auto objBoxed = boxValueIfNeeded(*objVal, ilFn);
    if (mem->optional) emitChainShortCircuit(objBoxed, ilFn);
    // `o.#x` reads no property and consults no inline cache: a private element
    // has no shape and no slot (lower_private.cpp).
    if (mem->isPrivate) return lowerPrivateRead(*mem, objBoxed, ilFn);
    return emitMemberRead(*mem, objBoxed, ilFn);
}

// The function's own `arguments` where it may be the count (il.h
// `argumentsIsCount`): the synthetic parameter, unless a declaration shadows
// the name here.
std::optional<Lowerer::Value> Lowerer::countedArguments(const ast::Expr& object, const il::Function& ilFn) const {
    if (!ilFn.argumentsIsCount) return std::nullopt;
    const auto* ident = ast::exactAs<const ast::Ident*>(&object);
    if (ident == nullptr || ident->name != "arguments") return std::nullopt;
    const auto it = activeVarMap_.find("arguments");
    if (it == activeVarMap_.end() || it->second != argumentsBinding_) return std::nullopt;
    return Value{static_cast<il::ValueId>(ilFn.firstSourceParam() - 1), il::Type::Dynamic};
}

// Ends the block on whether `args` is the count: `onCount` is entered with it
// as the one argument, `onList` with none.
void Lowerer::emitArgumentsIsCountBranch(Value args, il::BlockId onCount, il::BlockId onList, il::Function& ilFn) {
    il::Instruction test;
    test.op = il::Op::IsNumber;
    test.type = il::Type::Bool;
    test.result = ilFn.valueCount++;
    test.operands = {args.id};
    emitInst(ilFn, test);
    const il::BlockId bCount = createBlock(ilFn);
    il::Instruction br;
    br.op = il::Op::Branch;
    br.type = il::Type::Void;
    br.operands = {test.result};
    br.target = il::BlockTarget{.block = bCount, .args = {}};
    br.elseTarget = il::BlockTarget{.block = onList, .args = {}};
    emitInst(ilFn, br);
    setCurrentBlock(bCount);
    il::Instruction jmp;
    jmp.op = il::Op::Jump;
    jmp.type = il::Type::Void;
    jmp.target = il::BlockTarget{.block = onCount, .args = {args.id}};
    emitInst(ilFn, jmp);
}

// The list `arguments[i]` reads: the Array the wrapper built, or, when it
// passed the count, an Array of the values the parameters arrived with, cut
// to the count (no more arguments were passed than there are parameters
// then).
Lowerer::Value Lowerer::lazyArgumentsList(Value args, il::Function& ilFn) {
    const il::BlockId bBuild = createBlock(ilFn);
    const il::BlockId bJoin = createBlock(ilFn);
    const il::ValueId list = ilFn.valueCount++;
    ilFn.blocks[bJoin].params.push_back({list, il::Type::Dynamic});
    const il::ValueId count = ilFn.valueCount++;
    ilFn.blocks[bBuild].params.push_back({count, il::Type::Dynamic});
    il::Instruction test;
    test.op = il::Op::IsNumber;
    test.type = il::Type::Bool;
    test.result = ilFn.valueCount++;
    test.operands = {args.id};
    emitInst(ilFn, test);
    il::Instruction br;
    br.op = il::Op::Branch;
    br.type = il::Type::Void;
    br.operands = {test.result};
    br.target = il::BlockTarget{.block = bBuild, .args = {args.id}};
    br.elseTarget = il::BlockTarget{.block = bJoin, .args = {args.id}};
    emitInst(ilFn, br);

    setCurrentBlock(bBuild);
    const size_t first = ilFn.firstSourceParam();
    const size_t n = ilFn.params.size() - first;
    il::Instruction create;
    create.op = il::Op::CreateArray;
    create.type = il::Type::Dynamic;
    create.result = ilFn.valueCount++;
    create.immI32 = static_cast<int32_t>(n);
    emitInst(ilFn, create);
    for (size_t i = 0; i < n; ++i) {
        const Value param = boxValueIfNeeded(Value{static_cast<il::ValueId>(first + i), ilFn.params[first + i].type}, ilFn);
        il::Instruction set;
        set.op = il::Op::PropSet;
        set.type = il::Type::Void;
        set.operands = {create.result, param.id};
        set.keyIndex = getKeyConstantIndex(std::to_string(i));
        set.icIndex = icSiteCounter_++;
        set.immI32 = il::kWriteLiteralElement;
        emitInst(ilFn, set);
    }
    // The list is as long as the count, whatever key reads it.
    il::Instruction setLength;
    setLength.op = il::Op::PropSet;
    setLength.type = il::Type::Void;
    setLength.operands = {create.result, count};
    setLength.keyIndex = getKeyConstantIndex("length");
    setLength.icIndex = icSiteCounter_++;
    emitInst(ilFn, setLength);
    il::Instruction jmp;
    jmp.op = il::Op::Jump;
    jmp.type = il::Type::Void;
    jmp.target = il::BlockTarget{.block = bJoin, .args = {create.result}};
    emitInst(ilFn, jmp);
    setCurrentBlock(bJoin);
    return Value{list, il::Type::Dynamic};
}

Lowerer::Value Lowerer::emitMemberRead(const ast::MemberAccess& memRef, Value objBoxed, il::Function& ilFn) {
    const ast::MemberAccess* mem = &memRef;

    const std::string* forwarded = devirtualizedKey(inference_, *mem->object, mem->property);
    uint32_t keyIdx = getKeyConstantIndex(forwarded != nullptr ? *forwarded : mem->property);
    uint32_t icIdx = icSiteCounter_++;

    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::PropGet;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.operands = {objBoxed.id};
    inst.keyIndex = keyIdx;
    inst.icIndex = icIdx;
    inst.span = nameSpan(*mem);
    emitInst(ilFn, inst);
    return Value{res, il::Type::Dynamic};
}

// `o["k"]` and `o[2]` are property reads whose key is known here, so they fold
// onto the same PropGet — and the same inline cache — that `o.k` uses.
//
// A NUMERIC literal folds only when it is a canonical array index. A property
// key is ToString(Number), and `std::to_string` of an integer is that string
// only for a non-negative integer in the array-index range: `a[1.5]` names the
// property "1.5", so folding it to "1" would read element 1 (`index_keys`).
// Everything else takes the elem path, where the index stays a value and the
// runtime applies the language's own rule to it.
std::optional<uint32_t> Lowerer::literalIndexKey(const ast::Expr& index) {
    if (const auto* strLit = ast::exactAs<const ast::StringLit*>(&index)) {
        return getKeyConstantIndex(strLit->value);
    }
    const auto* numLit = ast::exactAs<const ast::NumberLit*>(&index);
    if (numLit == nullptr) return std::nullopt;
    const double v = numLit->value;
    if (!(v >= 0.0) || v != std::floor(v) || v > 4294967294.0) return std::nullopt;
    return getKeyConstantIndex(std::to_string(static_cast<uint64_t>(v)));
}

std::optional<Lowerer::Value> Lowerer::lowerIndexAccess(const ast::IndexAccess* idxAccess,
                                                        il::Function& ilFn, bool onSpine) {
    // `arguments[i]` where the parameter may hold the count (and is never
    // nullish, so `?.` skips nothing).
    if (const std::optional<Value> args = countedArguments(*idxAccess->object, ilFn)) {
        return emitIndexRead(*idxAccess, lazyArgumentsList(*args, ilFn), ilFn);
    }

    auto objVal = lowerChainBase(*idxAccess->object, ilFn, onSpine);
    if (!objVal) return std::nullopt;
    auto objBoxed = boxValueIfNeeded(*objVal, ilFn);
    // Before the INDEX is evaluated: a skipped chain does not run the
    // expression inside its brackets either.
    if (idxAccess->optional) emitChainShortCircuit(objBoxed, ilFn);

    return emitIndexRead(*idxAccess, objBoxed, ilFn);
}

std::optional<Lowerer::Value> Lowerer::emitIndexRead(const ast::IndexAccess& idxAccess,
                                                    Value objBoxed, il::Function& ilFn) {
    std::optional<uint32_t> literalKey = literalIndexKey(*idxAccess.index);
    // `X["p"]` names the same property `X.p` does, so it takes the same
    // forwarding; a computed index names nothing this pass can read.
    if (const auto* keyLit = ast::exactAs<const ast::StringLit*>(idxAccess.index.get())) {
        if (const std::string* fwd = devirtualizedKey(inference_, *idxAccess.object, keyLit->value)) {
            literalKey = getKeyConstantIndex(*fwd);
        }
    }
    if (!literalKey) {
        // Computed index: a real elem.get on the index value.
        auto indexVal = lowerExpr(*idxAccess.index, ilFn);
        if (!indexVal) return std::nullopt;
        auto idxBoxed = boxValueIfNeeded(*indexVal, ilFn);
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::ElemGet;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.operands = {objBoxed.id, idxBoxed.id};
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }

    uint32_t icIdx = icSiteCounter_++;
    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::PropGet;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.operands = {objBoxed.id};
    inst.keyIndex = *literalKey;
    inst.icIndex = icIdx;
    inst.span = idxAccess.index ? idxAccess.index->span : idxAccess.span;
    emitInst(ilFn, inst);
    return Value{res, il::Type::Dynamic};
}

}  // namespace bronze::lower

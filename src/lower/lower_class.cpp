// Classes, desugared into what prototypes already provide: a constructor
// function, a prototype object holding the methods, and — for `extends` — the
// two prototype links that make inheritance work. A class introduces no runtime
// concept of its own, so there is nothing here that a program could not have
// written by hand with `function` and `.prototype`; what it buys is that bronze
// can now read the source three.js is actually written in.

#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "ast/assigned.h"
#include "ast/ast.h"
#include "ast/clone.h"
#include "ast/queries.h"
#include "lower/lowerer.h"
#include "types/result.h"

namespace bronze::lower {

namespace {

// The own properties a class's instances are predicted to carry. A proven
// layout lists them, its base's prefix included, beside the late fields its
// methods add. An unproven one names no slots, but its own body and its
// bases' still say which names an instance gets (class_layout.h `ownNames`):
// their union up the chain, plus a proven base's whole prediction where the
// chain reaches one. A base the table does not model (a constructor function:
// eventemitter3's EventEmitter under all of pixi) adds the default capacity
// an object of its own gets, so the names after its prefix still fit.
// Depth-bounded against a cyclic `extends`, which the table does not resolve
// but need not trust.
uint32_t predictedInstanceFields(const types::ClassLayoutTable& table, const types::ClassLayout* layout) {
    std::set<std::string> names;
    for (int depth = 0; layout != nullptr && depth <= 32; ++depth) {
        if (layout->layoutProven) {
            return static_cast<uint32_t>(names.size() + layout->fields.size() + layout->lateFields.size());
        }
        names.insert(layout->ownNames.begin(), layout->ownNames.end());
        names.insert(layout->lateFields.begin(), layout->lateFields.end());
        if (layout->superName.empty()) {
            return static_cast<uint32_t>(names.size()) + (layout->superUnknown ? BRONZE_ABI_OBJ_INLINE_SLOTS : 0);
        }
        const types::ClassLayout* base = table.byName(layout->superName);
        if (base == nullptr) return static_cast<uint32_t>(names.size()) + BRONZE_ABI_OBJ_INLINE_SLOTS;
        layout = base;
    }
    return static_cast<uint32_t>(names.size());
}

}  // namespace

// The inline capacity a class's instances are allocated with (bronze_abi.h
// BRONZE_ABI_FN_INLINE_SLOTS_SHIFT): every predicted field inline, up to the
// overflow split; 0, the runtime default, for a class predicted to fit it.
uint32_t Lowerer::classInstanceInlineSlots(const std::string& name, const std::string& superName,
                                           const ast::Expr* superClass,
                                           const std::vector<ast::ClassMethod>& methods) const {
    if (inference_ != nullptr && !name.empty()) {
        if (const types::ClassLayout* layout = inference_->classLayouts.byName(name)) {
            const uint32_t n = predictedInstanceFields(inference_->classLayouts, layout);
            if (n <= BRONZE_ABI_OBJ_INLINE_SLOTS) return 0;
            return std::min<uint32_t>(n + 2u, BRONZE_ABI_OBJ_OVERFLOW_SLOT);
        }
    }
    std::unordered_set<std::string> seen;
    for (const ast::ClassMethod& m : methods) {
        if (m.isStatic) continue;
        if (m.isField) {
            if (!m.computed() && !m.isPrivate() && !m.name.empty()) seen.insert(m.name);
            continue;
        }
        if (m.fn) collectThisPropNames(m.fn->body, seen);
    }
    uint32_t total = static_cast<uint32_t>(seen.size());
    if (superClass != nullptr || !superName.empty()) {
        std::string baseName = superName;
        if (const auto* id = ast::exactAs<const ast::Ident*>(superClass)) {
            baseName = id->name;
        }
        uint32_t baseCount = BRONZE_ABI_OBJ_INLINE_SLOTS;
        if (!baseName.empty()) {
            const types::ClassLayout* base =
                inference_ != nullptr ? inference_->classLayouts.byName(baseName) : nullptr;
            if (base != nullptr) {
                baseCount = predictedInstanceFields(inference_->classLayouts, base);
            } else if (const auto fnIt = functionIndices_.find(baseName);
                       fnIt != functionIndices_.end() && fnIt->second < ilModule_.functions.size()) {
                const uint32_t pred =
                    (ilModule_.functions[fnIt->second].fnFlags >> BRONZE_ABI_FN_INLINE_SLOTS_SHIFT) &
                    BRONZE_ABI_FN_INLINE_SLOTS_MASK;
                if (pred != 0) baseCount = pred;
            }
        }
        total += baseCount;
    }
    if (total <= BRONZE_ABI_OBJ_INLINE_SLOTS) return 0;
    return std::min<uint32_t>(total + 2u, BRONZE_ABI_OBJ_OVERFLOW_SLOT);
}

// Reads `<ctor>.prototype`, the object every instance method is stored on.
Lowerer::Value Lowerer::emitPrototypeOf(Value ctorVal, il::Function& ilFn) {
    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::PropGet;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.operands = {ctorVal.id};
    inst.keyIndex = getKeyConstantIndex("prototype");
    inst.icIndex = icSiteCounter_++;
    emitInst(ilFn, inst);
    return Value{res, il::Type::Dynamic};
}

std::optional<Lowerer::Value> Lowerer::lowerClass(const std::string& name,
                                                  const ast::Expr* superClass,
                                                  const std::string& superName,
                                                  const std::string& homeSuffix,
                                                  const std::vector<ast::ClassMethod>& methods,
                                                  Span span, il::Function& ilFn,
                                                  bool bindsOwnName,
                                                  const std::string& inferredName, const Value* nameKey) {
    // All of a class is strict code (11.2.2), its heritage and computed keys too.
    struct Strict {
        bool& code;
        bool outer = std::exchange(code, true);
        ~Strict() { code = outer; }
    } strict{strictCode_};

    const ast::ClassMethod* ctor = nullptr;
    for (const auto& m : methods) {
        if (m.isConstructor) {
            ctor = &m;
            break;
        }
    }
    if (!ctor) {
        // The parser synthesizes one for a class that does not write it, so
        // reaching here is a drift between the two, not a program error.
        diags_.error(span, "internal: class with no constructor method");
        return std::nullopt;
    }

    const bool hasSuper = superClass != nullptr || !superName.empty();
    // `name` is the BINDING (renamed by the module linker in an imported
    // file); what the class's `name` property and its frames show is the
    // source's spelling of it. An anonymous class expression in a
    // NamedEvaluation position shows the name it was given there (15.7.15
    // step 2 / 8.4.5), without a binding of that name inside the class.
    const std::string shownName = name.empty() ? inferredName : sourceSpelling(name);


    // The private names this class declares, and the record that holds them.
    // Opened BEFORE the heritage is read, which is 15.7.14's order (the class's
    // private environment is created at step 2 and the heritage evaluated at
    // step 5) and also what the constructor needs: its closure is created below
    // and must capture this record.
    const std::vector<PrivateElement> privateElements = collectPrivateElements(methods);
    bool hasStaticBlock = false;
    bool hasStaticInitializer = false;
    for (const auto& m : methods) {
        hasStaticBlock = hasStaticBlock || m.isStaticBlock;
        hasStaticInitializer = hasStaticInitializer || (m.isField && m.isStatic && m.init);
    }
    // A class with neither private names nor a static block needs no record at
    // all, and gets exactly the IL it always had — unless it is a NAMED
    // EXPRESSION, whose name has nowhere else to live: `const K = class C {
    // static make() { return new C(); } }` binds `C` in this record and in no
    // enclosing scope (15.7.15 step 3), so without it the method read an
    // unrelated outer `C`, or the global object.
    //
    // A STATIC FIELD INITIALIZER needs the record for the same reason a static
    // block does: it runs during the definition, at 15.7.14 step 33, when the
    // class binding step 28 initialized is the one in THIS record — the outer
    // binding a declaration makes (`lowerClassDecl`) is not written until the
    // definition has been evaluated. `class C { static inst = new C(); }` read
    // `C` in its dead zone without it.
    //
    // A class with a HOME SUFFIX — a derived one, or one whose body reads
    // `super.x` — needs it for the bindings every `super` reads (ast.h
    // kClassCtorBinding, kClassProtoBinding): the heritage is evaluated once,
    // below, and never again. Unless the class is one the top level defines
    // exactly once, whose pair the module record holds (planModuleEnv): a
    // method reading the module record is still a function of no environment
    // of its own, which is what lets a member call reach it directly.
    const bool hasPrivate = !privateElements.empty() || hasStaticBlock;
    //
    // And a class whose name is ASSIGNED somewhere in the name's reach: what
    // its body reads is the inner binding, which keeps the class and refuses
    // an assignment. Where nothing assigns to it the two bindings hold the
    // same value, and the methods read the outer one.
    const auto bodyAssigns = [&](const ast::ClassMethod& m) {
        return (m.fn && ast::getDeeplyReboundNames(m.fn->body).contains(name)) ||
               (m.init && ast::getDeeplyReboundNames(*m.init).contains(name)) ||
               (m.keyExpr && ast::getDeeplyReboundNames(*m.keyExpr).contains(name));
    };
    const bool nameAssigned = !name.empty() && [&] {
        if (std::any_of(methods.begin(), methods.end(), bodyAssigns)) return true;
        for (size_t i = envScopes_.size(); i-- > 0;) {
            if (!envScopes_[i].slotOf.contains(name)) continue;
            return envScopes_[i].rebindsKnown && envScopes_[i].deeplyAssigned.contains(name);
        }
        return false;
    }();
    // And one its own head mentions, where it has no value yet.
    const auto headNames = [&](const ast::Expr* e) { return e && ast::getReferencedNames(*e).contains(name); };
    const bool nameInHead = !name.empty() && (superName == name || headNames(superClass) || std::any_of(methods.begin(), methods.end(), [&](const ast::ClassMethod& m) {
        return headNames(m.keyExpr.get());
    }));
    const bool bindsName =
        !name.empty() && (hasPrivate || bindsOwnName || hasStaticInitializer || nameAssigned || nameInHead);
    const bool homeInScope = !homeSuffix.empty() && !moduleHomeSuffixes_.contains(homeSuffix);
    // The keys of its computed fields, which its constructor reads.
    std::vector<std::string> fieldKeys;
    for (size_t i = 0; i < methods.size(); ++i) {
        if (std::string slot = fieldKeySlot(methods, i); !slot.empty()) fieldKeys.push_back(std::move(slot));
    }
    const bool fieldsFunction = fieldsAreAFunction(methods, *ctor->fn, hasSuper);
    if (fieldsFunction) fieldKeys.emplace_back(kFieldsSlot);
    const bool hasScope = hasPrivate || homeInScope || bindsName || !fieldKeys.empty();
    if (hasScope && !openClassScope(bindsName ? name : std::string(), homeInScope ? homeSuffix : std::string(),
                                    privateElements, fieldKeys, ilFn)) {
        return std::nullopt;
    }
    // Everything from here on may leave through a `return std::nullopt`, and
    // the record must come off both stacks when it does.
    struct PrivateScopeGuard {
        Lowerer* self;
        bool active;
        ~PrivateScopeGuard() {
            if (!active) return;
            self->privateScopes_.pop_back();
            self->exitScope();
        }
    } privateGuard{this, hasScope};

    // The heritage is READ before the class binding is initialized. 15.7.14
    // evaluates ClassHeritage at step 5 and initializes `classBinding` only at
    // step 17, which is what makes `class C extends C {}` a ReferenceError
    // rather than a class extending itself: inside its own definition the name
    // is still in its dead zone.
    std::optional<Value> baseBoxed;
    if (superClass) {
        // A private name in it is one of a class around this one (15.7.14 sets
        // this class's PrivateEnvironment only after it).
        const auto hidden = hasPrivate ? std::optional(hideOwnPrivateNames(privateElements)) : std::nullopt;
        auto baseVal = lowerExpr(*superClass, ilFn);
        if (hidden) showOwnPrivateNames(*hidden, privateElements);
        if (!baseVal) return std::nullopt;
        baseBoxed = boxValueIfNeeded(*baseVal, ilFn);
    } else if (!superName.empty()) {
        ast::Ident baseIdent;
        baseIdent.name = superName;
        baseIdent.span = span;
        auto baseVal = lowerExpr(baseIdent, ilFn);
        if (!baseVal) return std::nullopt;
        baseBoxed = boxValueIfNeeded(*baseVal, ilFn);
    }

    // The constructor's prologue: brand adds for the private methods and
    // accessors, then every field initializer — public and private alike — in
    // definition order (lower_private.cpp says why the order is observable).
    //
    std::vector<ast::StmtPtr> fieldStmts = buildFieldInitStatements(methods, privateElements, span);
    if (fieldsFunction && !makeFieldsFunction(fieldStmts, span, ilFn)) return std::nullopt;

    // The copy is what lets the field initializers be spliced in without
    // editing the tree the parser built. When there are no field initializers,
    // lower the parsed constructor body directly without cloning.
    std::vector<ast::StmtPtr> ctorBody;
    std::vector<ast::StmtPtr> atSuperFields;
    const bool synthesizedCtorBody = !fieldStmts.empty();
    if (!synthesizedCtorBody) {
        // Use ctor->fn->body directly via ctorBodyRef below.
    } else if (!hasSuper) {
        // Base class: fields run at the start of constructor
        for (auto& fs : fieldStmts) ctorBody.push_back(std::move(fs));
        for (const auto& s : ctor->fn->body) ctorBody.push_back(ast::cloneStmt(*s));
    } else {
        // Derived class: the fields run when super(...) returns. A body that
        // calls it exactly once, as a statement of its own, gets them spliced
        // in after that statement, which is the same thing said once; any
        // other body — the call in an `if` arm, a loop, an expression, an
        // arrow — gets them at the call (`emitFieldsAfterSuper`), because only
        // there is "when it returns" a point in the code.
        const DerivedCtorPlan shape = planDerivedCtor(ctor->fn->params, ctor->fn->body);
        const bool splice = shape.superCalls == 1 && shape.topLevelSuperStatement;
        bool inserted = false;
        for (const auto& s : ctor->fn->body) {
            ctorBody.push_back(ast::cloneStmt(*s));
            if (splice && !inserted) {
                if (const auto* es = ast::exactAs<const ast::ExprStmt*>(s.get())) {
                    if (ast::exactAs<const ast::SuperCall*>(es->expr.get())) {
                        for (auto& fs : fieldStmts) ctorBody.push_back(std::move(fs));
                        inserted = true;
                    }
                }
            }
        }
        if (!inserted) atSuperFields = std::move(fieldStmts);
    }
    const std::vector<ast::StmtPtr>& ctorBodyRef = synthesizedCtorBody ? ctorBody : ctor->fn->body;
    // Cloned/synthesized constructor statements live on the stack and are freed
    // on return; never memoize their transient addresses in QueryCacheScope.
    std::optional<ast::QueryCacheSuspend> suspendQueryCache;
    if (synthesizedCtorBody) suspendQueryCache.emplace();

    // Where the constructor tests its receiver binding, decided over the body
    // as it will be lowered (derived_ctor_plan.h); a base class has none.
    DerivedCtorPlan plan;
    if (hasSuper) plan = planDerivedCtor(ctor->fn->params, ctorBodyRef);

    // The class IS its constructor function, and the binding the declaration
    // introduces holds exactly that value.
    // 15.7.14 step 15: the constructor's `name` is the CLASS's name, not the
    // parser's synthesized `constructor`, and its `length` is the constructor's
    // own parameter list.
    // A derived constructor's receiver is rebindable — `super()` decides it —
    // and the prologue of the closure lowered next is what makes it so.
    pendingDerivedCtor_ = hasSuper;
    pendingSuperState_ = hasSuper && plan.needsState();
    // The plan and the deferred fields are this class's for exactly as long as
    // its constructor is being lowered; a class nested in that constructor
    // installs its own and puts these back.
    const DerivedCtorPlan* outerPlan = derivedPlan_;
    const std::vector<ast::StmtPtr>* outerFields = derivedFieldStmts_;
    derivedPlan_ = hasSuper ? &plan : nullptr;
    derivedFieldStmts_ = atSuperFields.empty() ? nullptr : &atSuperFields;
    auto ctorVal = lowerClosure(*ctor->fn, name, shownName, ctor->fn->params,
                                ctor->fn->returnType, ctorBodyRef, span, ilFn);
    suspendQueryCache.reset();
    derivedPlan_ = outerPlan;
    derivedFieldStmts_ = outerFields;
    pendingDerivedCtor_ = false;
    pendingSuperState_ = false;
    if (!ctorVal) return std::nullopt;
    ilModule_.functions[lastClosureFnIndex_].displayName = shownName.empty() ? "<anonymous>" : shownName;
    ilModule_.functions[lastClosureFnIndex_].descFlags |= BRONZE_FN_DESC_CONSTRUCTOR;
    mergeFnInlineSlots(ilModule_.functions[lastClosureFnIndex_].fnFlags,
                       classInstanceInlineSlots(name, superName, superClass, methods));

    // `extends` REPLACES the prototype object (the prototype lives on the
    // shape), so it has to be linked before a single method is stored. It is
    // also where the heritage is checked (15.7.14 step 8: null, or a
    // constructor whose `prototype` is an object or null).
    if (baseBoxed) {
        il::Instruction inst;
        inst.op = il::Op::ClassExtend;
        inst.type = il::Type::Void;
        inst.result = il::kNoValue;
        inst.operands = {ctorVal->id, baseBoxed->id};
        emitInst(ilFn, inst);
    }
    if (nameKey) emitNameFunction(*ctorVal, *nameKey, ilFn);
    if (!homeSuffix.empty()) {
        // The home bindings, before any element can run. The prototype is
        // the one ClassExtend made, if there is a heritage, and a class's
        // `prototype` is neither writable nor configurable, so the binding
        // never goes stale.
        if (!writeHomeBinding(ast::kClassCtorBinding + homeSuffix, *ctorVal, span, ilFn) ||
            !writeHomeBinding(ast::kClassProtoBinding + homeSuffix, emitPrototypeOf(*ctorVal, ilFn), span, ilFn)) {
            return std::nullopt;
        }
    }

    // A PRIVATE method is not stored on the prototype and a static block is
    // not stored anywhere, so neither makes a class need one read.
    bool needsPrototype = false;
    for (const auto& m : methods) {
        if (!m.isConstructor && !m.isStatic && !m.isField && !m.isStaticBlock && !m.isPrivate()) {
            needsPrototype = true;
        }
    }
    Value protoVal{il::kNoValue, il::Type::Dynamic};
    if (needsPrototype) protoVal = emitPrototypeOf(*ctorVal, ilFn);

    for (size_t at = 0; at < methods.size(); ++at) {
        const ast::ClassMethod& m = methods[at];
        if (const std::string keySlot = fieldKeySlot(methods, at);
            !keySlot.empty() && !storeFieldKey(keySlot, *m.keyExpr, ilFn)) {
            return std::nullopt;
        }
        if (m.isConstructor || m.isField || m.isStaticBlock) continue;
        // A private method or accessor is SHARED — one closure per class
        // evaluation, not one per instance — so it is created here, once, and
        // parked in the class-evaluation record. What each object gets is the
        // brand: an entry in the name's table pointing at this same closure,
        // which is why `a.#m === b.#m` for two instances of one evaluation.
        // It is deliberately NOT on the prototype: a private name is not a
        // property key, and a prototype slot would be reachable.
        if (m.isPrivate()) {
            auto fnVal = lowerClosure(*m.fn, m.fn->name, std::optional<std::string>{m.name},
                                      m.fn->params, m.fn->returnType, m.fn->body, m.fn->span, ilFn);
            if (!fnVal) return std::nullopt;
            if (lastClosureFnIndex_ < ilModule_.functions.size()) {
                ilModule_.functions[lastClosureFnIndex_].displayName =
                    (shownName.empty() ? "<anonymous>" : shownName) + ".#" + m.name;
                ilModule_.functions[lastClosureFnIndex_].descFlags |= BRONZE_FN_DESC_METHOD;
            }
            const std::string slot = m.accessor == ast::AccessorKind::Setter
                                         ? privateSetterFnSlot(m.name)
                                         : privateFnSlot(m.name);
            uint32_t depth = 0;
            uint32_t index = 0;
            if (!findEnclosingEnvVar(slot, depth, index)) {
                diags_.error(m.fn->span, "internal: no environment slot for private member '" +
                                             m.name + "'");
                return std::nullopt;
            }
            emitEnvSet(depth, index, *fnVal, ilFn);
            continue;
        }
        const il::ValueId homeObject = m.isStatic ? ctorVal->id : protoVal.id;

        // A class accessor is NON-enumerable — ECMA-262 15.7.14 defines it
        // exactly as it defines a method, and the two therefore share the rule
        // that keeps them out of `for-in`.
        if (m.accessor != ast::AccessorKind::None) {
            if (m.keyExpr) {
                auto keyOpt = lowerExpr(*m.keyExpr, ilFn);
                if (!keyOpt) return std::nullopt;
                auto keyBoxed = boxValueIfNeeded(*keyOpt, ilFn);
                std::optional<std::string> inferredKey;
                if (const auto* strLit = ast::exactAs<const ast::StringLit*>(m.keyExpr.get())) {
                    inferredKey = (m.accessor == ast::AccessorKind::Getter ? "get " : "set ") + strLit->value;
                }
                if (!emitAccessorDefComputed(Value{homeObject, il::Type::Dynamic}, keyBoxed,
                                             m.accessor, *m.fn, /*enumerable=*/false, ilFn, inferredKey)) {
                    return std::nullopt;
                }
            } else {
                if (!emitAccessorDef(Value{homeObject, il::Type::Dynamic}, m.name, m.accessor, *m.fn,
                                     /*enumerable=*/false, ilFn)) {
                    return std::nullopt;
                }
            }
            continue;
        }

        // A COMPUTED member name is an expression evaluated where the class is
        // defined, and BEFORE the method it names (15.7.14 evaluates the
        // ClassElementName first).
        std::optional<Value> keyBoxed;
        if (m.keyExpr) {
            auto keyOpt = lowerExpr(*m.keyExpr, ilFn);
            if (!keyOpt) return std::nullopt;
            keyBoxed = boxValueIfNeeded(*keyOpt, ilFn);
        }

        std::optional<std::string> inferredMethodName;
        if (m.keyExpr) {
            if (const auto* strLit = ast::exactAs<const ast::StringLit*>(m.keyExpr.get())) {
                inferredMethodName = strLit->value;
            }
        } else {
            inferredMethodName = m.name;
        }

        auto fnVal = lowerClosure(
            *m.fn, m.fn->name,
            inferredMethodName,
            m.fn->params, m.fn->returnType, m.fn->body, m.fn->span, ilFn);
        if (!fnVal) return std::nullopt;
        if (lastClosureFnIndex_ < ilModule_.functions.size()) {
            ilModule_.functions[lastClosureFnIndex_].displayName =
                (shownName.empty() ? "<anonymous>" : shownName) + "." +
                (inferredMethodName.value_or(m.name));
            ilModule_.functions[lastClosureFnIndex_].descFlags |= BRONZE_FN_DESC_METHOD;
        }

        if (keyBoxed) {
            il::Instruction computedInst;
            computedInst.op = il::Op::MethodDefComputed;
            computedInst.type = il::Type::Void;
            computedInst.result = il::kNoValue;
            computedInst.operands = {homeObject, keyBoxed->id, fnVal->id};
            emitInst(ilFn, computedInst);
            continue;
        }

        il::Instruction setInst;
        setInst.op = il::Op::MethodDef;
        setInst.type = il::Type::Void;
        setInst.result = il::kNoValue;
        setInst.operands = {homeObject, fnVal->id};
        setInst.keyIndex = getKeyConstantIndex(m.name);
        emitInst(ilFn, setInst);
    }

    // 15.7.14 step 28: the class binding is initialized once every method is
    // defined and before any static element is evaluated, which is what makes
    // `static { C.#x = 1 }` reach the class by name.
    if (bindsName && !initClassNameBinding(name, *ctorVal, span, ilFn)) {
        return std::nullopt;
    }

    // Static private methods and accessors are carried by the CONSTRUCTOR, and
    // their brand is added before any static initializer runs — 15.7.14 does it
    // at step 32, ahead of the element evaluation below, so a static block may
    // call `X.#m()`.
    if (hasPrivate && !emitStaticPrivateBrands(privateElements, *ctorVal, span, ilFn)) {
        return std::nullopt;
    }

    // Static elements, in DEFINITION order: 15.7.14 step 33 walks the element
    // list once, so a static block and a static field initializer written
    // around it run in the order the source wrote them and not in two passes.
    // Static field initializers evaluate with `this` bound to the constructor
    // (15.7.14 / 15.7.10), while computed keys evaluate in the outer `this`.
    const Value boxedCtor = boxValueIfNeeded(*ctorVal, ilFn);
    if (hasStaticInitializer) {
        pushSyntheticEnv({"this"}, ilFn);
        const size_t thisScopeIdx = envScopes_.size() - 1;
        emitEnvSet(envDepthOf(thisScopeIdx), 0, boxedCtor, ilFn);
    }
    struct StaticThisEnvGuard {
        Lowerer* self;
        bool active;
        ~StaticThisEnvGuard() {
            if (active) self->exitScope();
        }
    } staticThisEnvGuard{this, hasStaticInitializer};

    auto evalStaticFieldInit = [&](const ast::Expr& initExpr,
                                   const std::string& namedAs,
                                   const Value* namedBy = nullptr) -> std::optional<Value> {
        const il::ValueId savedThis = currentThisValue_;
        const bool savedArrow = currentFunctionIsArrow_;
        const bool savedDerived = derivedCtorThis_;
        struct Restore {
            Lowerer* self;
            il::ValueId t;
            bool a;
            bool d;
            ~Restore() {
                self->currentThisValue_ = t;
                self->currentFunctionIsArrow_ = a;
                self->derivedCtorThis_ = d;
            }
        } restore{this, savedThis, savedArrow, savedDerived};
        currentThisValue_ = boxedCtor.id;
        currentFunctionIsArrow_ = false;
        derivedCtorThis_ = false;
        if (namedBy) return lowerEvaluationNamedBy(initExpr, *namedBy, ilFn);
        return namedAs.empty() ? lowerExpr(initExpr, ilFn)
                               : lowerNamedEvaluation(initExpr, namedAs, ilFn);
    };

    for (size_t at = 0; at < methods.size(); ++at) {
        const ast::ClassMethod& m = methods[at];
        // `static { ... }` — a body evaluated once with the constructor as its
        // receiver. It is a closure and a call, because that is exactly what it
        // is: 15.7.11 makes the block a function whose [[HomeObject]] is the
        // class and whose `this` is the constructor.
        if (m.isStaticBlock) {
            auto blockFn = lowerClosure(*m.fn, m.fn->name, std::optional<std::string>{""},
                                        m.fn->params, m.fn->returnType, m.fn->body, m.fn->span,
                                        ilFn);
            if (!blockFn) return std::nullopt;
            emitPrivateCall(boxValueIfNeeded(*blockFn, ilFn), *ctorVal, {}, ilFn);
            continue;
        }
        if (!m.isField || !m.isStatic) continue;
        // A static PRIVATE field: the constructor is the object that carries
        // it, so this is the same definition an instance field makes, against
        // the class itself.
        if (m.isPrivate()) {
            std::optional<Value> initVal =
                m.init ? evalStaticFieldInit(*m.init, m.name)
                       : std::optional<Value>{Value{emitConstUndefined(ilFn), il::Type::Dynamic}};
            if (!initVal) return std::nullopt;
            auto table = emitPrivateSlotRead(privateTableSlot(m.name), span, ilFn);
            if (!table) return std::nullopt;
            il::Instruction addInst;
            addInst.op = il::Op::PrivateAdd;
            addInst.type = il::Type::Void;
            addInst.result = il::kNoValue;
            addInst.operands = {table->id, ctorVal->id, boxValueIfNeeded(*initVal, ilFn).id};
            emitInst(ilFn, addInst);
            continue;
        }
        if (m.keyExpr) {
            const std::string keySlot = fieldKeySlot(methods, at);
            auto keyOpt = keySlot.empty() ? lowerExpr(*m.keyExpr, ilFn)
                                          : emitPrivateSlotRead(keySlot, span, ilFn);
            if (!keyOpt) return std::nullopt;
            auto keyBoxed = boxValueIfNeeded(*keyOpt, ilFn);
            std::optional<Value> initVal;
            if (m.init) {
                initVal = evalStaticFieldInit(*m.init, std::string(), &keyBoxed);
            } else {
                initVal = Value{emitConstUndefined(ilFn), il::Type::Dynamic};
            }
            if (!initVal) return std::nullopt;
            // DefineField on the constructor (7.3.33), not a [[Set]]: a static
            // setter a base class declares is not run for it.
            emitDefineElemWrite(*ctorVal, keyBoxed, *initVal, span, ilFn);
        } else {
            std::optional<Value> initVal;
            if (m.init) {
                initVal = evalStaticFieldInit(*m.init, m.name);
            } else {
                initVal = Value{emitConstUndefined(ilFn), il::Type::Dynamic};
            }
            if (!initVal) return std::nullopt;
            emitDefineWrite(*ctorVal, m.name, *initVal, span, ilFn);
        }
    }

    return ctorVal;
}

bool Lowerer::lowerClassDecl(const ast::ClassDecl* cls, il::Function& ilFn) {
    auto ctorVal = lowerClass(cls->name, cls->superClass.get(), cls->superName, cls->homeSuffix, cls->methods, cls->span, ilFn);
    if (!ctorVal) return false;
    if (!declareVariable(cls->name, il::Type::Dynamic, /*isConst=*/false, /*isLet=*/true,
                         /*isVar=*/false, /*isInitialized=*/true, ctorVal->id, cls->span)) {
        return false;
    }
    VarBinding& bound = varBindings_[activeVarMap_[cls->name]];
    if (bound.inEnv) {
        emitEnvSet(envDepthOf(bound.envScopeIndex), bound.envSlot, *ctorVal, ilFn);
    }
    return true;
}

std::optional<Lowerer::Value> Lowerer::lowerClassExpr(const ast::ClassExpr* cls, il::Function& ilFn,
                                                      const std::string& inferredName, const Value* nameKey) {
    return lowerClass(cls->name, cls->superClass.get(), cls->superName, cls->homeSuffix, cls->methods, cls->span,
                      ilFn, /*bindsOwnName=*/true, inferredName, nameKey);
}

// The object test is spelled with the ops the IL already has — `typeof` is
// "object" and the value is not null, or `typeof` is "function" — rather than
// a new instruction, because an explicit `return` in a derived constructor is
// rare enough that four compares and three branches are the whole cost worth
// paying for it. Every arm returns or throws; nothing joins.
bool Lowerer::emitDerivedCtorReturn(Value val, const ast::ReturnStmt* site, il::Function& ilFn) {
    const auto emitTypeOfIs = [&](il::ValueId typeOfVal, const char* name) {
        il::ValueId str = ilFn.valueCount++;
        il::Instruction box;
        box.op = il::Op::Box;
        box.type = il::Type::Dynamic;
        box.boxType = il::Type::Str;
        box.result = str;
        box.keyIndex = getKeyConstantIndex(name);
        emitInst(ilFn, box);
        il::ValueId eq = ilFn.valueCount++;
        il::Instruction cmp;
        cmp.op = il::Op::StrictEq;
        cmp.type = il::Type::Bool;
        cmp.result = eq;
        cmp.operands = {typeOfVal, str};
        emitInst(ilFn, cmp);
        return eq;
    };
    const auto emitBranch = [&](il::ValueId cond, il::BlockId then, il::BlockId otherwise) {
        il::Instruction br;
        br.op = il::Op::Branch;
        br.type = il::Type::Void;
        br.result = il::kNoValue;
        br.operands = {cond};
        br.target = il::BlockTarget{.block = then, .args = {}};
        br.elseTarget = il::BlockTarget{.block = otherwise, .args = {}};
        emitInst(ilFn, br);
    };
    const auto emitRet = [&](Value v) {
        il::Instruction ret;
        ret.op = il::Op::Ret;
        ret.type = v.type;
        ret.result = il::kNoValue;
        ret.operands = {v.id};
        emitInst(ilFn, ret);
    };

    il::ValueId typeOfVal = ilFn.valueCount++;
    il::Instruction typeOf;
    typeOf.op = il::Op::TypeOf;
    typeOf.type = il::Type::Dynamic;
    typeOf.result = typeOfVal;
    typeOf.operands = {val.id};
    emitInst(ilFn, typeOf);

    const il::BlockId bNullCheck = createBlock(ilFn);
    const il::BlockId bFnCheck = createBlock(ilFn);
    const il::BlockId bValue = createBlock(ilFn);
    const il::BlockId bReceiver = createBlock(ilFn);
    emitBranch(emitTypeOfIs(typeOfVal, "object"), bNullCheck, bFnCheck);

    setCurrentBlock(bNullCheck);
    il::ValueId nullish = ilFn.valueCount++;
    il::Instruction isNullish;
    isNullish.op = il::Op::IsNullish;
    isNullish.type = il::Type::Bool;
    isNullish.result = nullish;
    isNullish.operands = {val.id};
    emitInst(ilFn, isNullish);
    emitBranch(nullish, bReceiver, bValue);

    setCurrentBlock(bFnCheck);
    emitBranch(emitTypeOfIs(typeOfVal, "function"), bValue, bReceiver);

    setCurrentBlock(bValue);
    emitRet(val);

    // Not an object: `undefined` returns the receiver — which has to be bound
    // by now (step 12, GetThisBinding) — and anything else is step 10.c's
    // TypeError.
    setCurrentBlock(bReceiver);
    il::ValueId isUndef = ilFn.valueCount++;
    il::Instruction undefCmp;
    undefCmp.op = il::Op::StrictEq;
    undefCmp.type = il::Type::Bool;
    undefCmp.result = isUndef;
    undefCmp.operands = {val.id, emitConstUndefined(ilFn)};
    emitInst(ilFn, undefCmp);
    const il::BlockId bThis = createBlock(ilFn);
    const il::BlockId bPrimitive = createBlock(ilFn);
    emitBranch(isUndef, bThis, bPrimitive);

    setCurrentBlock(bPrimitive);
    emitRaisingHelper("bronze_derived_return_error", {}, site->span, ilFn);

    setCurrentBlock(bThis);
    if (!emitThisBindingCheck(site, site->span, ilFn)) return false;
    emitRet(boxValueIfNeeded(readBinding(varBindings_[activeVarMap_.at("this")], ilFn), ilFn));
    return true;
}

// The value of one of the bindings a `super` reads (ast.h `homeBinding`): a
// home object, or the constructor that is the active function of `super()`.
std::optional<Lowerer::Value> Lowerer::readHomeBinding(const std::string& binding, Span span,
                                                       il::Function& ilFn) {
    uint32_t depth = 0;
    uint32_t index = 0;
    if (!findEnclosingEnvVar(binding, depth, index)) {
        diags_.error(span, "internal: no environment slot for '" + binding + "'");
        return std::nullopt;
    }
    return emitEnvGet(depth, index, ilFn);
}

bool Lowerer::writeHomeBinding(const std::string& binding, Value val, Span span, il::Function& ilFn) {
    uint32_t depth = 0;
    uint32_t index = 0;
    if (!findEnclosingEnvVar(binding, depth, index)) {
        diags_.error(span, "internal: no environment slot for '" + binding + "'");
        return false;
    }
    emitEnvSet(depth, index, val, ilFn);
    return true;
}

// `super.m` — the lookup starts at the home object's [[Prototype]] (13.3.7.1
// GetSuperBase), which is why it cannot be written as `this.m`: inside an
// override, `this.m` would find the override again and recurse forever. Read
// at the access and not at the class definition, so a program that moves the
// home object's chain (`Object.setPrototypeOf(D.prototype, P)`) moves it too.
std::optional<Lowerer::Value> Lowerer::lowerSuperLookupStart(const ast::SuperMember& sm,
                                                             il::Function& ilFn) {
    auto homeVal = readHomeBinding(sm.homeBinding, sm.span, ilFn);
    if (!homeVal) return std::nullopt;
    const uint32_t protoFnIdx = registerExternalFunction(
        "bronze_get_prototype_of", il::Type::Dynamic, {il::Type::Dynamic});
    il::ValueId protoRes = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::Call;
    inst.type = il::Type::Dynamic;
    inst.result = protoRes;
    inst.operands = {homeVal->id};
    inst.calleeIndex = protoFnIdx;
    emitInst(ilFn, inst);
    return Value{protoRes, il::Type::Dynamic};
}

// The receiver is `this`, not the prototype the lookup starts from (13.3.7.3).
// Indistinguishable from an ordinary read for a method and not at all for an
// accessor, which is why this is no plain `prop.get`.
std::optional<Lowerer::Value> Lowerer::lowerSuperMember(const ast::SuperMember* sm,
                                                        il::Function& ilFn) {
    bool isProperty = false;
    const auto ref = lowerPropertyReference(*sm, /*again=*/false, isProperty, ilFn);
    if (!ref) return std::nullopt;
    return readReference(*ref, ilFn);
}

// `super(...)` — the parent constructor, run on the receiver this
// constructor is already building. Not a `new`: there is one object, and the
// parent is only being given its chance to initialize it.
std::optional<Lowerer::Value> Lowerer::lowerSuperCall(const ast::SuperCall* sc,
                                                      il::Function& ilFn) {
    auto thisVal = lowerThisValue(sc->span, ilFn);
    if (!thisVal) return std::nullopt;

    // The base is the [[Prototype]] the active function has here, before the
    // arguments are evaluated (13.3.7.1 step 3, 13.3.7.2 GetSuperConstructor);
    // the heritage expression is never evaluated again.
    auto activeFn = readHomeBinding(sc->homeBinding, sc->span, ilFn);
    if (!activeFn) return std::nullopt;
    il::Instruction readBase;
    readBase.op = il::Op::SuperBase;
    readBase.type = il::Type::Dynamic;
    readBase.result = ilFn.valueCount++;
    readBase.operands = {boxValueIfNeeded(*activeFn, ilFn).id};
    readBase.span = sc->span;
    const Value baseVal{readBase.result, il::Type::Dynamic};
    emitInst(ilFn, std::move(readBase));

    il::ValueId res = il::kNoValue;
    if (derivedPlan_ != nullptr && derivedPlan_->isChecked(sc)) {
        // A call the plan could not prove the first (lower_derived_ctor.cpp).
        auto called = lowerCheckedSuperCall(*sc, baseVal,
                                            boxValueIfNeeded(*thisVal, ilFn), ilFn);
        if (!called) return std::nullopt;
        res = called->id;
    } else {
        // `super(...args)` is how a DERIVED CLASS WITH NO CONSTRUCTOR forwards,
        // so this path is not an edge case: it is the default one.
        const bool spreadArgs = argsTakeArrayPath(sc->args);
        std::vector<il::ValueId> operands;
        operands.push_back(baseVal.id);
        operands.push_back(boxValueIfNeeded(*thisVal, ilFn).id);
        if (spreadArgs) {
            auto argsArr = lowerListToArray(sc->args, ilFn);
            if (!argsArr) return std::nullopt;
            operands.push_back(argsArr->id);
        } else {
            for (const auto& argPtr : sc->args) {
                auto argVal = lowerExpr(*argPtr, ilFn);
                if (!argVal) return std::nullopt;
                operands.push_back(boxValueIfNeeded(*argVal, ilFn).id);
            }
        }

        res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = spreadArgs ? il::Op::SuperCallSpread : il::Op::SuperCall;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.operands = std::move(operands);
        emitInst(ilFn, inst);
    }

    // 13.3.7.1 step 7, BindThisValue: the call's value is the receiver from
    // here on — the object the base returned, or the one it was given (the
    // runtime already chose between the two). Stored into the derived
    // constructor's `this` binding; from an arrow inside it, into the
    // constructor's record slot the arrow reads `this` from, which is the
    // same binding by another door.
    const Value bound{res, il::Type::Dynamic};
    if (derivedCtorThis_) {
        writeBinding(varBindings_[activeVarMap_.at("this")], bound, ilFn);
    } else if (currentFunctionIsArrow_) {
        uint32_t depth = 0;
        uint32_t index = 0;
        if (currentEnvValue_ != il::kNoValue && findEnclosingEnvVar("this", depth, index)) {
            emitEnvSet(depth, index, bound, ilFn, /*assigning=*/true);
        }
    }
    if (!markSuperCalled(bound, sc->span, ilFn)) return std::nullopt;
    // 13.3.7.1 step 8, where the class desugar left it to the call.
    if (!emitFieldsAfterSuper(ilFn)) return std::nullopt;
    return bound;
}

}  // namespace bronze::lower

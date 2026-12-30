// Class fields: how the statement `buildFieldInitStatements` synthesizes for a
// public instance field is stored, and the store a static field makes on the
// constructor.
//
// A field is DEFINED (7.3.33 DefineField, 7.3.7 CreateDataPropertyOrThrow), not
// assigned. The two agree only where nothing on the receiver's prototype chain
// has the field's name as an accessor or a read-only property — and that chain
// runs through Object.prototype, which any module, any library or a frozen
// realm can have reshaped. So every field is a define (il.h kWriteDefine): the
// site keeps an inline cache of its own, filled only by the definition helper,
// and no inherited setter ever runs for it.

#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

#include "ast/queries.h"
#include "lower/lowerer.h"

namespace bronze::lower {

// `this.k = v` for field `k`: a `prop.set` in define mode with a site of its
// own. No static-slot claim and no accessor site — both describe what an
// ASSIGNMENT finds on the chain, which a definition never asks.
void Lowerer::emitDefineWrite(Value target, const std::string& key, Value value, Span span,
                              il::Function& ilFn) {
    il::Instruction inst;
    inst.op = il::Op::PropSet;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.operands = {boxValueIfNeeded(target, ilFn).id, boxValueIfNeeded(value, ilFn).id};
    inst.keyIndex = getKeyConstantIndex(key);
    inst.icIndex = icSiteCounter_++;
    inst.immI32 = il::kWriteDefine;
    inst.span = span;
    emitInst(ilFn, inst);
}

// The same definition with a key that is a value (`[k] = v`); the runtime runs
// ToPropertyKey on it.
void Lowerer::emitDefineElemWrite(Value target, Value key, Value value, Span span,
                                  il::Function& ilFn) {
    il::Instruction inst;
    inst.op = il::Op::ElemSet;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.operands = {boxValueIfNeeded(target, ilFn).id, boxValueIfNeeded(key, ilFn).id,
                     boxValueIfNeeded(value, ilFn).id};
    inst.immI32 = il::kWriteDefine;
    inst.span = span;
    emitInst(ilFn, inst);
}

// A public field `k = init`: the receiver, then the initializer — which takes
// the field's name if it is an anonymous function (15.7.10 step 1.a's
// NamedEvaluation) — then the definition.
std::optional<Lowerer::Value> Lowerer::lowerFieldDefinition(const ast::MemberAccess& mem,
                                                            const ast::Expr& rhs,
                                                            il::Function& ilFn) {
    auto objVal = lowerExpr(*mem.object, ilFn);
    if (!objVal) return std::nullopt;
    const Value objBoxed = boxValueIfNeeded(*objVal, ilFn);
    auto rhsVal = lowerNamedEvaluation(rhs, mem.property, ilFn);
    if (!rhsVal) return std::nullopt;
    const Value valBoxed = boxValueIfNeeded(*rhsVal, ilFn);
    emitDefineWrite(objBoxed, mem.property, valBoxed, mem.span, ilFn);
    return valBoxed;
}

// A computed public field `[e] = init`. The key expression is evaluated before
// the initializer, as the statement it stands for reads.
std::optional<Lowerer::Value> Lowerer::lowerComputedFieldDefinition(const ast::IndexAccess& idx,
                                                                    const ast::Expr& rhs,
                                                                    il::Function& ilFn) {
    auto objVal = lowerExpr(*idx.object, ilFn);
    if (!objVal) return std::nullopt;
    const Value objBoxed = boxValueIfNeeded(*objVal, ilFn);
    auto keyVal = lowerExpr(*idx.index, ilFn);
    if (!keyVal) return std::nullopt;
    const Value keyBoxed = boxValueIfNeeded(*keyVal, ilFn);
    auto rhsVal = lowerEvaluationNamedBy(rhs, keyBoxed, ilFn);
    if (!rhsVal) return std::nullopt;
    const Value valBoxed = boxValueIfNeeded(*rhsVal, ilFn);
    emitDefineElemWrite(objBoxed, keyBoxed, valBoxed, idx.span, ilFn);
    return valBoxed;
}

// NamedEvaluation (8.4.5) with a name that is a value, a computed key: an
// anonymous function or class is named once it is made.
std::optional<Lowerer::Value> Lowerer::lowerEvaluationNamedBy(const ast::Expr& expr, Value key, il::Function& ilFn) {
    // A class before its static elements, which can ask for the name.
    const auto* cls = ast::exactAs<const ast::ClassExpr*>(&expr);
    if (cls && cls->name.empty()) return lowerClassExpr(cls, ilFn, std::string(), &key);
    auto value = lowerExpr(expr, ilFn);
    const auto* fn = ast::exactAs<const ast::FunctionExpr*>(&expr);
    if (!value || !fn || !fn->name.empty()) return value;
    return emitNameFunction(boxValueIfNeeded(*value, ilFn), key, ilFn);
}

Lowerer::Value Lowerer::emitNameFunction(Value function, Value key, il::Function& ilFn) {
    il::Instruction naming;
    naming.op = il::Op::GlobalGet;
    naming.type = il::Type::Dynamic;
    naming.result = ilFn.valueCount++;
    naming.keyIndex = getKeyConstantIndex("__bronze_name_function");
    emitInst(ilFn, naming);
    const Value none{emitConstUndefined(ilFn), il::Type::Dynamic};
    emitPrivateCall(Value{naming.result, il::Type::Dynamic}, none, {function.id, key.id}, ilFn);
    return function;
}

// --- where the initializers are evaluated ------------------------------------
//
// 15.7.14 makes each initializer a function of the class's scope, and `new`
// (or `super()`) runs them before the constructor's parameters are bound
// (10.2.2 step 6). Most are lowered in the constructor's own body, which is the
// same thing unless a name in one is also a name of the constructor's, or both
// they and the parameters do something that can be told apart. Those are a
// function: made once with the class, in the slot kFieldsSlot of its scope, and
// called where the constructor would have had them.

const char* const Lowerer::kFieldsSlot = "%fields";

namespace {

// Whether evaluating it neither runs code nor asks anything of what is around.
bool isInert(const ast::Expr* e) {
    if (!e) return true;
    if (const auto* list = ast::exactAs<const ast::ArrayLit*>(e)) {
        return std::all_of(list->elements.begin(), list->elements.end(), [](const ast::ExprPtr& x) { return isInert(x.get()); });
    }
    if (const auto* object = ast::exactAs<const ast::ObjectLit*>(e)) {
        return std::all_of(object->props.begin(), object->props.end(), [](const ast::ObjectProp& p) {
            return !p.keyExpr && p.accessor == ast::AccessorKind::None && isInert(p.value.get());
        });
    }
    if (const auto* unary = ast::exactAs<const ast::Unary*>(e)) {
        return unary->op == ast::UnaryOp::Negate && ast::exactAs<const ast::NumberLit*>(unary->operand.get());
    }
    return ast::exactAs<const ast::NumberLit*>(e) || ast::exactAs<const ast::StringLit*>(e) ||
           ast::exactAs<const ast::BoolLit*>(e) || ast::exactAs<const ast::NullLit*>(e) ||
           ast::exactAs<const ast::UndefinedLit*>(e) || ast::exactAs<const ast::FunctionExpr*>(e);
}

}  // namespace

bool Lowerer::fieldsAreAFunction(const std::vector<ast::ClassMethod>& methods, const ast::FunctionExpr& ctor,
                                 bool derived) {
    std::unordered_set<std::string> names;
    bool inert = true;
    for (const ast::ClassMethod& m : methods) {
        if (!m.isField || m.isStatic || !m.init) continue;
        inert = inert && isInert(m.init.get());
        names.merge(ast::getReferencedNames(*m.init));
    }
    if (!derived && !inert) {
        const bool runs = std::any_of(ctor.params.begin(), ctor.params.end(), [](const ast::Param& p) {
            return p.pattern || !isInert(p.defaultValue.get());
        });
        if (runs) return true;
    }
    // A default that reads `this` finds the fields there, whatever they are, and the private methods and accessors.
    const auto isAdded = [](const ast::ClassMethod& m) { return !m.isStatic && (m.isField || m.isPrivate()); };
    if (!derived && std::any_of(methods.begin(), methods.end(), isAdded) && ast::usesThis(ctor.params, std::vector<ast::StmtPtr>{})) {
        return true;
    }
    if (names.empty()) return false;
    if (derived) {
        // A `super()` in a block, or in an arrow, is among that one's names too.
        const DerivedCtorPlan shape = planDerivedCtor(ctor.params, ctor.body);
        if (shape.superCalls != 1 || !shape.topLevelSuperStatement) return true;
    }
    const auto binds = [&](const std::vector<std::string>& bound) {
        return std::any_of(bound.begin(), bound.end(), [&](const std::string& n) { return names.contains(n); });
    };
    for (const ast::Param& p : ctor.params) {
        if (names.contains(p.name) || (p.pattern && binds(ast::patternBoundNames(*p.pattern)))) return true;
    }
    return binds(ast::getScopeDeclarations(ctor.body)) || binds(ast::getHoistedVarDeclarations(ctor.body));
}

// Makes that function of the statements, and leaves the call of it in their
// place: `%fields(this)`, where the argument is the receiver (lowerFieldsCall).
bool Lowerer::makeFieldsFunction(std::vector<ast::StmtPtr>& fields, Span span, il::Function& ilFn) {
    ast::FunctionExpr fn;
    fn.kind = ast::FunctionKind::Method;
    fn.strict = true;
    fn.body = std::move(fields);
    fields.clear();
    // It lives on the stack: nothing of it is remembered by its address.
    const ast::QueryCacheSuspend transient;
    const auto made = lowerClosure(fn, std::string(), std::string(), fn.params, fn.returnType, fn.body, Span{}, ilFn);
    uint32_t depth = 0;
    uint32_t index = 0;
    if (!made || !findEnclosingEnvVar(kFieldsSlot, depth, index)) return false;
    emitEnvSet(depth, index, *made, ilFn);

    auto callee = std::make_unique<ast::Ident>();
    callee->span = span;
    callee->name = kFieldsSlot;
    auto self = std::make_unique<ast::ThisExpr>();
    self->span = span;
    auto call = std::make_unique<ast::Call>();
    call->span = span;
    call->callee = std::move(callee);
    call->args.push_back(std::move(self));
    auto stmt = std::make_unique<ast::ExprStmt>();
    stmt->span = span;
    stmt->expr = std::move(call);
    fields.push_back(std::move(stmt));
    return true;
}

// The call, if `stmt` is one.
const ast::Call* Lowerer::fieldsCallOf(const ast::Stmt& stmt) {
    const auto* es = ast::exactAs<const ast::ExprStmt*>(&stmt);
    const auto* call = es ? ast::exactAs<const ast::Call*>(es->expr.get()) : nullptr;
    const auto* callee = call ? ast::exactAs<const ast::Ident*>(call->callee.get()) : nullptr;
    return callee && callee->name == kFieldsSlot ? call : nullptr;
}

bool Lowerer::lowerFieldsCall(const ast::Call& call, il::Function& ilFn) {
    const auto self = lowerExpr(*call.args[0], ilFn);
    if (!self) return false;
    const auto fields = emitPrivateSlotRead(kFieldsSlot, call.span, ilFn);
    if (!fields) return false;
    emitPrivateCall(*fields, boxValueIfNeeded(*self, ilFn), {}, ilFn);
    return true;
}

}  // namespace bronze::lower

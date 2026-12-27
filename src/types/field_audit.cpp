#include "types/field_audit.h"

#include <algorithm>
#include <cstring>
#include <functional>

#include "ast/ast.h"
#include "types/class_layout.h"
#include "types/literal_scan.h"
#include "types/walk.h"

namespace bronze::types {

namespace {

const char* const kBuiltinNames[] = {
    "__proto__",  "constructor", "length",      "name",       "message",
    "size",       "byteLength",  "byteOffset",  "buffer",     "prototype",
    "flags",      "source",      "lastIndex",   "global",     "sticky",
    "unicode",    "ignoreCase",  "multiline",   "dotAll",     "index",
    "input",      "groups",      "stack",       "cause",      "description",
    "raw",        "arguments",   "caller",      "then",       "valueOf",
    "toString",   "hasOwnProperty",
};

bool freshObjectExpr(const ast::Expr* e) {
    return ast::exactAs<const ast::ObjectLit*>(e) != nullptr ||
           ast::exactAs<const ast::ArrayLit*>(e) != nullptr;
}

bool isMemberOf(const ast::Expr* e, const char* base, std::string& nameOut) {
    const auto* m = ast::exactAs<const ast::MemberAccess*>(e);
    if (m == nullptr) return false;
    const auto* id = ast::exactAs<const ast::Ident*>(m->object.get());
    if (id == nullptr || id->name != base) return false;
    nameOut = m->property;
    return true;
}

const ast::StringLit* asStringLit(const ast::Expr* e) {
    return ast::exactAs<const ast::StringLit*>(e);
}

// Whether the two classes are the same one or one extends the other, decided
// on the preorder intervals `ClassLayout::familyIndex` numbers: a subclass's
// interval is nested inside its base's, so two nodes of the forest overlap
// exactly when one is an ancestor of the other. That is the whole reachability
// question a receiver-scoped refusal has to answer — see `FieldAudit::settle`.
bool familiesMeet(const ClassLayout& a, const ClassLayout& b) {
    return a.familyIndex <= b.familyIndex + b.familySpan &&
           b.familyIndex <= a.familyIndex + a.familySpan;
}

// How a receiver the flow pass could not type is WRITTEN. Reported, never
// decided on — see `residue`.
const char* receiverForm(const ast::Expr* e) {
    if (e == nullptr) return "absent";
    if (ast::exactAs<const ast::ThisExpr*>(e)) return "this";
    if (ast::exactAs<const ast::MemberAccess*>(e)) return "a property read";
    if (ast::exactAs<const ast::IndexAccess*>(e)) return "an element read";
    if (ast::exactAs<const ast::Call*>(e)) return "a call's result";
    if (ast::exactAs<const ast::Ident*>(e)) return "a binding";
    return "another expression";
}

}  // namespace

bool builtinOwnedName(const std::string& name) {
    for (const char* n : kBuiltinNames) {
        if (name == n) return true;
    }
    return !name.empty() && (name[0] == '#' || name[0] == '@');
}

bool couldBeNumericKey(const std::string& name) {
    if (name.empty()) return true;
    if (name == "Infinity" || name == "NaN") return true;
    const char c = name[0];
    return (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '+';
}

bool isProvablyNumericKeyExpr(const ast::Expr* e,
                              const std::function<Type(const ast::Expr*)>& typeOf = nullptr) {
    if (e == nullptr) return false;
    if (ast::exactAs<const ast::NumberLit*>(e)) return true;
    if (typeOf && typeOf(e).is(TypeKind::Number)) return true;
    if (const auto* u = ast::exactAs<const ast::Unary*>(e)) {
        return u->op == ast::UnaryOp::Posate || u->op == ast::UnaryOp::Negate ||
               u->op == ast::UnaryOp::BitNot || u->op == ast::UnaryOp::PreInc ||
               u->op == ast::UnaryOp::PreDec || u->op == ast::UnaryOp::PostInc ||
               u->op == ast::UnaryOp::PostDec || isProvablyNumericKeyExpr(u->operand.get(), typeOf);
    }
    if (ast::exactAs<const ast::Ident*>(e)) {
        return typeOf && typeOf(e).is(TypeKind::Number);
    }
    if (const auto* b = ast::exactAs<const ast::Binary*>(e)) {
        if (b->op == ast::BinaryOp::Sub || b->op == ast::BinaryOp::Mul ||
            b->op == ast::BinaryOp::Div || b->op == ast::BinaryOp::Mod ||
            b->op == ast::BinaryOp::BitAnd || b->op == ast::BinaryOp::BitOr ||
            b->op == ast::BinaryOp::BitXor || b->op == ast::BinaryOp::Shl ||
            b->op == ast::BinaryOp::Shr || b->op == ast::BinaryOp::UShr ||
            b->op == ast::BinaryOp::Exp) {
            return true;
        }
        if (b->op == ast::BinaryOp::Add) {
            return isProvablyNumericKeyExpr(b->lhs.get(), typeOf) &&
                   isProvablyNumericKeyExpr(b->rhs.get(), typeOf);
        }
    }
    if (const auto* c = ast::exactAs<const ast::Call*>(e)) {
        if (const auto* id = ast::exactAs<const ast::Ident*>(c->callee.get())) {
            if (id->name == "parseInt" || id->name == "parseFloat" || id->name == "Number") return true;
        }
    }
    return false;
}

// Whether the FORM of this expression guarantees a Number — asked of a write
// whose value the flow pass could only type `Dynamic`, or never reached at all.
// A `true` here is spent as a SOUNDNESS PROOF: it withdraws the refusal that
// would otherwise make the written name un-clean, the name's field keeps its
// primitive claim, and the read of that field lowers to `unbox.f64 ..., raw` —
// an unchecked reinterpretation of whatever bits the slot holds.
//
// So every clause is a fact about the LANGUAGE, never about the program:
// `a * b` evaluates to a Number whichever bindings a and b are, and that is the
// entire admissible form of argument. `Math.random()` does not qualify, because
// `Math` is an identifier and an identifier is a binding this function cannot
// resolve; where the binding really is the builtin, the flow pass has already
// typed the call `number` and the caller never asks here.
//
// This is stated so flatly because the function used to answer from SPELLINGS —
// a list of identifier names (`x`, `scalar`, `qbw`), one of property names, one
// of method names (`dot`, `lengthSq`), one of function names (`lerp`, `clamp`).
// Those describe three.js's naming conventions and nothing else. A class whose
// `x` is written from a parameter one call site passes a string to kept the
// primitive claim on the strength of the letter, stored the string, and read it
// back as a raw double: `b.set('a', 1, 2); b.sum()` answered `NaN` where the
// language says `a12`.
//
// `+` is deliberately not with the other arithmetic operators: it concatenates
// as soon as either side is a string, so it needs BOTH sides proven where the
// others need neither.
bool isProvablyNumericValExpr(const ast::Expr* e, const std::map<std::string, std::string>& names) {
    if (e == nullptr) return false;
    if (ast::exactAs<const ast::NumberLit*>(e)) return true;
    if (const auto* u = ast::exactAs<const ast::Unary*>(e)) {
        return u->op == ast::UnaryOp::Posate || u->op == ast::UnaryOp::Negate ||
               u->op == ast::UnaryOp::BitNot || u->op == ast::UnaryOp::PreInc ||
               u->op == ast::UnaryOp::PreDec || u->op == ast::UnaryOp::PostInc ||
               u->op == ast::UnaryOp::PostDec;
    }
    if (const auto* t = ast::exactAs<const ast::Ternary*>(e)) {
        return isProvablyNumericValExpr(t->thenExpr.get(), names) &&
               isProvablyNumericValExpr(t->elseExpr.get(), names);
    }
    if (const auto* b = ast::exactAs<const ast::Binary*>(e)) {
        // A plain assignment yields its right-hand side; a compound one yields
        // what its base operator produced, so both reduce to the same question.
        if (b->op == ast::BinaryOp::Assign) return isProvablyNumericValExpr(b->rhs.get(), names);
        const ast::BinaryOp base = ast::compoundAssignBase(b->op);
        if (base == ast::BinaryOp::Add) {
            return isProvablyNumericValExpr(b->lhs.get(), names) &&
                   isProvablyNumericValExpr(b->rhs.get(), names);
        }
        switch (base) {
            case ast::BinaryOp::Sub:
            case ast::BinaryOp::Mul:
            case ast::BinaryOp::Div:
            case ast::BinaryOp::Mod:
            case ast::BinaryOp::BitAnd:
            case ast::BinaryOp::BitOr:
            case ast::BinaryOp::BitXor:
            case ast::BinaryOp::Shl:
            case ast::BinaryOp::Shr:
            case ast::BinaryOp::UShr:
            case ast::BinaryOp::Exp:
                return true;
            default:
                return false;
        }
    }
    return false;
}

class FieldWriteScan final : public Walker {
public:
    FieldWriteScan(FieldAudit& audit, const LiteralNameScan& names)
        : a_(audit), names_(names) {}

    void visit(const ast::Binary& n) override {
        if (ast::isAssignOp(n.op)) {
            assignment(n);
        }
        Walker::visit(n);
    }

    void visit(const ast::Unary& n) override {
        if (n.op == ast::UnaryOp::Delete) {
            if (const auto* m = ast::exactAs<const ast::MemberAccess*>(n.operand.get())) {
                if (!m->isPrivate) a_.refuse(m->property, "deleted");
            } else if (const auto* ix = ast::exactAs<const ast::IndexAccess*>(n.operand.get())) {
                if (asStringLit(ix->index.get()) != nullptr) {
                    a_.refuse(asStringLit(ix->index.get())->value, "deleted");
                } else if (ast::exactAs<const ast::NumberLit*>(ix->index.get()) != nullptr) {
                    a_.noteNumericKeyWrite();
                } else {
                    std::set<std::string> literalSet;
                    if (possibleNames(*ix->index, names_, literalSet)) {
                        for (const auto& name : literalSet) {
                            a_.refuse(name, "deleted");
                        }
                    } else {
                        a_.recordComputedDelete(ix->object.get(), ix->index.get());
                    }
                }
            }
        }
        Walker::visit(n);
    }

    void visit(const ast::DestructuringAssign& n) override {
        refuseTargets(n.pattern.get());
        Walker::visit(n);
    }

    void visit(const ast::Call& n) override {
        objectCall(n);
        Walker::visit(n);
    }

    void visit(const ast::NewExpr& n) override {
        if (const auto* id = ast::exactAs<const ast::Ident*>(n.callee.get())) {
            if (id->name == "Proxy") a_.refuseAll("the program builds a Proxy");
            if (id->name == "Function") a_.refuseAll("the program builds a Function from text");
        }
        Walker::visit(n);
    }

    void visit(const ast::Ident& n) override {
        if (n.name == "eval") a_.refuseAll("the program mentions eval");
    }

    void visit(const ast::ClassDecl& n) override {
        classBody(n.methods, n.superClass != nullptr || !n.superName.empty());
        Walker::visit(n);
    }
    void visit(const ast::ClassExpr& n) override {
        classBody(n.methods, n.superClass != nullptr || !n.superName.empty());
        Walker::visit(n);
    }

private:
    // A field with no initializer writes `undefined`, which no Number claim
    // survives — unless no read can see it before the constructor writes the
    // property (field_audit_fields.cpp). That write is recorded on its own by
    // `assignment`, so a field it covers contributes only its name.
    void classBody(const std::vector<ast::ClassMethod>& methods, bool derived) {
        for (size_t i = 0; i < methods.size(); ++i) {
            const ast::ClassMethod& m = methods[i];
            if (m.name.empty() || m.isPrivate()) continue;
            if (m.isField && !m.isStatic && m.accessor == ast::AccessorKind::None) {
                if (!m.init && !m.computed() && fieldUndefinedUnobserved(methods, i, derived)) {
                    continue;
                }
                a_.record(m.name, m.init.get());
            }
        }
    }

    void refuseTargets(const ast::BindingPattern* pattern) {
        if (pattern == nullptr) return;
        for (const auto& elem : pattern->elements) {
            if (elem.target) {
                if (const auto* m = ast::exactAs<const ast::MemberAccess*>(elem.target.get())) {
                    a_.refuse(m->property, "a destructuring assignment target");
                } else {
                    a_.refuseAll("a computed destructuring assignment target");
                }
            }
            refuseTargets(elem.pattern.get());
        }
    }

    void assignment(const ast::Binary& n) {
        if (const auto* m = ast::exactAs<const ast::MemberAccess*>(n.lhs.get())) {
            if (!m->isPrivate) a_.record(m->property, n.rhs.get());
            return;
        }
        const auto* ix = ast::exactAs<const ast::IndexAccess*>(n.lhs.get());
        if (ix == nullptr) return;
        if (const auto* s = asStringLit(ix->index.get())) {
            a_.record(s->value, n.rhs.get());
            return;
        }
        if (ast::exactAs<const ast::NumberLit*>(ix->index.get()) != nullptr) {
            a_.noteNumericKeyWrite();
            return;
        }
        std::set<std::string> literalSet;
        if (possibleNames(*ix->index, names_, literalSet)) {
            for (const auto& name : literalSet) {
                a_.record(name, n.rhs.get());
            }
            return;
        }
        a_.recordComputed(ix->object.get(), ix->index.get(), n.rhs.get());
    }

    void objectCall(const ast::Call& n) {
        std::string method;
        const bool onObject = isMemberOf(n.callee.get(), "Object", method);
        const bool onReflect = isMemberOf(n.callee.get(), "Reflect", method);
        if (!onObject && !onReflect) {
            std::string ignored;
            if (const auto* m = ast::exactAs<const ast::MemberAccess*>(n.callee.get())) {
                if (m->property == "__defineGetter__" || m->property == "__defineSetter__") {
                    a_.refuseAll("__defineGetter__/__defineSetter__");
                }
            }
            (void)ignored;
            return;
        }
        if (method == "assign" && !n.args.empty()) {
            assignCall(n);
            return;
        }
        if (method == "defineProperty" && n.args.size() >= 3) {
            defineCall(*n.args[1], *n.args[2]);
            return;
        }
        if (method == "defineProperties" && n.args.size() >= 2) {
            const auto* map = ast::exactAs<const ast::ObjectLit*>(n.args[1].get());
            if (map == nullptr) {
                a_.refuseAll("Object.defineProperties from a map that is not a literal");
                return;
            }
            for (const auto& p : map->props) {
                if (p.computed() || p.accessor != ast::AccessorKind::None || !p.value) {
                    a_.refuseAll("Object.defineProperties with a key this pass cannot read");
                    return;
                }
                defineNamed(p.key, *p.value);
            }
            return;
        }
        if (method == "setPrototypeOf" || (onObject && method == "create" && n.args.size() >= 2) ||
            (onReflect && method == "set")) {
            a_.refuseAll("Object." + method);
        }
    }

    void assignCall(const ast::Call& n) {
        if (freshObjectExpr(n.args[0].get())) return;
        for (size_t i = 1; i < n.args.size(); ++i) {
            const auto* lit = ast::exactAs<const ast::ObjectLit*>(n.args[i].get());
            if (lit == nullptr) {
                a_.refuseAll("Object.assign from a source that is not a literal");
                return;
            }
            for (const auto& p : *&lit->props) {
                if (p.computed()) {
                    a_.refuseAll("Object.assign from a literal with a computed key");
                    return;
                }
                if (p.accessor != ast::AccessorKind::None) {
                    a_.refuse(p.key, "copied from a literal accessor");
                    continue;
                }
                a_.record(p.key, p.value.get());
            }
        }
    }

    void defineCall(const ast::Expr& key, const ast::Expr& descriptor) {
        const auto* name = asStringLit(&key);
        if (name == nullptr) {
            std::set<std::string> literalSet;
            if (possibleNames(key, names_, literalSet)) {
                for (const auto& n : literalSet) {
                    defineNamed(n, descriptor);
                }
                return;
            }
            a_.refuseAll("Object.defineProperty under a computed key");
            return;
        }
        defineNamed(name->value, descriptor);
    }

    void defineNamed(const std::string& name, const ast::Expr& descriptor) {
        const auto* lit = ast::exactAs<const ast::ObjectLit*>(&descriptor);
        bool accessor = lit == nullptr;
        const ast::Expr* value = nullptr;
        if (lit != nullptr) {
            for (const auto& p : lit->props) {
                if (p.computed() || p.key == "get" || p.key == "set") accessor = true;
                if (p.key == "value") value = p.value.get();
            }
        }
        if (accessor || value == nullptr) {
            a_.refuse(name, "defined through a descriptor this pass cannot read");
            return;
        }
        a_.record(name, value);
    }

    FieldAudit& a_;
    const LiteralNameScan& names_;
};

void FieldAudit::scan(const ast::Module& module) {
    LiteralNameScan names;
    names.visit(module);
    FieldWriteScan walk(*this, names);
    for (const auto& stmt : module.body) {
        if (stmt) stmt->accept(walk);
    }
    for (const auto& w : writes_) {
        if (w.rhs != nullptr) rhsTypes_.emplace(w.rhs, Type::never());
    }
    for (const auto& c : computed_) {
        rhsTypes_.emplace(c.key, Type::never());
        if (c.value != nullptr) rhsTypes_.emplace(c.value, Type::never());
        if (c.receiver != nullptr) rhsTypes_.emplace(c.receiver, Type::never());
    }
}

void FieldAudit::record(const std::string& name, const ast::Expr* rhs) {
    if (name.empty()) return;
    names_.emplace(name, std::string{});
    if (builtinOwnedName(name)) {
        refuse(name, "a name a builtin owns");
        return;
    }
    writes_.push_back(Write{name, rhs});
    if (rhs == nullptr) refuse(name, "written by a form with no expression to type");
}

void FieldAudit::recordComputed(const ast::Expr* receiver, const ast::Expr* key,
                                const ast::Expr* value) {
    computed_.push_back(Computed{receiver, key, value, /*isDelete=*/false, /*refuted=*/false});
}

void FieldAudit::recordComputedDelete(const ast::Expr* receiver, const ast::Expr* key) {
    computed_.push_back(
        Computed{receiver, key, /*value=*/nullptr, /*isDelete=*/true, /*refuted=*/false});
}

void FieldAudit::observe(const ast::Expr* rhs, Type t) {
    const auto it = rhsTypes_.find(rhs);
    if (it == rhsTypes_.end()) return;
    const Type joined = join(it->second, t);
    if (joined != it->second) {
        it->second = joined;
        ++observeChanges_;
    }
}

void FieldAudit::refuse(const std::string& name, std::string why) {
    if (name.empty()) return;
    auto& slot = names_[name];
    if (slot.empty()) slot = std::move(why);
}

void FieldAudit::refuseAll(std::string why) {
    ++globalRefusals_[std::move(why)];
}

Type FieldAudit::typeOfExpr(const ast::Expr* e) const {
    if (e == nullptr) return Type::dynamic();
    const auto it = rhsTypes_.find(e);
    return it == rhsTypes_.end() ? Type::dynamic() : it->second;
}

// A computed write's refusal, bounded by the class the receiver was proven to
// be. `cls` is a shape class the flow pass WATCHED being made, so the write
// reaches instances of that class and of nothing else; what the refusal has to
// cover is therefore every read site whose base could be one of those
// instances, which is `cls` itself and every class its `extends` family reaches
// in either direction — a base typed as an ancestor holds subclass instances,
// and the layouts nest, so the preorder intervals decide it.
//
// Three shapes have no such bound and get `false`, so the caller refuses the
// program instead:
//
//   - a class whose own layout is unproven. It has no interval, and it may
//     still sit under a proven base whose instances a read does claim on.
//   - a class outside the forest that something EXTENDS, for the same reason
//     read the other way.
//
// A shape class with no `ClassLayout` at all — an object literal's, a
// constructor function's — is scoped to itself and no further: no field read
// can spend a primitive claim through one (`fieldValueCandidate` answers for
// declared classes only), so the refusal reaches exactly the objects the write
// reaches. That is the DICTIONARY case, decided by the receiver's type instead
// of by how the receiver is spelled.
bool FieldAudit::refuseClass(ShapeClassId cls, std::string why) {
    if (cls == kNoShapeClass) return false;
    if (classes_ != nullptr) {
        if (const ClassLayout* cl = classes_->byShapeClass(cls)) {
            if (cl->familyIndex == ClassLayout::kNoFamily && (!cl->layoutProven || cl->extended)) {
                return false;
            }
        }
    }
    auto& slot = classRefusals_[cls];
    if (slot.empty()) slot = std::move(why);
    return true;
}

bool FieldAudit::settle() {
    const size_t before = refusedCount();
    const size_t globalsBefore = globalRefusals_.size();
    const size_t classesBefore = classRefusals_.size();
    const uint32_t computedBefore = computedRefuted_;

    for (auto& c : computed_) {
        if (c.refuted) continue;
        const Type recv = typeOfExpr(c.receiver);
        // A real array or typed array, proven by its TYPE. Whatever key this
        // write carries, the object it lands on is not an instance of any
        // declared class, so no layout's field claim is on the line; the
        // numeric-key flag stands in for the index it may have been.
        if (recv.is(TypeKind::TypedArray) || recv.is(TypeKind::Array)) {
            numericKeyWrite_ = true;
            continue;
        }
        const Type key = typeOfExpr(c.key);
        if (key.is(TypeKind::Number)) {
            numericKeyWrite_ = true;
            continue;
        }
        if (isProvablyNumericKeyExpr(c.key, [this](const ast::Expr* e) { return typeOfExpr(e); })) {
            numericKeyWrite_ = true;
            continue;
        }
        if (key.is(TypeKind::Never)) continue;
        // The RECEIVER's turn to be undecided. `Never` is the bottom of the
        // lattice and only widens, so deciding a site on a round where the
        // receiver has not arrived would refuse the program on the strength of
        // a type that becomes a class on the next round — and both refusals
        // here are sticky, so that round would be the one that counted. The key
        // is typed by now (the check above), which means the flow pass walked
        // this expression, which means a receiver still at `Never` is a value
        // that genuinely never arrives and a write that never runs.
        if (recv.is(TypeKind::Never)) continue;
        if (!c.isDelete) {
            const Type val = typeOfExpr(c.value);
            if (val.is(TypeKind::Number) || val.is(TypeKind::Never) ||
                isProvablyNumericValExpr(c.value, names_)) {
                continue;
            }
        }
        const std::string why = c.isDelete
                                    ? "delete through a computed key"
                                    : "a computed write whose key and value are both unproven";
        // The key could be any name, so what limits the damage is the
        // RECEIVER — and the only receiver that limits anything is one whose
        // object this compilation watched being made. A guessed identity is
        // checked by a shape guard at the sites that read it, and this audit is
        // the backstop those guards rest on, so it may not spend one of them.
        if (recv.is(TypeKind::Object) && !recv.identityOnly() && refuseClass(recv.shapeClass(), why)) {
            c.refuted = true;
            c.reach = Reach::Class;
            ++computedRefuted_;
            if (!c.isDelete) ++computedWriteRefuted_;
            continue;
        }
        c.refuted = true;
        c.reach = Reach::Program;
        ++computedRefuted_;
        if (!c.isDelete) ++computedWriteRefuted_;
        refuseAll(why);
    }

    for (const auto& w : writes_) {
        if (w.rhs == nullptr) continue;
        const auto it = rhsTypes_.find(w.rhs);
        if (it != rhsTypes_.end()) {
            if (it->second.is(TypeKind::Never) || it->second.is(TypeKind::Number)) continue;
            if (it->second.is(TypeKind::Dynamic) && isProvablyNumericValExpr(w.rhs, names_)) continue;
            refuse(w.name, "written as " + it->second.str());
            continue;
        }
        if (isProvablyNumericValExpr(w.rhs, names_)) continue;
        refuse(w.name, "a write the flow pass never reached");
    }

    // A new class-scoped refusal is a change like any other: the round that
    // records one has to be a round that says "changed", or the fixpoint could
    // stop with a claim already spent on a field the refusal covers.
    return refusedCount() != before || globalRefusals_.size() != globalsBefore ||
           classRefusals_.size() != classesBefore || computedRefuted_ != computedBefore;
}

std::vector<FieldAudit::ResidueSite> FieldAudit::residue() const {
    std::map<std::string, std::pair<uint32_t, std::string>> byReason;
    for (const auto& c : computed_) {
        if (!c.refuted) continue;
        std::string reason = c.isDelete
                                 ? "delete through a computed key"
                                 : "a computed write whose key and value are both unproven";
        // The two reaches are two different pieces of work: one costs the
        // classes the write touches, the other costs the program, and a report
        // that adds them together cannot rank them. The program-wide pile is
        // split further by the FORM the receiver is written in — not to decide
        // anything, which is what the deleted spelling lists did, but because
        // each form is a different missing type and the report is what ranks
        // them: `this` outside a class body, an element read (which the flow
        // pass answers `Dynamic` for unconditionally), a call's result.
        if (c.reach == Reach::Class) {
            reason += " (scoped to the receiver's class)";
        } else {
            reason += " (receiver unknown: every name; receiver is ";
            reason += receiverForm(c.receiver);
            reason += ")";
        }
        auto& entry = byReason[reason];
        ++entry.first;
        if (entry.second.empty()) {
            const ast::Expr* site = c.key ? c.key : c.receiver;
            if (site != nullptr) {
                entry.second = "offset " + std::to_string(site->span.begin);
            }
        }
    }
    std::vector<FieldAudit::ResidueSite> out;
    for (const auto& [reason, pair] : byReason) {
        out.push_back(ResidueSite{reason, pair.first, pair.second});
    }
    return out;
}

std::map<std::string, uint32_t> FieldAudit::computedKeyTypes() const {
    std::map<std::string, uint32_t> out;
    for (const auto& c : computed_) {
        if (!c.refuted) continue;
        ++out[typeOfExpr(c.key).str() + (c.isDelete ? " (delete)" : "")];
    }
    return out;
}

std::map<std::string, uint32_t> FieldAudit::computedReceiverTypes() const {
    std::map<std::string, uint32_t> out;
    for (const auto& c : computed_) {
        if (!c.refuted) continue;
        ++out[typeOfExpr(c.receiver).str() + (c.isDelete ? " (delete)" : "")];
    }
    return out;
}

uint32_t FieldAudit::cleanCount() const {
    if (!globalRefusals_.empty()) return 0;
    return locallyCleanCount();
}

uint32_t FieldAudit::locallyCleanCount() const {
    return static_cast<uint32_t>(names_.size() - refusedCount());
}

size_t FieldAudit::refusedCount() const {
    size_t n = 0;
    for (const auto& e : names_) {
        if (!e.second.empty() || (numericKeyWrite_ && couldBeNumericKey(e.first))) ++n;
    }
    return n;
}

bool FieldAudit::numberClean(const std::string& name) const {
    if (!globalRefusals_.empty()) return false;
    if (numericKeyWrite_ && couldBeNumericKey(name)) return false;
    const auto it = names_.find(name);
    if (it == names_.end()) return false;
    return it->second.empty();
}

bool FieldAudit::numberCleanFor(ShapeClassId cls, const std::string& name) const {
    if (!numberClean(name)) return false;
    if (classRefusals_.empty()) return true;
    if (classRefusals_.count(cls) != 0) return false;
    // Every recorded refusal names a class the write was proven to reach. This
    // read reaches an instance of `cls`, so the two meet exactly when one class
    // extends the other; without an interval for either side there is nothing
    // to compare and the answer is the refusing one.
    const ClassLayout* mine = classes_ != nullptr ? classes_->byShapeClass(cls) : nullptr;
    if (mine == nullptr) return true;
    if (mine->familyIndex == ClassLayout::kNoFamily) return false;
    for (const auto& [refused, why] : classRefusals_) {
        const ClassLayout* cl = classes_->byShapeClass(refused);
        // No layout, or a proven layout with no fields: `refuseClass` admitted
        // it only because nothing extends it and no read can claim through it,
        // so it reaches its own shape class and stops — and that case was
        // answered above.
        if (cl == nullptr || cl->familyIndex == ClassLayout::kNoFamily) continue;
        if (familiesMeet(*mine, *cl)) return false;
    }
    return true;
}

bool FieldAudit::objectLitFieldClean(ShapeClassId cls, const std::string& name) const {
    if (!globalRefusals_.empty()) return false;
    if (numericKeyWrite_ && couldBeNumericKey(name)) return false;
    if (builtinOwnedName(name)) return false;
    if (classRefusals_.count(cls) != 0) return false;
    const auto it = names_.find(name);
    return it == names_.end() || it->second.empty();
}

bool FieldAudit::propertyOnlyPlainObjects(
    const std::string& name, const std::set<ShapeClassId>& unclosedObjectLits,
    const std::map<ShapeClassId, std::map<std::string, Type>>& objectLitFields) const {
    if (!globalRefusals_.empty() || (numericKeyWrite_ && couldBeNumericKey(name)) ||
        builtinOwnedName(name) || names_.count(name) == 0 || names_.count("toJSON") != 0) {
        return false;
    }
    if (classes_ != nullptr) {
        for (const auto& [refused, why] : classRefusals_) {
            (void)why;
            if (classes_->byShapeClass(refused) != nullptr) {
                return false;
            }
        }
    }
    for (const auto& c : computed_) {
        if (const auto* m = ast::exactAs<const ast::MemberAccess*>(c.receiver)) {
            if (!m->optional && !m->isPrivate && m->property == name) {
                return false;
            }
        }
    }
    for (const auto& w : writes_) {
        if (w.name != name) continue;
        if (w.rhs == nullptr) return false;
        if (const auto* lit = ast::exactAs<const ast::ObjectLit*>(w.rhs)) {
            if (lit->props.empty()) continue;
        }
        if (const auto* m = ast::exactAs<const ast::MemberAccess*>(w.rhs)) {
            if (!m->optional && !m->isPrivate && m->property == name) continue;
        }
        if (const auto* c = ast::exactAs<const ast::Call*>(w.rhs)) {
            if (!c->optional && c->args.size() == 1) {
                if (const auto* cm = ast::exactAs<const ast::MemberAccess*>(c->callee.get());
                    cm != nullptr && !cm->optional && cm->property == "parse") {
                    if (const auto* cid = ast::exactAs<const ast::Ident*>(cm->object.get());
                        cid != nullptr && cid->name == "JSON") {
                        continue;
                    }
                }
            }
        }
        const Type t = typeOfExpr(w.rhs);
        if (t.is(TypeKind::Never) || t.is(TypeKind::Number) || t.is(TypeKind::String) ||
            t.is(TypeKind::Bool) || t.is(TypeKind::Null) || t.is(TypeKind::Undefined) ||
            t.is(TypeKind::TypedArray)) {
            continue;
        }
        if (t.is(TypeKind::Object) && !t.identityOnly() && t.shapeClass() != kNoShapeClass) {
            if (classes_ != nullptr && classes_->byShapeClass(t.shapeClass()) != nullptr) {
                return false;
            }
            if (unclosedObjectLits.count(t.shapeClass()) != 0) return false;
            if (classRefusals_.count(t.shapeClass()) != 0) return false;
            const auto fIt = objectLitFields.find(t.shapeClass());
            if (fIt != objectLitFields.end()) {
                for (const auto& [fk, fv] : fIt->second) {
                    (void)fk;
                    if (fv.is(TypeKind::Object) || fv.is(TypeKind::Array) ||
                        fv.is(TypeKind::Dynamic)) {
                        return false;
                    }
                }
            }
            continue;
        }
        return false;
    }
    return true;
}

std::string FieldAudit::refusalFor(const std::string& name) const {
    if (!globalRefusals_.empty()) return globalRefusals_.begin()->first;
    const auto it = names_.find(name);
    if (it == names_.end()) return "never written by the program";
    if (!it->second.empty()) return it->second;
    if (numericKeyWrite_ && couldBeNumericKey(name)) return "could be written by a numeric key write";
    return std::string();
}

std::vector<std::pair<std::string, std::string>> FieldAudit::report() const {
    std::vector<std::pair<std::string, std::string>> rows(names_.begin(), names_.end());
    std::sort(rows.begin(), rows.end());
    return rows;
}

}  // namespace bronze::types

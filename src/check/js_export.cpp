#include "check/js_export.h"

#include "check/js_comparison.h"
#include "check/js_loops_back.h"
#include "check/prove_js_il_find.h"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <set>
#include <vector>

namespace bronze::check {

namespace {

struct NotWritten {
    std::string why;
};

// The code units of text as the compiler keeps it: UTF-8, where a surrogate
// without its other half is written like any code point of three bytes.
std::string text(const std::string& s) {
    std::string out = "'";
    const auto unit = [&](uint32_t u) {
        char hex[5];
        std::snprintf(hex, sizeof hex, "%04x", u);
        out += hex;
    };
    for (size_t i = 0; i < s.size();) {
        const auto at = [&](size_t k) { return k < s.size() ? static_cast<uint32_t>(static_cast<unsigned char>(s[k])) : 0u; };
        const uint32_t b = at(i);
        uint32_t c = b;
        size_t n = 1;
        if (b >= 0xF0) {
            c = (b & 7) << 18 | (at(i + 1) & 63) << 12 | (at(i + 2) & 63) << 6 | (at(i + 3) & 63);
            n = 4;
        } else if (b >= 0xE0) {
            c = (b & 15) << 12 | (at(i + 1) & 63) << 6 | (at(i + 2) & 63);
            n = 3;
        } else if (b >= 0xC0) {
            c = (b & 31) << 6 | (at(i + 1) & 63);
            n = 2;
        }
        i += n;
        if (c >= 0x10000) {
            unit(0xD800 + ((c - 0x10000) >> 10));
            unit(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            unit(c);
        }
    }
    return out;
}

std::string bits(double d) { return "#" + std::to_string(std::bit_cast<uint64_t>(d)); }

class Source {
public:
    // `consoleKept`: `console` is what it is at the start, and no name of the program's.
    // `bound`: what any scope of the program binds; `around`: what those around the function do, of what is in it.
    Source(bool consoleKept, const std::set<std::string>& bound, std::set<std::string> around)
        : consoleKept_(consoleKept), bound_(bound), around_(std::move(around)) {}
    std::string function(const js_il_detail::JsFunction& js, bool strict, bool isArrow) {
        if (js.isAsync || js.isGenerator) throw NotWritten{"a generator or an async function"};
        const std::string body = list(*js.body);
        if (usesThis_ && isArrow) throw NotWritten{"the `this` around an arrow"};
        std::string out = std::string(strict ? "(strict " : "(sloppy ") + (usesThis_ ? "this (" : "none (");
        for (const ast::Param& p : *js.params) {
            if (p.pattern || p.defaultValue || p.isRest) throw NotWritten{"a parameter that is more than a name"};
            out += text(p.name) + " ";
        }
        return out + ") " + body + ")";
    }

private:
    std::string list(const std::vector<ast::StmtPtr>& body) {
        std::string out = "(";
        for (const ast::StmtPtr& s : body) {
            if (s) out += statement(*s) + " ";
        }
        return out + ")";
    }
    std::string optional(const ast::ExprPtr& e) { return e ? value(*e) : "none"; }
    std::string label(const std::string& l) { return l.empty() ? "none" : text(l); }

    std::string statement(const ast::Stmt& stmt) {
        if (const auto* s = dynamic_cast<const ast::ExprStmt*>(&stmt)) return s->expr ? "(expr " + value(*s->expr) + ")" : "(block ())";
        if (const auto* v = dynamic_cast<const ast::VarDecl*>(&stmt)) {
            if (v->pattern) throw NotWritten{"a pattern"};
            if (v->isUsing || v->isAwaitUsing) throw NotWritten{"`using`"};
            return std::string(v->isVar ? "(var " : v->isConst ? "(const " : "(let ") + text(v->name) + " " + optional(v->init) + ")";
        }
        if (const auto* b = dynamic_cast<const ast::BlockStmt*>(&stmt)) {
            if (b->isWith) throw NotWritten{"`with`"};
            return "(block " + list(b->stmts) + ")";
        }
        if (const auto* i = dynamic_cast<const ast::IfStmt*>(&stmt)) {
            return "(if " + value(*i->condition) + " " + list(i->thenBody) + " " + list(i->elseBody) + ")";
        }
        if (const auto* w = dynamic_cast<const ast::WhileStmt*>(&stmt)) return "(while " + value(*w->condition) + " " + list(w->body) + ")";
        if (const auto* d = dynamic_cast<const ast::DoWhileStmt*>(&stmt)) return "(do " + list(d->body) + " " + value(*d->condition) + ")";
        if (const auto* f = dynamic_cast<const ast::ForStmt*>(&stmt)) {
            return "(for " + list(f->init) + " " + optional(f->condition) + " " + optional(f->update) + " " + list(f->body) + ")";
        }
        if (const auto* j = dynamic_cast<const ast::BreakStmt*>(&stmt)) return "(break " + label(j->label) + ")";
        if (const auto* c = dynamic_cast<const ast::ContinueStmt*>(&stmt)) return "(continue " + label(c->label) + ")";
        if (const auto* r = dynamic_cast<const ast::ReturnStmt*>(&stmt)) return "(return " + optional(r->value) + ")";
        if (const auto* t = dynamic_cast<const ast::ThrowStmt*>(&stmt)) return "(throw " + value(*t->value) + ")";
        if (const auto* l = dynamic_cast<const ast::LabeledStmt*>(&stmt)) return "(label " + text(l->label) + " " + statement(*l->body) + ")";
        if (const auto* t = dynamic_cast<const ast::TryStmt*>(&stmt)) {
            if (t->catchPattern) throw NotWritten{"a pattern"};
            const std::string caught = t->hasCatch ? "(" + (t->hasCatchParam ? text(t->catchName) : "none") + " " + list(t->catchBody) + ")" : "none";
            return "(try " + list(t->body) + " " + caught + " " + (t->hasFinally ? "(" + list(t->finallyBody) + ")" : "none") + ")";
        }
        if (const auto* s = dynamic_cast<const ast::SwitchStmt*>(&stmt)) {
            std::string out = "(switch " + value(*s->discriminant) + " (";
            for (const ast::SwitchCase& c : s->cases) out += "(" + optional(c.test) + " " + list(c.body) + ") ";
            return out + "))";
        }
        if (dynamic_cast<const ast::DebuggerStmt*>(&stmt)) return "(block ())";
        if (dynamic_cast<const ast::FunctionDecl*>(&stmt)) throw NotWritten{"a function in it"};
        if (dynamic_cast<const ast::ClassDecl*>(&stmt)) throw NotWritten{"a class in it"};
        if (dynamic_cast<const ast::ForOfStmt*>(&stmt)) throw NotWritten{"`for` of"};
        if (dynamic_cast<const ast::ForInStmt*>(&stmt)) throw NotWritten{"`for` in"};
        throw NotWritten{"a statement of another kind"};
    }

    std::string name(const std::string& n) {
        if (n.starts_with('#')) throw NotWritten{"a private name"};
        if (n == "arguments") throw NotWritten{"`arguments`"};
        return text(n);
    }
    std::string values(const std::vector<ast::ExprPtr>& all) {
        std::string out = "(";
        for (const ast::ExprPtr& e : all) {
            if (!e || dynamic_cast<const ast::SpreadElement*>(e.get())) throw NotWritten{"spread arguments"};
            out += value(*e) + " ";
        }
        return out + ")";
    }

    // What a `.`, a `[` or a `(` comes after. Parentheses end a chain with a `?.` in it.
    std::string before(const ast::Expr& e) {
        return e.parenthesized && ast::containsOptionalLink(e) ? "(parenthesized " + value(e) + ")" : value(e);
    }

    std::string object(const ast::ObjectLit& o) {
        if (o.isModuleNamespace || !o.homeName.empty()) throw NotWritten{"an object literal of another kind"};
        std::string out = "(object (";
        for (const ast::ObjectProp& p : o.props) {
            if (p.accessor != ast::AccessorKind::None || p.isMethod) throw NotWritten{"a function in it"};
            if (p.coverInitialized) throw NotWritten{"a pattern"};
            if (const auto* spread = dynamic_cast<const ast::SpreadElement*>(p.value.get())) {
                out += "(spread " + value(*spread->argument) + ") ";
                continue;
            }
            const auto* written = dynamic_cast<const ast::StringLit*>(p.keyExpr.get());
            if (!p.computed() && !p.shorthand && p.key == "__proto__") out += "(proto " + value(*p.value) + ") ";
            else if (!p.computed()) out += "(is " + text(p.key) + " " + value(*p.value) + ") ";
            else if (written) out += "(is " + text(written->value) + " " + value(*p.value) + ") ";
            else out += "(computed " + value(*p.keyExpr) + " " + value(*p.value) + ") ";
        }
        return out + "))";
    }
    std::string array(const ast::ArrayLit& a) {
        bool whole = true, spreads = false;
        for (const ast::ExprPtr& x : a.elements) {
            whole = whole && x;
            spreads = spreads || dynamic_cast<const ast::SpreadElement*>(x.get());
        }
        if (spreads && !whole) throw NotWritten{"an array literal with a spread and a hole"};
        std::string out = "(";
        for (const ast::ExprPtr& x : a.elements) {
            const auto* spread = dynamic_cast<const ast::SpreadElement*>(x.get());
            out += (spread ? "(spread " + value(*spread->argument) + ")" : optional(x)) + " ";
        }
        out += "))";
        if (spreads) return "(array-each " + out;
        if (whole && a.elements.size() <= 64) return "(array " + out;
        return "(array-of " + std::to_string(a.elements.size()) + " " + out;
    }

    std::string value(const ast::Expr& e) {
        if (const auto* n = dynamic_cast<const ast::NumberLit*>(&e)) return bits(n->value);
        if (const auto* s = dynamic_cast<const ast::StringLit*>(&e)) return "(string " + text(s->value) + ")";
        if (const auto* b = dynamic_cast<const ast::BoolLit*>(&e)) return b->value ? "true" : "false";
        if (dynamic_cast<const ast::NullLit*>(&e)) return "null";
        if (dynamic_cast<const ast::UndefinedLit*>(&e)) return "undefined";
        if (const auto* i = dynamic_cast<const ast::BigIntLit*>(&e)) return "(bigint " + text(i->digits) + ")";
        if (const auto* i = dynamic_cast<const ast::Ident*>(&e)) {
            // 19.1.2, 19.1.1: neither can be changed.
            if (i->name == "NaN" && !bound_.contains("NaN")) return bits(std::numeric_limits<double>::quiet_NaN());
            if (i->name == "Infinity" && !bound_.contains("Infinity")) return bits(std::numeric_limits<double>::infinity());
            return "(name " + name(i->name) + ")";
        }
        if (const auto* t = dynamic_cast<const ast::TemplateLit*>(&e)) {
            std::string out = "(template";
            for (size_t i = 0; i < t->quasis.size(); ++i) {
                out += " (string " + text(t->quasis[i]) + ")";
                if (i < t->exprs.size()) out += " " + value(*t->exprs[i]);
            }
            return out + ")";
        }
        if (const auto* u = dynamic_cast<const ast::Unary*>(&e)) {
            const auto* of = dynamic_cast<const ast::Ident*>(u->operand.get());
            if (of && u->op == ast::UnaryOp::TypeOf && around_.contains(of->name)) return "(typeof-bound " + name(of->name) + ")";
            return "(unary " + std::string(ast::unaryOpName(u->op)) + " " + value(*u->operand) + ")";
        }
        if (const auto* b = dynamic_cast<const ast::Binary*>(&e)) {
            if (ast::isAssignOp(b->op) && dynamic_cast<const ast::FunctionExpr*>(b->rhs.get())) throw NotWritten{"a function in it"};
            return "(binary " + std::string(ast::binaryOpName(b->op)) + " " + value(*b->lhs) + " " + value(*b->rhs) + ")";
        }
        if (const auto* t = dynamic_cast<const ast::Ternary*>(&e)) {
            return "(cond " + value(*t->condition) + " " + value(*t->thenExpr) + " " + value(*t->elseExpr) + ")";
        }
        if (const auto* m = dynamic_cast<const ast::MemberAccess*>(&e)) {
            if (m->isPrivate || m->isPrivateDefine || m->isFieldDefine) throw NotWritten{"a private name"};
            return (m->optional ? "(maybe-member " : "(member ") + before(*m->object) + " " + text(m->property) + ")";
        }
        if (const auto* m = dynamic_cast<const ast::IndexAccess*>(&e)) {
            if (m->isFieldDefine) throw NotWritten{"a field"};
            return (m->optional ? "(maybe-index " : "(index ") + before(*m->object) + " " + value(*m->index) + ")";
        }
        if (const auto* c = dynamic_cast<const ast::Call*>(&e)) {
            if (c->evalSite || c->isObjectRest) throw NotWritten{"a call of another kind"};
            if (const auto* m = dynamic_cast<const ast::MemberAccess*>(c->callee.get()); m && !m->optional && !m->isPrivate && consoleKept_) {
                const auto* of = dynamic_cast<const ast::Ident*>(m->object.get());
                const auto to = of && of->name == "console" ? ast::consoleStreamOf("console." + m->property) : ast::ConsoleStream::None;
                if (to != ast::ConsoleStream::None && c->optional) throw NotWritten{"an optional call of the console's"};
                if (to != ast::ConsoleStream::None) return (to == ast::ConsoleStream::Err ? "(printerr " : "(print ") + values(c->args) + ")";
            }
            return (c->optional ? "(maybe-call " : "(call ") + before(*c->callee) + " " + values(c->args) + ")";
        }
        if (const auto* n = dynamic_cast<const ast::NewExpr*>(&e)) return "(new " + value(*n->callee) + " " + values(n->args) + ")";
        if (dynamic_cast<const ast::ThisExpr*>(&e)) {
            usesThis_ = true;
            return "this";
        }
        if (const auto* r = dynamic_cast<const ast::RegExpLit*>(&e)) return "(regexp " + text(r->pattern) + " " + text(r->flags) + ")";
        if (dynamic_cast<const ast::FunctionExpr*>(&e)) throw NotWritten{"a function in it"};
        if (dynamic_cast<const ast::ClassExpr*>(&e)) throw NotWritten{"a class in it"};
        if (const auto* o = dynamic_cast<const ast::ObjectLit*>(&e)) return object(*o);
        if (const auto* a = dynamic_cast<const ast::ArrayLit*>(&e)) return array(*a);
        if (dynamic_cast<const ast::DestructuringAssign*>(&e)) throw NotWritten{"a pattern"};
        throw NotWritten{"an expression of another kind"};
    }

    bool consoleKept_;
    const std::set<std::string>& bound_;
    const std::set<std::string> around_;
    bool usesThis_ = false;
};

std::string target(const il::BlockTarget& t) {
    std::string out = "(" + std::to_string(t.block);
    for (il::ValueId v : t.args) out += " " + std::to_string(v);
    return out + ")";
}

// (<op> <type> <type boxed> <result> #<number> <integer> <depth> <slot> <text> (<operands>) <target> <else target>)
// The text of an object literal is `object` and each of its keys after its length.
std::string instruction(const il::Module& module, const il::Instruction& i) {
    std::string op = il::opName(i.op);
    std::string says = i.keyIndex < module.keyConstants.size() ? text(module.keyConstants[i.keyIndex]) : "none";
    if (i.op == il::Op::Call) {
        const il::Function& callee = module.functions.at(i.calleeIndex);
        op = callee.isExternal ? "call.external" : "call.direct";
        says = text(callee.name);
    } else if (i.op == il::Op::ObjectLiteral) {
        std::string made = "object";
        for (const uint32_t k : module.objectLiterals.at(static_cast<size_t>(i.immI32)).keys) {
            const std::string& key = module.keyConstants.at(k);
            made += " " + std::to_string(key.size()) + ":" + key;
        }
        says = text(made);
    }
    // Of a function by its name, which it is, and which of its operands are no arguments (1 its scope, 2 its `this`).
    uint32_t depth = i.envDepth, slot = i.envIndex;
    if (op == "call.direct" || i.op == il::Op::FunctionRef) {
        const il::Function& callee = module.functions.at(i.calleeIndex);
        depth = (callee.needsEnv ? 1u : 0u) + (callee.needsThis ? 2u : 0u) + (callee.needsArguments || callee.hasRestParam ? 4u : 0u);
        slot = i.calleeIndex;
    }
    std::string out = "(" + op + " " + il::typeName(i.type) + " " + il::typeName(i.boxType) + " " +
                      (i.result == il::kNoValue ? "none" : std::to_string(i.result)) + " " + bits(i.immF64) + " " +
                      std::to_string(i.immI32) + " " + std::to_string(depth) + " " + std::to_string(slot) + " " + says + " (";
    for (il::ValueId v : i.operands) out += std::to_string(v) + " ";
    out += ")";
    if (i.op == il::Op::Jump) out += " " + target(i.target) + " none";
    else if (i.op == il::Op::Branch) out += " " + target(i.target) + " " + target(i.elseTarget);
    else out += " none none";
    return out + ")";
}

// (<`scope` if its first parameter is that, else `none`> <`this` if the next is that, else `none`> <how many parameters> <how many values> (<block> ...)),
// a block (<handler> (<parameters>) (<instruction> ...))
std::string compiled(const il::Module& module, const il::Function& fn) {
    if (fn.needsArguments) throw NotWritten{"a compiled function given its `arguments`"};
    std::string out = std::string(fn.needsEnv ? "(scope " : "(none ") + (fn.needsThis ? "this " : "none ") + std::to_string(fn.params.size()) + " " + std::to_string(fn.valueCount) + " (";
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        const il::Block& block = fn.blocks[b];
        if (block.id != b) throw NotWritten{"blocks out of order"};
        out += "\n  (" + (block.handler == il::kNoBlock ? std::string("none") : std::to_string(block.handler)) + " (";
        for (const il::BlockParam& p : block.params) out += std::to_string(p.id) + " ";
        out += ") (";
        for (const il::Instruction& i : block.instructions) out += "\n    " + instruction(module, i);
        out += "))";
    }
    return out + "))";
}

// What the function takes for granted of the scopes around it, a line for each
// name: (<name> <`unasked` if it is read without asking whether it has a value>
// <`fixed` if nothing may write it while the function runs> <the number it is taken for, or `none`> (<place> ...)), and a place
// (<`closure` or `module`> <how many records up> <slot>) or (function <which>).
std::string outside(const js_compare::Needs& needs) {
    std::map<std::string, std::string> places;
    for (const auto& [at, name] : needs.places) {
        using js_compare::Place;
        if (at.of == Place::Function) places[name] += "(function " + std::to_string(at.slot) + ")";
        else if (at.of == Place::Closure || at.of == Place::Module) {
            places[name] += std::string(at.of == Place::Closure ? "(closure " : "(module ") + std::to_string(at.up) + " " + std::to_string(at.slot) + ")";
        } else {
            places[name] += "(global)";
        }
    }
    std::string out = "(";
    for (const auto& [name, use] : needs.uses) {
        out += "\n  (" + text(name) + (use.initialized ? " unasked " : " asked ") + (use.fixed ? "fixed " : "moves ") + (use.number ? bits(*use.number) : "none") + " (" + places[name] + "))";
    }
    return out + ")";
}

}  // namespace

std::string exportFunctions(const ast::Module& source, const il::Module& lowered) {
    const std::optional<il::Module> back = withLoopsBack(lowered);
    js_compare::Program program(source, back ? *back : lowered);
    // Every name that some scope of the program binds; the reader sees to it
    // that a function reads none that is not its own.
    const js_compare::SourceFacts facts = js_compare::factsOf(source);
    std::string out = "(bound";
    for (const std::string& n : facts.bound) out += " " + text(n);
    out += ")\n";
    for (uint32_t index = 0; index < lowered.functions.size(); ++index) {
        const il::Function& fn = lowered.functions[index];
        if (fn.isExternal || fn.isCoroutineBody() || fn.isEntryPoint || fn.sourceEnd == 0) continue;
        const std::string called = text(fn.displayName.empty() ? fn.name : fn.displayName);
        try {
            js_il_detail::JsFunction js;
            std::string why;
            if (!js_il_detail::findJsFunction(source, fn, js, why)) {
                throw NotWritten{why.starts_with("class constructor") ? "a class's constructor" : "no one function of the source"};
            }
            const auto* declared = dynamic_cast<const ast::FunctionDecl*>(js.node);
            const auto* made = dynamic_cast<const ast::FunctionExpr*>(js.node);
            if (!declared && !made) throw NotWritten{"no function of the source"};
            const js_compare::Needs& needs = program.of(index).needs;
            std::set<std::string> around;
            for (const auto& [at, name] : needs.places) {
                if (at.of != js_compare::Place::Global && at.of != js_compare::Place::Fixed) around.insert(name);
            }
            const std::string its = Source(facts.consoleKept && !facts.bound.contains("console"), facts.bound, std::move(around))
                                        .function(js, declared ? declared->strict : made->strict, made && made->isArrow);
            out += "(function " + called + "\n " + its + "\n " + compiled(lowered, fn) + "\n " + outside(needs) + ")\n";
        } catch (const NotWritten& n) {
            out += "(skipped " + called + " " + text(n.why) + ")\n";
        }
    }
    return out;
}

}  // namespace bronze::check

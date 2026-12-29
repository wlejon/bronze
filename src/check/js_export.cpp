#include "check/js_export.h"

#include "check/js_facts.h"
#include "check/prove_js_il_find.h"

#include <bit>
#include <cstdint>
#include <cstdio>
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
    explicit Source(bool consoleKept) : consoleKept_(consoleKept) {}
    std::string function(const js_il_detail::JsFunction& js, bool strict) {
        if (js.isAsync || js.isGenerator) throw NotWritten{"a generator or an async function"};
        std::string out = strict ? "(strict (" : "(sloppy (";
        for (const ast::Param& p : *js.params) {
            if (p.pattern || p.defaultValue || p.isRest) throw NotWritten{"a parameter that is more than a name"};
            out += text(p.name) + " ";
        }
        return out + ") " + list(*js.body) + ")";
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

    std::string value(const ast::Expr& e) {
        if (const auto* n = dynamic_cast<const ast::NumberLit*>(&e)) return bits(n->value);
        if (const auto* s = dynamic_cast<const ast::StringLit*>(&e)) return "(string " + text(s->value) + ")";
        if (const auto* b = dynamic_cast<const ast::BoolLit*>(&e)) return b->value ? "true" : "false";
        if (dynamic_cast<const ast::NullLit*>(&e)) return "null";
        if (dynamic_cast<const ast::UndefinedLit*>(&e)) return "undefined";
        if (const auto* i = dynamic_cast<const ast::BigIntLit*>(&e)) return "(bigint " + text(i->digits) + ")";
        if (const auto* i = dynamic_cast<const ast::Ident*>(&e)) return "(name " + name(i->name) + ")";
        if (const auto* t = dynamic_cast<const ast::TemplateLit*>(&e)) {
            std::string out = "(template";
            for (size_t i = 0; i < t->quasis.size(); ++i) {
                out += " (string " + text(t->quasis[i]) + ")";
                if (i < t->exprs.size()) out += " " + value(*t->exprs[i]);
            }
            return out + ")";
        }
        if (const auto* u = dynamic_cast<const ast::Unary*>(&e)) {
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
            if (m->optional) throw NotWritten{"an optional chain"};
            if (m->isPrivate || m->isPrivateDefine || m->isFieldDefine) throw NotWritten{"a private name"};
            return "(member " + value(*m->object) + " " + text(m->property) + ")";
        }
        if (const auto* m = dynamic_cast<const ast::IndexAccess*>(&e)) {
            if (m->optional) throw NotWritten{"an optional chain"};
            if (m->isFieldDefine) throw NotWritten{"a field"};
            return "(index " + value(*m->object) + " " + value(*m->index) + ")";
        }
        if (const auto* c = dynamic_cast<const ast::Call*>(&e)) {
            if (c->optional) throw NotWritten{"an optional chain"};
            if (c->evalSite || c->isObjectRest) throw NotWritten{"a call of another kind"};
            if (const auto* m = dynamic_cast<const ast::MemberAccess*>(c->callee.get()); m && !m->optional && !m->isPrivate && consoleKept_) {
                const auto* of = dynamic_cast<const ast::Ident*>(m->object.get());
                const auto to = of && of->name == "console" ? ast::consoleStreamOf("console." + m->property) : ast::ConsoleStream::None;
                if (to != ast::ConsoleStream::None) return (to == ast::ConsoleStream::Err ? "(printerr " : "(print ") + values(c->args) + ")";
            }
            return "(call " + value(*c->callee) + " " + values(c->args) + ")";
        }
        if (const auto* n = dynamic_cast<const ast::NewExpr*>(&e)) return "(new " + value(*n->callee) + " " + values(n->args) + ")";
        if (dynamic_cast<const ast::ThisExpr*>(&e)) throw NotWritten{"`this`"};
        if (dynamic_cast<const ast::FunctionExpr*>(&e)) throw NotWritten{"a function in it"};
        if (dynamic_cast<const ast::ClassExpr*>(&e)) throw NotWritten{"a class in it"};
        if (dynamic_cast<const ast::ObjectLit*>(&e)) throw NotWritten{"an object literal"};
        if (dynamic_cast<const ast::ArrayLit*>(&e)) throw NotWritten{"an array literal"};
        if (dynamic_cast<const ast::DestructuringAssign*>(&e)) throw NotWritten{"a pattern"};
        throw NotWritten{"an expression of another kind"};
    }

    bool consoleKept_;
};

std::string target(const il::BlockTarget& t) {
    std::string out = "(" + std::to_string(t.block);
    for (il::ValueId v : t.args) out += " " + std::to_string(v);
    return out + ")";
}

// (<op> <type> <type boxed> <result> #<number> <integer> <depth> <slot> <text> (<operands>) <target> <else target>)
std::string instruction(const il::Module& module, const il::Instruction& i) {
    std::string out = "(" + std::string(il::opName(i.op)) + " " + il::typeName(i.type) + " " + il::typeName(i.boxType) + " " +
                      (i.result == il::kNoValue ? "none" : std::to_string(i.result)) + " " + bits(i.immF64) + " " +
                      std::to_string(i.immI32) + " " + std::to_string(i.envDepth) + " " + std::to_string(i.envIndex) + " " +
                      (i.keyIndex < module.keyConstants.size() ? text(module.keyConstants[i.keyIndex]) : "none") + " (";
    for (il::ValueId v : i.operands) out += std::to_string(v) + " ";
    out += ")";
    if (i.op == il::Op::Jump) out += " " + target(i.target) + " none";
    else if (i.op == il::Op::Branch) out += " " + target(i.target) + " " + target(i.elseTarget);
    else out += " none none";
    return out + ")";
}

// (<how many parameters> <how many values> (<block> ...)), a block (<handler> (<parameters>) (<instruction> ...))
std::string compiled(const il::Module& module, const il::Function& fn) {
    if (fn.firstSourceParam() != 0) throw NotWritten{"a compiled function given more than its arguments"};
    std::string out = "(" + std::to_string(fn.params.size()) + " " + std::to_string(fn.valueCount) + " (";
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

}  // namespace

std::string exportFunctions(const ast::Module& source, const il::Module& lowered) {
    // Every name that some scope of the program binds; the reader sees to it
    // that a function reads none that is not its own.
    const js_compare::SourceFacts facts = js_compare::factsOf(source);
    std::string out = "(bound";
    for (const std::string& n : facts.bound) out += " " + text(n);
    out += ")\n";
    for (const il::Function& fn : lowered.functions) {
        if (fn.isExternal || fn.isCoroutineBody() || fn.isEntryPoint || fn.sourceEnd == 0) continue;
        const std::string called = text(fn.displayName.empty() ? fn.name : fn.displayName);
        try {
            js_il_detail::JsFunction js;
            std::string why;
            if (!js_il_detail::findJsFunction(source, fn, js, why)) throw NotWritten{"no one function of the source"};
            const auto* declared = dynamic_cast<const ast::FunctionDecl*>(js.node);
            const auto* made = dynamic_cast<const ast::FunctionExpr*>(js.node);
            if (!declared && !made) throw NotWritten{"no function of the source"};
            const std::string its = Source(facts.consoleKept && !facts.bound.contains("console")).function(js, declared ? declared->strict : made->strict);
            out += "(function " + called + "\n " + its + "\n " + compiled(lowered, fn) + ")\n";
        } catch (const NotWritten& n) {
            out += "(skipped " + called + " " + text(n.why) + ")\n";
        }
    }
    return out;
}

}  // namespace bronze::check

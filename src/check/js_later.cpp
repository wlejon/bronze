#include "check/js_later.h"

#include "ast/queries.h"
#include "ast/query_walk.h"

#include <string>
#include <unordered_set>

namespace bronze::check {

std::map<const ast::Stmt*, std::vector<const ast::FunctionDecl*>> reachedFirstBy(const std::vector<ast::StmtPtr>& list) {
    std::vector<const ast::FunctionDecl*> functions;
    std::map<std::string, std::unordered_set<std::string>> speaksOf;
    std::set<std::string> bound;
    for (const ast::StmtPtr& s : list) {
        if (const auto* f = dynamic_cast<const ast::FunctionDecl*>(s.get())) {
            std::unordered_set<std::string> names = ast::getReferencedNames(f->body);
            names.merge(ast::getParamReferencedNames(f->params));
            // Of two of one name only the last is there.
            if (!speaksOf.emplace(f->name, std::move(names)).second) return {};
            functions.push_back(f);
        } else if (const auto* v = dynamic_cast<const ast::VarDecl*>(s.get())) {
            if (v->isVar) continue;
            if (v->pattern) {
                for (const std::string& n : ast::patternBoundNames(*v->pattern)) bound.insert(n);
            } else {
                bound.insert(v->name);
            }
        } else if (const auto* c = dynamic_cast<const ast::ClassDecl*>(s.get())) {
            bound.insert(c->name);
        }
    }
    if (functions.empty() || bound.empty()) return {};
    // The functions of the list that come with these names.
    const auto reached = [&](const std::unordered_set<std::string>& names) {
        std::set<std::string> all;
        std::vector<const std::unordered_set<std::string>*> left{&names};
        while (!left.empty()) {
            const auto* some = left.back();
            left.pop_back();
            for (const auto& [name, its] : speaksOf) {
                if (some->contains(name) && all.insert(name).second) left.push_back(&its);
            }
        }
        return all;
    };
    std::set<std::string> later;
    for (const ast::FunctionDecl* f : functions) {
        for (const std::string& g : reached({f->name})) {
            for (const std::string& n : speaksOf.at(g)) {
                if (bound.contains(n)) later.insert(f->name);
            }
        }
    }
    std::map<const ast::Stmt*, std::vector<const ast::FunctionDecl*>> first;
    for (const ast::StmtPtr& s : list) {
        if (!s || dynamic_cast<const ast::FunctionDecl*>(s.get()) || later.empty()) continue;
        ast::detail::IdentVisitor spoken;
        s->accept(spoken);
        // It may speak of any.
        if (spoken.names.contains("eval")) return first;
        const std::set<std::string> here = reached(spoken.names);
        for (const ast::FunctionDecl* f : functions) {
            if (here.contains(f->name) && later.erase(f->name)) first[s.get()].push_back(f);
        }
    }
    return first;
}

namespace {

// Nothing but this call of the function can tell when it happens.
bool isQuiet(const il::Instruction& i) {
    switch (i.op) {
        case il::Op::ConstF64:
        case il::Op::ConstUndefined:
        case il::Op::Box:
        case il::Op::EnvGet:
        case il::Op::EnvSet:
        case il::Op::EnvInitTdz: return true;
        default: return false;
    }
}

bool leadsTo(const il::Function& fn, il::BlockId from, il::BlockId to) {
    std::set<il::BlockId> seen;
    std::vector<il::BlockId> left{from};
    while (!left.empty()) {
        const il::BlockId b = left.back();
        left.pop_back();
        if (b == to) return true;
        if (!seen.insert(b).second) continue;
        const il::Instruction& last = fn.blocks[b].instructions.back();
        if (last.op != il::Op::Jump && last.op != il::Op::Branch) continue;
        left.push_back(last.target.block);
        if (last.op == il::Op::Branch) left.push_back(last.elseTarget.block);
    }
    return false;
}

// The source asks before compiled code does: where the loop before the statement
// asks whether to go on, the statement is where that is left.
Spot afterLoop(const il::Function& fn, Spot at) {
    for (size_t steps = 0; steps < 8; ++steps) {
        const std::vector<il::Instruction>& code = fn.blocks[at.first].instructions;
        size_t i = at.second;
        while (i < code.size() && code[i].op != il::Op::Branch && (isQuiet(code[i]) || code[i].type == il::Type::Bool)) ++i;
        if (i >= code.size() || code[i].op != il::Op::Branch) break;
        const il::BlockId yes = code[i].target.block, no = code[i].elseTarget.block;
        const bool yesBack = leadsTo(fn, yes, at.first), noBack = leadsTo(fn, no, at.first);
        if (yesBack == noBack) break;
        at = {yesBack ? no : yes, 0};
    }
    return at;
}

}  // namespace

std::optional<Spot> spotOf(const il::Function& fn, uint32_t made, const std::set<Spot>& ways) {
    std::set<Spot> found;
    for (const Spot& at : ways) found.insert(afterLoop(fn, at));
    if (found.empty()) return std::nullopt;
    Spot spot = *found.begin();
    if (found.size() > 1) {
        // Where the ways go on together.
        std::set<Spot> meet;
        for (Spot at : found) {
            for (size_t steps = 0; steps < 8; ++steps) {
                const std::vector<il::Instruction>& code = fn.blocks[at.first].instructions;
                size_t i = at.second;
                while (i < code.size() && isQuiet(code[i])) ++i;
                if (i >= code.size() || code[i].op != il::Op::Jump) break;
                at = {code[i].target.block, 0};
            }
            meet.insert(at);
        }
        if (meet.size() != 1) return std::nullopt;
        spot = *meet.begin();
    }
    std::set<uint32_t> slots;
    for (const il::Block& b : fn.blocks) {
        for (size_t i = 0; i + 1 < b.instructions.size(); ++i) {
            const il::Instruction &makes = b.instructions[i], &keeps = b.instructions[i + 1];
            if (makes.op == il::Op::CreateFunction && makes.calleeIndex == made && keeps.op == il::Op::EnvSet && keeps.operands.at(1) == makes.result) {
                slots.insert(keeps.envIndex);
            }
        }
    }
    const std::vector<il::Instruction>& code = fn.blocks[spot.first].instructions;
    for (size_t i = spot.second; i < code.size() && isQuiet(code[i]); ++i) {
        if (code[i].op == il::Op::EnvGet && slots.contains(code[i].envIndex)) break;
        if (code[i].op == il::Op::EnvSet) spot.second = i + 1;
    }
    return spot;
}

}  // namespace bronze::check

#include "check/js_state.h"

#include <algorithm>
#include <functional>
#include <optional>

namespace bronze::check::js_compare {

using js_terms::Form;
using js_terms::Kind;
using js_terms::Terms;

// -- what is still read ----------------------------------------------------------

namespace {

void uses(const il::Instruction& inst, std::set<il::ValueId>& live) {
    if (inst.result != il::kNoValue) live.erase(inst.result);
    live.insert(inst.operands.begin(), inst.operands.end());
    live.insert(inst.target.args.begin(), inst.target.args.end());
    live.insert(inst.elseTarget.args.begin(), inst.elseTarget.args.end());
}

}  // namespace

Liveness::Liveness(const js_steps::Steps& steps, const il::Function& fn)
    : fn_(fn), registers_(steps.steps.size()), atEntry_(fn.blocks.size()), heads_(fn.blocks.size(), false) {
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = steps.steps.size(); i-- > 0;) {
            const js_steps::Step& s = steps.steps[i];
            std::set<js_steps::Reg> live;
            for (const js_steps::At to : {s.next, s.other}) {
                if (to != js_steps::kNone) live.insert(registers_[to].begin(), registers_[to].end());
            }
            if (s.out != js_steps::kNone) live.erase(s.out);
            if (s.handler != js_steps::kNone) {
                const auto& there = registers_[s.handler];
                for (const js_steps::Reg r : there) {
                    if (r != s.thrown) live.insert(r);
                }
            }
            live.insert(s.in.begin(), s.in.end());
            if (live.size() != registers_[i].size()) {
                registers_[i] = std::move(live);
                changed = true;
            }
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t b = fn.blocks.size(); b-- > 0;) {
            std::set<il::ValueId> live = valuesAt(static_cast<il::BlockId>(b), 0);
            for (const il::BlockParam& p : fn.blocks[b].params) live.erase(p.id);
            if (live.size() != atEntry_[b].size()) {
                atEntry_[b] = std::move(live);
                changed = true;
            }
        }
    }
    // The blocks an edge goes back to.
    std::vector<uint8_t> seen(fn.blocks.size(), 0);
    std::vector<std::pair<il::BlockId, size_t>> stack;
    const auto ways = [&](il::BlockId b) {
        std::vector<il::BlockId> to;
        for (const il::Instruction& i : fn.blocks[b].instructions) {
            if (i.target.block != il::kNoBlock) to.push_back(i.target.block);
            if (i.elseTarget.block != il::kNoBlock) to.push_back(i.elseTarget.block);
        }
        if (fn.blocks[b].handler != il::kNoBlock) to.push_back(fn.blocks[b].handler);
        return to;
    };
    stack.push_back({0, 0});
    seen[0] = 1;
    while (!stack.empty()) {
        const il::BlockId b = stack.back().first;
        const std::vector<il::BlockId> to = ways(b);
        if (stack.back().second == to.size()) {
            seen[b] = 2;
            stack.pop_back();
            continue;
        }
        const il::BlockId n = to[stack.back().second++];
        if (seen[n] == 1) heads_[n] = true;
        if (seen[n] != 0) continue;
        seen[n] = 1;
        stack.push_back({n, 0});
    }
}

std::set<il::ValueId> Liveness::valuesAt(il::BlockId block, size_t instruction) const {
    const il::Block& b = fn_.blocks[block];
    std::set<il::ValueId> live;
    if (b.handler != il::kNoBlock) live = atEntry_[b.handler];
    const std::set<il::ValueId> always = live;
    for (const il::Instruction& i : b.instructions) {
        for (const il::BlockId to : {i.target.block, i.elseTarget.block}) {
            if (to != il::kNoBlock) live.insert(atEntry_[to].begin(), atEntry_[to].end());
        }
    }
    for (size_t i = b.instructions.size(); i-- > instruction;) {
        uses(b.instructions[i], live);
        live.insert(always.begin(), always.end());
    }
    return live;
}

Term outsideValue(Terms& terms, const std::string& name, Term epoch) {
    return terms.apply("outside", {terms.string(name), epoch}, Kind::Any);
}

// -- one state for two --------------------------------------------------------------

namespace {

struct None {};  // there is none

class Joiner {
public:
    Joiner(Terms& terms, MadeFunctions& made, const State& a, const State& b, State& out)
        : terms_(terms), made_(made), a_(a), b_(b), out_(out) {}

    // `a` is the state known. What it says no less of than `b` stays; a value
    // that is two values in `b`, or another constant, does not.
    bool covered = true;

    Term value(Term x, Term y) {
        if (x == kNoTerm || y == kNoTerm) {
            if (x != y) throw None{};
            return kNoTerm;
        }
        if (const auto at = memo_.find({x, y}); at != memo_.end()) return at->second;
        const js_terms::Node nx = terms_[x], ny = terms_[y];
        Term z = kNoTerm;
        const bool isRecord = nx.form == Form::SourceRecord || nx.form == Form::CompiledRecord;
        if (isRecord || ny.form == Form::SourceRecord || ny.form == Form::CompiledRecord) {
            if (nx.form != ny.form) throw None{};
            return record(x, y);
        }
        const auto mx = made_.find(x), my = made_.find(y);
        if (mx != made_.end() || my != made_.end()) {
            z = function(x, y, mx, my);
        } else if (nx.form == Form::Symbol) {
            note(x, y);
            const Kind k = js_terms::joined(nx.kind, ny.kind);
            covered = covered && k == nx.kind;
            z = x == y ? x : terms_.symbol(k);
        } else if (nx.form == Form::Apply && ny.form == Form::Apply && nx.text == ny.text && nx.of.size() == ny.of.size()) {
            std::vector<Term> of;
            for (size_t i = 0; i < nx.of.size(); ++i) of.push_back(value(nx.of[i], ny.of[i]));
            z = nx.text == "===" ? terms_.same(of[0], of[1]) : terms_.apply(nx.text, std::move(of), js_terms::joined(nx.kind, ny.kind));
        } else if (x == y) {
            z = x;
        } else {
            covered = false;
            z = terms_.symbol(js_terms::joined(nx.kind, ny.kind));
        }
        memo_[{x, y}] = z;
        return z;
    }

    // What `x`, of the state known, is in the other; none if it is not there any more.
    std::optional<Term> image(Term x) const {
        if (const auto at = to_.find(x); at != to_.end()) return at->second;
        const js_terms::Node n = terms_[x];
        if (n.form == Form::Constant) return x;
        if (n.form != Form::Apply) return std::nullopt;
        std::vector<Term> of;
        for (const Term t : n.of) {
            const auto i = image(t);
            if (!i) return std::nullopt;
            of.push_back(*i);
        }
        if (n.text == "===") return terms_.same(of[0], of[1]);
        return terms_.apply(n.text, std::move(of), n.kind);
    }

    void facts() {
        for (const auto& [t, holds] : a_.facts) {
            const auto there = image(t);
            if (!there) continue;  // of values nothing reads any more
            const auto at = b_.facts.find(*there);
            if (at == b_.facts.end() || at->second != holds) {
                covered = covered && *there == terms_.boolean(holds);
                continue;
            }
            const Term both = value(t, *there);
            if (!terms_.isConstant(both)) out_.facts[both] = holds;
        }
    }

    // A cell out in the world stays so while either walk can still reach a
    // record of it. One neither can is only the world's, and stays as equal as
    // it is.
    void shared() {
        for (bool again = true; again;) {
            again = false;
            for (const auto& [p, use] : a_.shared) {
                for (const auto& [q, other] : b_.shared) {
                    if (p.name != q.name || p.slot != q.slot) continue;
                    if ((p.compiled == kNoTerm) != (q.compiled == kNoTerm)) continue;
                    const bool source = is(p.source, q.source), compiled = p.compiled == kNoTerm ? source : is(p.compiled, q.compiled);
                    if (source == compiled) continue;
                    record(p.source, q.source);
                    record(p.compiled, q.compiled);
                    again = true;
                }
            }
        }
        const auto sees = [&](const State& s, const SharedCells& cells, const std::map<Term, Term>& to, bool known) {
            for (const auto& [p, use] : cells) {
                const auto source = to.find(p.source);
                if (p.compiled == kNoTerm) {
                    if (source == to.end()) continue;  // it has its value, and nothing changes that
                    const Term in = known ? memo_.at({p.source, source->second}) : memo_.at({source->second, p.source});
                    out_.shared[{in, p.name, kNoTerm, 0}].add(use);
                    continue;
                }
                const auto compiled = to.find(p.compiled);
                if (source == to.end() && compiled == to.end()) {
                    if (p.slot == SharedCell::kMadeOver) continue;  // as above
                    if (s.source.at(p.source).values.at(p.name) != s.compiled.at(p.compiled).slots.at(p.slot)) throw None{};
                    continue;
                }
                if (source == to.end() || compiled == to.end()) throw None{};
                const SharedCell here = known ? SharedCell{memo_.at({p.source, source->second}), p.name, memo_.at({p.compiled, compiled->second}), p.slot}
                                              : SharedCell{memo_.at({source->second, p.source}), p.name, memo_.at({compiled->second, p.compiled}), p.slot};
                Use& all = out_.shared[here];
                const Use was = all;
                all.add(use);
                if (!known && !(was == all)) covered = false;
            }
        };
        sees(a_, a_.shared, to_, true);
        sees(a_, looseA_, to_, true);
        // Cells only the second has are more than the first answers for.
        sees(b_, b_.shared, from_, false);
        sees(b_, looseB_, from_, false);
    }

private:
    bool is(Term x, Term y) const {
        const auto at = to_.find(x);
        return at != to_.end() && at->second == y;
    }
    void note(Term x, Term y) {
        const auto [at, fresh] = to_.try_emplace(x, y);
        if (!fresh && at->second != y) covered = false;
    }
    // Two records are one each way, and so are what is in them.
    Term record(Term x, Term y) {
        if (x == kNoTerm && y == kNoTerm) return kNoTerm;
        if (x == kNoTerm || y == kNoTerm) throw None{};
        if (const auto at = memo_.find({x, y}); at != memo_.end()) return at->second;
        const auto [to, one] = to_.try_emplace(x, y);
        const auto [from, other] = from_.try_emplace(y, x);
        if (!one || !other) throw None{};
        const bool ofSource = terms_[x].form == Form::SourceRecord;
        const Term z = x == y ? x : terms_.record(ofSource);
        memo_[{x, y}] = z;
        if (ofSource) {
            const auto p = a_.source.find(x), q = b_.source.find(y);
            if (p == a_.source.end() || q == b_.source.end()) {
                if (x != y) throw None{};  // the one outside
                return z;
            }
            if (p->second.constants != q->second.constants || p->second.values.size() != q->second.values.size()) throw None{};
            SourceRecord r;
            r.constants = p->second.constants;
            r.parent = value(p->second.parent, q->second.parent);
            for (const auto& [name, v] : p->second.values) {
                const auto w = q->second.values.find(name);
                if (w == q->second.values.end()) throw None{};
                r.values[name] = value(v, w->second);
            }
            out_.source[z] = std::move(r);
            return z;
        }
        const auto p = a_.compiled.find(x), q = b_.compiled.find(y);
        if (p == a_.compiled.end() || q == b_.compiled.end()) {
            if (x != y) throw None{};
            return z;
        }
        if (p->second.slots.size() != q->second.slots.size()) throw None{};
        CompiledRecord r;
        r.parent = value(p->second.parent, q->second.parent);
        for (size_t i = 0; i < p->second.slots.size(); ++i) r.slots.push_back(value(p->second.slots[i], q->second.slots[i]));
        out_.compiled[z] = std::move(r);
        return z;
    }

    // Two function objects made at one place stay known as such; of two others
    // only that they are values is, and what they reach is the world's.
    Term function(Term x, Term y, MadeFunctions::iterator mx, MadeFunctions::iterator my) {
        note(x, y);
        const bool both = mx != made_.end() && my != made_.end() && mx->second.function == my->second.function &&
                          mx->second.cells.size() == my->second.cells.size();
        if (!both) {
            if (mx != made_.end()) looseA_.insert(mx->second.cells.begin(), mx->second.cells.end());
            if (my != made_.end()) looseB_.insert(my->second.cells.begin(), my->second.cells.end());
            covered = covered && mx == made_.end();
            return terms_.symbol();
        }
        const Term z = x == y ? x : terms_.symbol();
        // It may reach itself.
        memo_[{x, y}] = z;
        Made m;
        m.function = mx->second.function;
        m.of = mx->second.of;
        if ((mx->second.scope == kNoTerm) != (my->second.scope == kNoTerm)) throw None{};
        if (mx->second.scope != kNoTerm) m.scope = value(Term(mx->second.scope), Term(my->second.scope));
        const SharedCells ofX = mx->second.cells, ofY = my->second.cells;
        std::vector<bool> taken(ofY.size());
        for (const auto& [p, use] : ofX) {
            bool found = false;
            size_t i = 0;
            for (const auto& [q, other] : ofY) {
                const size_t k = i++;
                if (found || taken[k] || p.name != q.name || p.slot != q.slot || !(use == other)) continue;
                const Term source = record(p.source, q.source), compiled = record(p.compiled, q.compiled);
                m.cells[{source, p.name, compiled, p.slot}] = use;
                taken[k] = found = true;
            }
            if (!found) throw None{};
        }
        if (x != y) made_[z] = std::move(m);
        else if (m.cells != ofX) throw None{};
        return z;
    }

    Terms& terms_;
    MadeFunctions& made_;
    const State& a_;
    const State& b_;
    State& out_;
    std::map<std::pair<Term, Term>, Term> memo_;
    std::map<Term, Term> to_, from_;
    SharedCells looseA_, looseB_;
};

}  // namespace

bool join(Terms& terms, MadeFunctions& made, const Liveness& live, const State& known, const State& met, Joined& out) {
    State& s = out.state;
    s.at = known.at;
    s.block = known.block;
    s.instruction = known.instruction;
    s.phase = known.phase;
    s.counted = known.counted;
    Joiner j(terms, made, known, met, s);
    try {
        for (const js_steps::Reg r : live.registersAt(known.at)) {
            const auto x = known.registers.find(r), y = met.registers.find(r);
            if (x == known.registers.end() || y == met.registers.end()) continue;  // read on no way from here that is taken
            s.registers[r] = j.value(x->second, y->second);
        }
        for (const il::ValueId v : live.valuesAt(known.block, known.instruction)) {
            const auto x = known.values.find(v), y = met.values.find(v);
            if (x == known.values.end() || y == met.values.end()) continue;
            s.values[v] = j.value(x->second, y->second);
        }
        s.sourceThrew = j.value(known.sourceThrew, met.sourceThrew);
        s.compiledThrew = j.value(known.compiledThrew, met.compiledThrew);
        s.held = j.value(known.held, met.held);
        s.sourceResumed = j.value(known.sourceResumed, met.sourceResumed);
        s.compiledResumed = j.value(known.compiledResumed, met.compiledResumed);
        s.thrown = known.thrown == kNoTerm || met.thrown == kNoTerm ? kNoTerm : j.value(known.thrown, met.thrown);
        s.epoch = j.value(known.epoch, met.epoch);
        s.module = j.value(known.module, met.module);
        // What this function wrote outside since.
        std::set<std::string> names;
        for (const State* one : {&known, &met}) {
            for (const auto& [name, v] : one->sourceOutside) names.insert(name);
        }
        const auto outside = [&](const State& one, const std::string& name) {
            const auto at = one.sourceOutside.find(name);
            return at != one.sourceOutside.end() ? at->second : outsideValue(terms, name, one.epoch);
        };
        for (const std::string& name : names) s.sourceOutside[name] = j.value(outside(known, name), outside(met, name));
        if (known.compiledOutside.size() != met.compiledOutside.size()) return false;
        for (const auto& [place, v] : known.compiledOutside) {
            const auto w = met.compiledOutside.find(place);
            if (w == met.compiledOutside.end()) return false;
            s.compiledOutside[place] = j.value(v, w->second);
        }
        if (known.early.size() != met.early.size()) return false;
        for (size_t i = 0; i < known.early.size(); ++i) {
            const Early &x = known.early[i], &y = met.early[i];
            if (x.name != y.name || x.function != y.function || x.args.size() != y.args.size()) return false;
            Early e{x.name, {}, x.function, j.value(x.scope, y.scope), j.value(x.made, y.made)};
            for (size_t k = 0; k < x.args.size(); ++k) e.args.push_back(j.value(x.args[k], y.args[k]));
            s.early.push_back(std::move(e));
        }
        for (const auto& [list, has] : known.lists) {
            const auto there = j.image(list);
            if (!there) continue;  // passed already
            const auto w = met.lists.find(*there);
            if (w == met.lists.end() || w->second.size() != has.size()) return false;
            std::vector<Term>& both = s.lists[j.value(list, *there)];
            for (size_t i = 0; i < has.size(); ++i) both.push_back(j.value(has[i], w->second[i]));
        }
        j.shared();
        j.facts();
    } catch (const None&) {
        return false;
    }
    out.covered = j.covered;
    s.widened = !j.covered || known.widened || met.widened;
    return true;
}

}  // namespace bronze::check::js_compare

#include "check/js_comparison.h"
#include "check/js_loops_back.h"

#include "abi/bronze_abi.h"
#include "check/prove_js_il_find.h"

#include <algorithm>

namespace bronze::check::js_compare {

namespace {

using Elements = std::vector<ast::ClassMethod>;

// Whether it extends something; none if it is no class.
std::optional<bool> isClass(const ast::Node* node) {
    if (const auto* d = dynamic_cast<const ast::ClassDecl*>(node)) return d->superClass || !d->superName.empty();
    if (const auto* e = dynamic_cast<const ast::ClassExpr*>(node)) return e->superClass || !e->superName.empty();
    return std::nullopt;
}
const Elements* elementsOf(const ast::Node* node) {
    if (const auto* d = dynamic_cast<const ast::ClassDecl*>(node)) return &d->methods;
    const auto* e = dynamic_cast<const ast::ClassExpr*>(node);
    return e ? &e->methods : nullptr;
}

}  // namespace

// -- what function objects reach ------------------------------------------------------------

void Comparison::escape(State& s, Term v) {
    if (v == kNoTerm) return;
    if (const auto at = made_.find(v); at != made_.end()) {
        for (const auto& [cell, use] : at->second.cells) s.shared[cell].add(use);
        return;
    }
    const js_terms::Node n = terms_[v];
    for (const Term t : n.of) escape(s, t);
}

// What is in a binding out in the world is out there too.
void Comparison::escapeAll(State& s) {
    for (const auto& [name, v] : s.sourceOutside) escape(s, v);
    for (size_t before = SIZE_MAX; before != s.shared.size();) {
        before = s.shared.size();
        const SharedCells now = s.shared;
        for (const auto& [cell, use] : now) escape(s, s.source.at(cell.source).values.at(cell.name));
    }
}

void Comparison::sharedAgree(State& s, const char* when) {
    escapeAll(s);
    for (const auto& [cell, use] : s.shared) {
        const Term a = s.source.at(cell.source).values.at(cell.name);
        if (cell.slot == SharedCell::kMadeOver) {
            const auto made = made_.find(a);
            if (a != kNoTerm && (made == made_.end() || made->second.scope != cell.compiled)) {
                part(s, "a function made here calls `" + cell.name + "` with the scope of another");
            }
            continue;
        }
        const Term b = cell.compiled == kNoTerm ? a : s.compiled.at(cell.compiled).slots.at(cell.slot);
        if (a != kNoTerm && use.function) {
            const auto made = made_.find(a);
            if (a != functionItself(*use.function) && (made == made_.end() || made->second.function != *use.function)) {
                part(s, "a function made here calls `" + cell.name + "` as a function it is not");
            }
        }
        if (a != kNoTerm && use.number && a != terms_.number(*use.number)) {
            part(s, "a function made here takes `" + cell.name + "` for " + terms_.shown(terms_.number(*use.number)) + " and not " + terms_.shown(a));
        }
        if (a == kNoTerm && use.initialized) {
            part(s, std::string("`") + cell.name + "` may be read before it has a value: a function that does not ask is out in the world " + when);
        }
        if (use.nullishIsNone) {
            // Undefined before `super()` returns, and never after.
            if (a == kNoTerm && b == terms_.undefined()) continue;
            if (a != kNoTerm && !terms_.isFalse(terms_.isNullish(a))) {
                part(s, "a function made here takes a nullish `" + cell.name + "` for one without a value");
            }
        } else if (a == kNoTerm && cell.name == "this") {
            continue;  // the object `new` made is there, and whoever reads it has asked
        }
        if (a != b) {
            part(s, std::string("`") + cell.name + "`, which a function made here reaches, holds " + (b == kNoTerm ? "no value" : terms_.shown(b)) +
                        " and not " + (a == kNoTerm ? "no value" : terms_.shown(a)) + " " + when);
        }
    }
    // A binding outside, in every place the compiled function has for it.
    std::set<std::string> kept;
    for (const auto& [place, v] : s.compiledOutside) {
        const std::string& name = needs_.places.at(place);
        const auto at = s.sourceOutside.find(name);
        const Term want = at != s.sourceOutside.end() ? at->second : outside(s, name);
        if (want != v) part(s, "`" + name + "`, outside, holds " + terms_.shown(v) + " and not " + terms_.shown(want) + " " + when);
        kept.insert(name);
    }
    for (const auto& [name, v] : s.sourceOutside) {
        if (!kept.contains(name) && v != outside(s, name)) part(s, "`" + name + "`, outside, is not written " + when);
    }
}

// Any function out in the world may have run, and written what it writes.
void Comparison::codeRan(State& s) {
    std::map<std::pair<Term, std::string>, std::pair<Term, uint32_t>> bySource;
    std::map<std::pair<Term, uint32_t>, std::pair<Term, std::string>> byCompiled;
    for (const auto& [cell, use] : s.shared) {
        if (!use.written) continue;
        if (cell.compiled == kNoTerm) continue;
        const std::pair source{cell.source, cell.name};
        const std::pair compiled{cell.compiled, cell.slot};
        const auto [a, one] = bySource.try_emplace(source, compiled);
        const auto [b, other] = byCompiled.try_emplace(compiled, source);
        if (a->second != compiled || b->second != source) part(s, "`" + cell.name + "` is one binding on one side and two on the other");
        if (!one && !other) continue;
        for (const auto& [reads, how] : s.shared) {
            if (reads.compiled == kNoTerm || reads.slot == SharedCell::kMadeOver) continue;
            const bool sameSource = reads.source == cell.source && reads.name == cell.name;
            const bool sameCompiled = reads.compiled == cell.compiled && reads.slot == cell.slot;
            if (sameSource != sameCompiled) part(s, "`" + cell.name + "` is one binding on one side and two on the other");
            if (sameSource && how.fixed) part(s, "`" + cell.name + "` is written by one function and read once for all by another");
        }
        Term& held = s.source.at(cell.source).values.at(cell.name);
        if (held == kNoTerm) continue;  // still none: a write throws
        held = s.compiled.at(cell.compiled).slots.at(cell.slot) = terms_.symbol();
    }
    s.sourceOutside.clear();
    s.compiledOutside.clear();
    s.epoch = terms_.symbol();
}

void Comparison::checkConstant(State& s, const std::string& name, const Use& u, bool constant) {
    if (u.number && !constant) part(s, "a function made here takes `" + name + "` for a number that is none");
    if (u.constant != constant && (u.constant || u.assigned)) {
        part(s, "a function made here takes `" + name + "` for a `const` it is not, or not for the one it is");
    }
}

// The bindings the new function reaches, each found on both sides from the scopes it closes over.
void Comparison::closureMade(State& s, const Stop& a, uint32_t function, Term scope, Term t) {
    const Program::Done& inner = program_.of(function);
    if (!inner.node) throw NotCovered{"it makes a function whose source is not found (" + inner.check.name + ": " + inner.check.why + ")"};
    if (inner.node != a.node) part(s, "makes another function than the source");
    if (inner.check.verdict != JsFunctionCheck::Same) {
        throw NotCovered{"it makes a function that is not shown to be the source's (" + inner.check.name + ": " + inner.check.why + ")"};
    }
    needs_.asked.insert(function);
    Made made;
    made.function = function;
    made.scope = scope;
    if (const auto extends = isClass(a.node)) {
        made.of = *extends ? Made::Extending : Made::Class;
        if (!(module_.functions[function].descFlags & BRONZE_FN_DESC_CONSTRUCTOR)) part(s, "makes a class that can be called");
    }
    const auto wholly = [&](const std::string& name, const Use& u) {
        need(name, [&](Use& mine) { mine.add(u); });
    };
    // The records it gives to functions around it that it calls.
    for (const auto& [name, u] : inner.needs.uses) {
        for (uint32_t up : u.over) {
            Term source = a.scope, record = scope;
            while (s.source.contains(source) && !s.source.at(source).values.contains(name)) source = s.source.at(source).parent;
            for (; up > 0 && s.compiled.contains(record); --up) record = s.compiled.at(record).parent;
            const bool isHere = s.compiled.contains(record);
            if (!isHere && record != closure_) part(s, "a function made here gives `" + name + "` no record");
            if (s.source.contains(source)) {
                if (up > 0) throw NotCovered{"a function made here gives one of here a scope from around it"};
                made.cells[{source, name, record, SharedCell::kMadeOver}].function = u.function;
            } else {
                if (isHere) part(s, "a function made here gives `" + name + "`, of a scope around, a scope of here");
                need(name, [&](Use& mine) { mine.over.insert(up); });
            }
        }
    }
    std::set<std::string> placed;
    for (const auto& [at, name] : inner.needs.places) {
        Use u = inner.needs.uses.at(name);
        u.over.clear();
        placed.insert(name);
        const std::string& stands = standsFor(name);
        Term source = a.scope;
        while (s.source.contains(source) && !s.source.at(source).values.contains(stands)) source = s.source.at(source).parent;
        const bool here = s.source.contains(source);
        if (at.of == Place::Function && here && isTop_) {
            Use& itself = made.cells[{source, name, kNoTerm, 0}];
            itself.add(u);
            itself.function = at.slot;
            continue;
        }
        if (at.of == Place::Module && isTop_) {
            Term record = s.module;
            for (uint32_t up = at.up; up > 0 && s.compiled.contains(record); --up) record = s.compiled.at(record).parent;
            if (!s.compiled.contains(record) || at.slot >= s.compiled.at(record).slots.size()) part(s, "a function made here reaches `" + name + "` through no record");
            if (!here) part(s, "a function made here takes `" + name + "` from here, and no scope here binds it");
            checkConstant(s, name, u, s.source.at(source).constants.contains(name));
            made.cells[{source, name, record, at.slot}].add(u);
            continue;
        }
        if (at.of != Place::Closure) {
            if (here) part(s, "a function made here takes `" + name + "` for the module's, and a scope here binds it");
            place(at, name);
            wholly(name, u);
            continue;
        }
        Term record = scope;
        uint32_t up = at.up;
        while (up > 0 && s.compiled.contains(record)) {
            record = s.compiled.at(record).parent;
            --up;
        }
        if (!s.compiled.contains(record)) {
            if (record != closure_ && record != moduleRecord_) part(s, "a function made here reaches `" + name + "` through no record");
            if (here) part(s, "a function made here takes `" + name + "` from outside, and a scope here binds it");
            place({record == closure_ ? Place::Closure : Place::Module, up, at.slot}, name);
            wholly(name, u);
            continue;
        }
        if (!here) part(s, "a function made here takes `" + name + "` from here, and no scope here binds it");
        if (at.slot >= s.compiled.at(record).slots.size()) part(s, "a function made here reaches past the end of a record");
        checkConstant(s, name, u, s.source.at(source).constants.contains(stands));
        made.cells[{source, stands, record, at.slot}].add(u);
    }
    // What it has no place for itself (a number it has in its stead, a name it
    // takes for granted and never comes to) is still asked of the scopes here.
    for (const auto& [name, all] : inner.needs.uses) {
        if (placed.contains(name)) continue;
        Use u = all;
        u.over.clear();
        Term source = a.scope;
        while (s.source.contains(source) && !s.source.at(source).values.contains(name)) source = s.source.at(source).parent;
        if (!s.source.contains(source)) {
            wholly(name, u);
            continue;
        }
        if (u.number && !s.source.at(source).constants.contains(name)) part(s, "a function made here takes `" + name + "` for a number that is none");
        made.cells[{source, name, kNoTerm, 0}].add(u);
    }
    made_[t] = std::move(made);
}

// What an object or an array made with these reaches.
void Comparison::holds(Term object, const std::vector<Term>& with) {
    Made m;
    m.function = Made::kHolds;
    for (const Term t : with) {
        const auto at = made_.find(t);
        if (at == made_.end()) continue;
        for (const auto& [cell, use] : at->second.cells) m.cells[cell].add(use);
    }
    if (!m.cells.empty()) made_[object] = std::move(m);
}

// A function the compiled code makes no object of, as nothing asks for one.
bool Comparison::neverMade(State& s, const Stop& a) {
    if (a.name != "closure") return false;
    const auto f = program_.functionOf(a.node);
    if (!f || creates_.contains(*f)) return false;
    const uint32_t name = module_.functions[*f].nameKeyIndex;
    // One of another file is bound as `mod<n>.<name>`, which no name of the source is like.
    std::string written = terms_[a.args[0]].text;
    if (const size_t dot = written.find('.'); dot != std::string::npos && program_.isTopLevel(*f)) written = written.substr(dot + 1);
    if (name < module_.keyConstants.size() && written != key(name)) part(s, "a function has the name `" + key(name) + "` and not " + terms_.shown(a.args[0]));
    // A declaration of the top level is made once.
    const Term made = isTop_ && program_.isTopLevel(*f) ? functionItself(*f) : terms_.symbol(Kind::Object);
    closureMade(s, a, *f, kNoTerm, made);
    needs_.unmade.try_emplace(*f, s.block, s.instruction);
    const Step& step = steps_.steps[s.at];
    s.registers[step.out] = made;
    sourceGoesOn(s, step.next);
    return true;
}

void Comparison::makeEarly(State& s, const Stop& b) {
    const il::Instruction& i = fn_.blocks[s.block].instructions[s.instruction];
    const Term made = terms_.symbol(b.gives);
    s.early.push_back({b.name, b.args, b.function, b.scope, made});
    s.values[i.result] = made;
    ++s.instruction;
}

// Whether the compiled function has made what the source makes now.
bool Comparison::madeEarly(State& s, const Stop& a) {
    for (size_t k = 0; k < s.early.size(); ++k) {
        const Early e = s.early[k];
        if (e.name != a.name || e.args != a.args) continue;
        if (a.name == "closure") {
            if (program_.of(e.function).node != a.node) continue;
            closureMade(s, a, e.function, e.scope, e.made);
        } else {
            holds(e.made, a.args);
        }
        s.early.erase(s.early.begin() + static_cast<std::ptrdiff_t>(k));
        const Step& step = steps_.steps[s.at];
        s.registers[step.out] = e.made;
        sourceGoesOn(s, step.next);
        return true;
    }
    return false;
}

// -- both --------------------------------------------------------------------------------------

std::string Comparison::shown(const Stop& x) {
    std::string t = x.name + "(";
    for (size_t i = 0; i < x.args.size(); ++i) t += (i ? ", " : "") + terms_.shown(x.args[i]);
    return t + ")";
}

void Comparison::operation(State s, const Stop& a, const Stop& b) {
    std::vector<Term> wanted = a.args;
    // A direct call gives every parameter a value, and passes no more.
    const bool direct = b.name == "call" && b.function != UINT32_MAX;
    if (direct && a.name == "call" && b.args[0] == functionItself(b.function)) {
        // The function a scope here binds, or one around.
        const auto made = made_.find(wanted[0]);
        if (made != made_.end() && made->second.function == b.function) {
            if (b.scope != kNoTerm && (b.scope != made->second.scope || b.scopeUp != 0)) part(s, "calls a function with the scope of another");
            wanted[0] = b.args[0];
        } else if (b.scope != kNoTerm) {
            // One around: whoever makes this one sees whether it is that function, over that record.
            const auto named = std::find_if(calls_.begin(), calls_.end(), [&](const auto& c) { return c.second == b.function; });
            if (b.scope != closure_ || named == calls_.end()) throw NotCovered{"a call of a function of a scope around it by itself"};
            need(named->first, [&](Use& u) { u.over.insert(b.scopeUp); });
        }
    }
    if (direct && a.name == "call") {
        const il::Function& callee = module_.functions[b.function];
        // One with a rest parameter can tell what it was not given there.
        const size_t all = callee.hasRestParam ? callee.params.size() - callee.firstSourceParam() + 1 : b.args.size();
        while (wanted.size() < all) wanted.push_back(terms_.undefined());
    }
    if (a.name == "get" && b.name == "get" && a.args[0] == b.args[0] && terms_.isConstant(a.args[1]) && terms_.isConstant(b.args[1]) &&
        program_.facts().forwards.contains({terms_[a.args[1]].text, terms_[b.args[1]].text})) {
        throw NotCovered{"a getter of a module's object read in its place"};
    }
    if (a.name != b.name || wanted != b.args) part(s, "does " + shown(b) + " and not " + shown(a));
    ++result_.events;
    const Step& step = steps_.steps[s.at];
    const il::Instruction& i = fn_.blocks[s.block].instructions[s.instruction];
    // A list made anew at each use is as good as one until somebody has it.
    if (s.counted == State::IsCounted && i.op != il::Op::ApplyArgs && std::count(a.args.begin(), a.args.end(), list_) != (a.name == "get" && a.args[0] == list_ ? 1 : 0)) {
        s.counted = State::IsGivenAway;
    }
    if (a.name == "closure") {
        const Term made = terms_.symbol(a.gives);
        closureMade(s, a, b.function, b.scope, made);
        s.registers[step.out] = s.values[i.result] = made;
        sourceGoesOn(s, step.next);
        ++s.instruction;
        return goOn(std::move(s));
    }
    const Effect effect = effectOf(s, a);
    for (const Term t : effect.escapes) escape(s, t);
    if (effect.runs) {
        sharedAgree(s, "when code runs that may read it");
        codeRan(s);
    }
    if (closes(a.name)) s.facts[isDone(a.args[0])] = true;
    if (effect.throws) {
        State other = s;
        const Term thrown = terms_.symbol();
        const bool goesOnA = sourceThrows(other, thrown), goesOnB = compiledThrows(other, thrown);
        // Where one side has left the function, the other has nothing to do any more but leave it too.
        if (!goesOnA) other.sourceThrew = thrown;
        if (!goesOnB) other.compiledThrew = thrown;
        if (a.name == "iterator step" || a.name == "iterator skip" || a.name == "iterator rest") other.facts[isDone(a.args[0])] = true;
        if (goesOnA || goesOnB) {
            // What was made for what now never happens is nothing's any more.
            const std::set<il::ValueId> live = live_.valuesAt(other.block, other.instruction);
            std::erase_if(other.early, [&](const Early& e) {
                return std::none_of(live.begin(), live.end(), [&](il::ValueId v) {
                    const auto at = other.values.find(v);
                    return at != other.values.end() && at->second == e.made;
                });
            });
            goOn(std::move(other));
        }
    }
    const bool returnsNothing = direct && module_.functions[b.function].returnType == il::Type::Void;
    const Term gives = returnsNothing ? terms_.undefined() : terms_.symbol(a.gives);
    if (onlyMakes(a.name)) holds(gives, a.args);
    if (a.name == "to property key") s.facts[isKey(gives)] = true;
    if (a.name == "extend class") s.facts[isExtended(a.args[0])] = true;
    if (a.name == "async iterator close quietly") s.facts[neverFails(gives)] = true;
    if (const auto of = a.args.empty() ? std::nullopt : classOf(a.args[0]); of && (a.name == "define method" || a.name == "define accessor" || a.name == "extend class")) {
        // Who has the class has its methods, and the class it extends.
        for (size_t k = 1; k < a.args.size(); ++k) {
            const auto method = made_.find(a.args[k]);
            if (method == made_.end()) continue;
            const SharedCells cells = method->second.cells;
            for (const auto& [cell, use] : cells) made_.at(of->first).cells[cell].add(use);
        }
    }
    const auto comesTo = [&](const Stop& x) {
        return x.squares ? terms_.perform("*", {gives, gives}).value : x.negates ? terms_.negated(gives) : gives;
    };
    if (step.out != js_steps::kNone) s.registers[step.out] = comesTo(a);
    sourceGoesOn(s, step.next);
    if ((i.op == il::Op::MethodCall || i.op == il::Op::MethodCallSpread || i.op == il::Op::ApplyArgs) && s.phase == 0) {
        s.phase = 1;
        s.held = gives;
    } else {
        s.phase = 0;
        s.held = kNoTerm;
        // What a compiled operation gives that squares does so itself, or its multiplication does.
        if (i.result != il::kNoValue) s.values[i.result] = comesTo(b);
        // It throws next what this gives, whatever the object.
        if (i.op == il::Op::Call && module_.functions[i.calleeIndex].name == kSuperAgain) s.values[i.result] = referenceError("this");
        ++s.instruction;
    }
    if (a.name.starts_with("suspend ")) {
        for (const uint32_t how : resumptions(s, a)) {
            State one = s;
            if (a.name != "suspend start") one.sourceResumed = one.compiledResumed = terms_.number(how);
            goOn(std::move(one));
        }
        return;
    }
    goOn(std::move(s));
}

void Comparison::ends(State& s, const Stop& a, const Stop& b) {
    const auto shown = [&](const Stop& x) { return (x.what == Stop::Returns ? "returns " : "throws ") + terms_.shown(x.value); };
    if (a.what != b.what || a.value != b.value) part(s, shown(b) + " and the source " + shown(a));
    escape(s, a.value);
    sharedAgree(s, "when the function ends");
}

bool Comparison::isNew(State& s, bool atLoop) {
    if (!atLoop && !joins_) return true;
    std::vector<State>& there = walked_[pointOf(s)];
    for (const State& known : there) {
        Joined j;
        if (join(terms_, made_, live_, known, s, j) && j.covered) return false;
    }
    if (there.empty() || (!atLoop && there.size() < kStatesApart)) {
        there.push_back(s);
        return true;
    }
    Joined j;
    if (!join(terms_, made_, live_, there.back(), s, j)) {
        // They hold scopes of another make: each goes on by itself, as long as there are few.
        if (there.size() >= (atLoop ? size_t{12} : size_t{200})) throw NotCovered{"states that cannot be told as one"};
        there.push_back(s);
        return true;
    }
    s = std::move(j.state);
    current_ = s.widened;
    there.back() = s;
    return true;
}

void Comparison::goOn(State s) {
    if (isNew(s, false)) left_.push_back(std::move(s));
}

void Comparison::walk(State s) {
    for (;;) {
        if (++result_.states > kMostStates) throw NotCovered{"too many states"};
        const Stop a = source(s);
        const bool aLoops = a.what == Stop::LoopHead;
        if (a.what == Stop::Question) {
            State other = s;
            learn(s, a.condition, true);
            learn(other, a.condition, false);
            left_.push_back(std::move(other));
            continue;
        }
        if (a.what == Stop::Operation && onlyMakes(a.name) && madeEarly(s, a)) continue;
        const Stop b = compiled(s);
        if (a.what == Stop::Operation && a.name == "closure" && b.what != Stop::Question) {
            if (neverMade(s, a)) continue;
            if (b.name != "closure") {
                throw NotCovered{"it makes a function where the compiled code " + (b.what == Stop::Operation ? "does " + b.name : std::string("ends")) +
                                 ", and is compiled as more than one, or as one that is made elsewhere"};
            }
        }
        if (b.what == Stop::Question) {
            State other = s;
            learn(s, b.condition, true);
            learn(other, b.condition, false);
            left_.push_back(std::move(other));
            continue;
        }
        const bool bLoops = b.what == Stop::LoopHead;
        if (b.what == Stop::Operation && onlyMakes(b.name) && !(a.what == Stop::Operation && a.name == b.name && a.args == b.args)) {
            makeEarly(s, b);
            continue;
        }
        if (aLoops && bLoops && !isNew(s, true)) return;
        if (aLoops) s.sourcePasses = true;
        if (bLoops) s.compiledPasses = true;
        s.alone = aLoops != bLoops ? s.alone + 1 : 0;
        if (s.alone > kMostAlone) throw NotCovered{"one of the two goes round a loop that the other is not in"};
        if (aLoops || bLoops) continue;
        if (a.what == Stop::Operation && b.what == Stop::Operation) return operation(std::move(s), a, b);
        if (a.what == Stop::Operation) {
            part(s, std::string(b.what == Stop::Returns ? "returns " : "throws ") + terms_.shown(b.value) + " where the source has " + shown(a));
        }
        if (b.what == Stop::Operation) part(s, "does " + b.name + " where the source ends");
        return ends(s, a, b);
    }
}

void Comparison::findLists() {
    std::set<il::ValueId> others;
    for (const il::Block& b : fn_.blocks) {
        for (const il::Instruction& i : b.instructions) {
            if (i.op == il::Op::CreateArray && i.immI32 == 0) lists_.insert(i.result);
            const bool passes = i.op == il::Op::DynamicCallSpread || i.op == il::Op::MethodCallSpread || i.op == il::Op::ConstructSpread ||
                                i.op == il::Op::PrintSpread || i.op == il::Op::PrintSpreadErr || i.op == il::Op::SuperCallSpread ||
                                (i.op == il::Op::Call && module_.functions[i.calleeIndex].hasRestParam);
            const bool again = i.op == il::Op::Call && module_.functions[i.calleeIndex].name == kSuperAgain;
            for (size_t k = 0; k < i.operands.size(); ++k) {
                const bool asList = (i.op == il::Op::ArrayAppend && k == 0) || (passes && k + 1 == i.operands.size()) || (again && k == 1);
                if (!asList) others.insert(i.operands[k]);
            }
            others.insert(i.target.args.begin(), i.target.args.end());
            others.insert(i.elseTarget.args.begin(), i.elseTarget.args.end());
        }
    }
    for (const il::ValueId v : others) lists_.erase(v);
}

namespace {

// Whether the generator function `made` makes is the first thing in the record
// it closes over, where the call that starts a generator finds it (Program::starts).
bool knowsItself(const il::Block& b, const il::Instruction& made) {
    const auto at = std::find_if(b.instructions.begin(), b.instructions.end(), [&](const il::Instruction& i) { return i.result == made.result; });
    if (at == b.instructions.end() || at + 1 == b.instructions.end()) return false;
    const il::Instruction& put = *(at + 1);
    return put.op == il::Op::EnvSet && put.envDepth == 0 && put.envIndex == 0 && put.operands == std::vector<il::ValueId>{made.operands.at(0), made.result};
}

}  // namespace

void Comparison::run() {
    State s;
    try {
        scope_ = terms_.record(true);
        closure_ = terms_.record(false);
        moduleRecord_ = terms_.record(false);
        s.epoch = terms_.symbol();
        s.at = steps_.entry;
        s.registers[steps_.scope] = scope_;
        size_t p = 0;
        if (fn_.needsEnv) s.values[static_cast<il::ValueId>(p++)] = closure_;
        // What `new` calls a constructor with is an object. A script has the
        // global object, and a module's `this` is written as undefined already.
        const bool constructs = (fn_.descFlags & BRONZE_FN_DESC_CONSTRUCTOR) != 0;
        const Term self = self_ = isTop_ ? outsideValue(terms_, "globalThis", terms_.undefined()) : terms_.symbol(constructs ? Kind::Object : Kind::Any);
        if (!isTop_ && !isArrow_) s.registers[steps_.newTarget] = newTarget_ = terms_.symbol();
        else s.registers[steps_.newTarget] = terms_.undefined();
        if (fn_.needsThis) s.values[static_cast<il::ValueId>(p++)] = self;
        list_ = terms_.symbol(Kind::Object);
        count_ = terms_.symbol(Kind::Number);
        const auto listParam = static_cast<il::ValueId>(p);
        if (fn_.needsArguments) s.values[static_cast<il::ValueId>(p++)] = list_;
        if (steps_.list != js_steps::kNone) s.registers[steps_.list] = list_;
        for (const js_steps::Reg r : steps_.arguments) {
            if (p >= fn_.params.size()) throw Parted{"has fewer parameters than the source"};
            const bool isRest = steps_.rest && r == steps_.arguments.back();
            s.registers[r] = s.values[static_cast<il::ValueId>(p++)] = terms_.symbol(isRest ? Kind::Object : Kind::Any);
        }
        if (steps_.rest != fn_.hasRestParam) throw Parted{"has a rest parameter where the source has none, or none where it has one"};
        // One that hands its arguments on has parameters for more of them than the source names.
        if (isGivenCount_) {
            for (; p < fn_.params.size(); ++p) s.values[static_cast<il::ValueId>(p)] = terms_.symbol();
        }
        if (p != fn_.params.size()) throw NotCovered{"parameters of its own"};
        for (const il::Block& b : fn_.blocks) {
            for (const il::Instruction& i : b.instructions) {
                if (i.op == il::Op::ImmutableAssign) refused_.insert(key(i.keyIndex));
                if (i.op == il::Op::ResolveName || i.op == il::Op::EnvGetTdz) asks_.insert(key(i.keyIndex));
                if (i.op == il::Op::CreateFunction) {
                    creates_.insert(i.calleeIndex);
                    if (module_.functions[i.calleeIndex].isGenerator && !knowsItself(b, i)) throw Parted{"makes a generator function that does not find itself"};
                }
                if (i.op == il::Op::Call && !module_.functions[i.calleeIndex].isExternal && !program_.isTopLevel(i.calleeIndex)) {
                    const ast::Node* node = program_.nodeOf(i.calleeIndex);
                    const auto* d = dynamic_cast<const ast::FunctionDecl*>(node);
                    const auto named = program_.facts().named.find(node);
                    if (d) calls_[d->name] = i.calleeIndex;
                    else if (named != program_.facts().named.end()) calls_[named->second] = i.calleeIndex;
                }
                if (i.op == il::Op::EnvGet) reads_.insert(key(i.keyIndex));
                if (i.op == il::Op::EnvGet && key(i.keyIndex) == kSuperState) {
                    unbound_.insert(i.result);
                    asks_.insert("this");
                }
                if (i.op == il::Op::GlobalGet && key(i.keyIndex) == "__bronze_direct_eval") throw NotCovered{"a direct `eval`"};
                if (i.op == il::Op::ConstF64) numbers_.insert(i.immF64);
                if (i.op == il::Op::ResolveName) resolved_.insert(key(i.keyIndex));
                if (i.op == il::Op::ResolveName && i.immI32 != 0) soft_.insert(key(i.keyIndex));
            }
        }
        findLists();
        again_ = false;
        s.registers[steps_.self] = self;
        std::vector<State> starts{s};
        if (isGivenCount_) {
            starts.push_back(s);
            starts.back().counted = State::IsCounted;
            starts.back().values[listParam] = count_;
        }
        for (State& start : starts) begin(std::move(start));
        while (!left_.empty()) {
            State next = std::move(left_.back());
            left_.pop_back();
            current_ = next.widened;
            walk(std::move(next));
            if (again_) throw Again{};
        }
        result_.verdict = JsFunctionCheck::Same;
        result_.why.clear();
    } catch (const NotCovered& n) {
        if (again_) throw Again{};
        result_.verdict = JsFunctionCheck::NotCovered;
        result_.why = n.why;
    } catch (const Parted& d) {
        if (again_) throw Again{};
        result_.verdict = current_ ? JsFunctionCheck::NotShown : JsFunctionCheck::Different;
        result_.why = d.why;
    }
}

// 10.2.1.2: sloppy code's `this` is an object.
void Comparison::begin(State s) {
    if (!fn_.isStrict && !isTop_) {
        State other = s;
        learn(other, terms_.isObject(self_), false);
        other.registers[steps_.self] = terms_.apply("sloppy this", {self_}, Kind::Object);
        left_.push_back(std::move(other));
        learn(s, terms_.isObject(self_), true);
    }
    left_.push_back(std::move(s));
}

// Of functions the parser made of one text, the one with the compiled one's name.
bool Program::find(const il::Function& fn, js_il_detail::JsFunction& js, std::string& why, const ast::Node** ofClass) const {
    std::vector<js_il_detail::JsFunction> several;
    if (js_il_detail::findJsFunction(source_, written_, fn, js, why, ofClass, &several)) return true;
    const std::string& name = fn.displayName.empty() ? fn.name : fn.displayName;
    const bool isAnonymous = name.starts_with("__anon_fn") || name == "<anonymous>";
    std::erase_if(several, [&](const js_il_detail::JsFunction& f) {
        const auto named = facts_.named.find(f.node);
        const std::string& its = named != facts_.named.end() ? named->second : f.name;
        return isAnonymous ? !its.empty() : its != name;
    });
    if (several.size() != 1) return false;
    js = several[0];
    return true;
}

const ast::Node* Program::nodeOf(uint32_t function) {
    if (nodes_.empty()) nodes_.resize(module_.functions.size());
    if (!nodes_[function]) {
        js_il_detail::JsFunction js;
        std::string why;
        const il::Function& fn = module_.functions[function];
        // A constructor's is its class.
        const ast::Node* ofClass = nullptr;
        // Of a function that can stop, only the one its callers know.
        const bool found = !fn.isExternal && !fn.isCoroutineBody() && find(fn, js, why, &ofClass);
        nodes_[function] = found ? js.node : ofClass;
    }
    return *nodes_[function];
}

std::optional<uint32_t> Program::functionOf(const ast::Node* node) {
    std::optional<uint32_t> found;
    for (uint32_t f = 0; f < module_.functions.size(); ++f) {
        if (nodeOf(f) != node) continue;
        if (found) return std::nullopt;
        found = f;
    }
    return found;
}

bool Program::isTopLevel(uint32_t function) {
    const auto* node = dynamic_cast<const ast::FunctionDecl*>(nodeOf(function));
    return node && std::any_of(source_.body.begin(), source_.body.end(), [&](const ast::StmtPtr& s) { return s.get() == node; });
}

bool Program::isOnlyTemplate(const il::Instruction& cached) {
    if (templateSites_.empty()) {
        for (const il::Function& f : module_.functions) {
            for (const il::Block& b : f.blocks) {
                for (const il::Instruction& i : b.instructions) {
                    if (i.op != il::Op::TemplateCached) continue;
                    ++templateSites_[i.immI32];
                    ++templatePlaces_[js_steps::placeOfTemplate(i.span)];
                }
            }
        }
    }
    return templateSites_[cached.immI32] == 1 && templatePlaces_[js_steps::placeOfTemplate(cached.span)] == 1;
}

// A function that can stop is compiled as two: the one its callers know starts
// the other with everything it was given, and gives what the runtime makes of
// that, a promise or a generator. A generator is given the function it is of.
Program::Done Program::starts(uint32_t index) {
    const il::Function& fn = module_.functions[index];
    const std::vector<il::Instruction>& does = fn.blocks[0].instructions;
    const il::Instruction& start = does[0];
    const il::Function& body = module_.functions[start.calleeIndex];
    if (body.blocks.empty() || !body.isCoroutineBody()) {
        Done none;
        none.check.verdict = JsFunctionCheck::Different;
        none.check.why = "starts what is not the body of such a function";
        none.check.function = index;
        none.check.name = fn.displayName.empty() ? fn.name : fn.displayName;
        return none;
    }
    Done d = of(start.calleeIndex);
    d.check.function = index;
    const auto parts = [&](const char* why) {
        if (d.check.verdict != JsFunctionCheck::NotCovered) {
            d.check.verdict = JsFunctionCheck::Different;
            d.check.why = why;
        }
        return d;
    };
    const bool makesGenerator = start.immI32 != BRONZE_ABI_CORO_ASYNC;
    if (body.coroKind != start.immI32) return parts("starts a body of another kind");
    if (body.params.size() != fn.params.size() || body.needsEnv != fn.needsEnv || body.needsThis != fn.needsThis || body.hasRestParam != fn.hasRestParam ||
        body.isStrict != fn.isStrict || start.operands.size() != fn.params.size()) {
        return parts("starts its body with other parameters");
    }
    for (size_t i = 0; i < start.operands.size(); ++i) {
        if (start.operands[i] != i) return parts("starts its body with other parameters");
    }
    if (fn.blocks.size() != 1 || does.size() != (makesGenerator ? 4u : 2u) || does.back().op != il::Op::Ret) return parts("does more than start its body");
    if (makesGenerator) {
        const il::Instruction &self = does[1], &link = does[2];
        const bool finds = fn.needsEnv ? self.op == il::Op::EnvGet && self.operands == std::vector<il::ValueId>{0} && self.envDepth == 0 && self.envIndex == 0
                                       : self.op == il::Op::FunctionRef && self.calleeIndex == index;
        if (!finds) return parts("gives its generator the prototype of another function");
        if (link.op != il::Op::Call || module_.functions[link.calleeIndex].name != "bronze_generator_adopt" ||
            link.operands != std::vector<il::ValueId>{start.result, self.result}) {
            return parts("does not give its generator a prototype");
        }
    }
    if (does.back().operands != std::vector<il::ValueId>{does[does.size() - 2].result}) return parts("does not return what it started");
    return d;
}

std::string Program::objectDiffers(const il::Function& fn, const ast::Node* node) const {
    const auto* e = dynamic_cast<const ast::FunctionExpr*>(node);
    const auto* f = dynamic_cast<const ast::FunctionDecl*>(node);
    const Elements* const elements = elementsOf(node);
    if (!e && !f && !elements) return {};  // the top level has none
    const std::vector<ast::Param>* params = e ? &e->params : f ? &f->params : nullptr;
    if (elements) {
        for (const ast::ClassMethod& m : *elements) {
            if (m.isConstructor) params = &m.fn->params;
        }
    }
    // 15.1.5 ExpectedArgumentCount: those before the first that may be left out.
    size_t length = 0;
    while (params && length < params->size() && !(*params)[length].defaultValue && !(*params)[length].isRest) ++length;
    if (fn.requiredArgs != length) return "its `length` is " + std::to_string(fn.requiredArgs) + " and not " + std::to_string(length);
    if (fn.isStrict != (e ? e->strict : f ? f->strict : true)) return fn.isStrict ? "is strict code, and sloppy in the source" : "is sloppy code, and strict in the source";
    // 10.2.5 MakeConstructor is for a class and for what `function` alone begins; a generator has a `prototype` and no more (15.5.3).
    const bool isGenerator = e ? e->isGenerator : f && f->isGenerator, isAsync = e ? e->isAsync : f && f->isAsync;
    const bool constructs = !isGenerator && !isAsync && (!e || e->kind == ast::FunctionKind::Normal || e->kind == ast::FunctionKind::ClassConstructor);
    const auto has = [&](uint32_t flag) { return (fn.fnFlags & flag) != 0; };
    if (has(BRONZE_ABI_FN_FLAG_CONSTRUCT) != constructs) return constructs ? "is no constructor" : "is a constructor, and none in the source";
    if (has(BRONZE_ABI_FN_FLAG_PROTOTYPE) != (constructs || isGenerator)) return "has a `prototype` where the source has none, or none where it has one";
    if (has(BRONZE_ABI_FN_FLAG_CLASS_CTOR) != (elements != nullptr || (e && e->kind == ast::FunctionKind::ClassConstructor))) return "is a class where the source is none, or none where it is one";
    if (has(BRONZE_ABI_FN_FLAG_GENERATOR) != isGenerator || has(BRONZE_ABI_FN_FLAG_ASYNC) != isAsync) return "says it is a generator or async where the source is not, or not where it is";
    return {};
}

std::vector<bool> Program::settled() {
    // Its name and what it needs are asked where it is made, and what that hands on where that is made.
    std::vector<bool> is(module_.functions.size(), false);
    std::vector<uint32_t> next;
    for (uint32_t i = 0; i < is.size(); ++i) {
        if (!module_.functions[i].isEntryPoint || !done_[i] || done_[i]->check.verdict != JsFunctionCheck::Same) continue;
        is[i] = true;
        next.push_back(i);
    }
    while (!next.empty()) {
        const uint32_t maker = next.back();
        next.pop_back();
        for (const uint32_t f : done_[maker]->needs.asked) {
            if (is[f]) continue;
            is[f] = true;
            next.push_back(f);
        }
    }
    return is;
}

Program::Done Program::compare(uint32_t index) {
    const il::Function& fn = module_.functions[index];
    if (!fn.blocks.empty() && !fn.blocks[0].instructions.empty() && fn.blocks[0].instructions[0].op == il::Op::CoroStart) return starts(index);
    // The body of a top level that awaits.
    const bool isTop = fn.isEntryPoint || (fn.isCoroutineBody() && std::any_of(module_.functions.begin(), module_.functions.end(), [&](const il::Function& f) {
        return f.isEntryPoint && !f.blocks.empty() && f.blocks[0].instructions[0].op == il::Op::CoroStart && f.blocks[0].instructions[0].calleeIndex == index;
    }));
    Done d;
    d.check.function = index;
    d.check.name = fn.displayName.empty() ? fn.name : fn.displayName;
    js_il_detail::JsFunction js;
    const ast::Node* ofClass = nullptr;
    const std::vector<ast::Param> none;
    std::string why;
    const auto notCovered = [&](std::string what) {
        d.check.verdict = JsFunctionCheck::NotCovered;
        d.check.why = std::move(what);
        return d;
    };
    if (isTop) {
        d.check.name = "the top level";
        if (!source_.scriptStrictness.empty()) return notCovered("scripts of more than one kind");
        js.params = &none;
        js.body = &source_.body;
    } else if (!find(fn, js, why, &ofClass)) {
        const Elements* elements = elementsOf(ofClass);
        if (!elements) return notCovered(why);
        for (const ast::ClassMethod& m : *elements) {
            if (!m.isConstructor) continue;
            js.params = &m.fn->params;
            js.body = &m.fn->body;
        }
        js.node = ofClass;
    }
    d.node = js.node;
    // What stops is compiled as what stops, in the same way.
    if (isTop) js.isAsync = fn.isCoroutineBody();
    const int wanted = js.isGenerator && js.isAsync ? BRONZE_ABI_CORO_ASYNC_GENERATOR
                       : js.isGenerator             ? BRONZE_ABI_CORO_GENERATOR
                       : js.isAsync                 ? BRONZE_ABI_CORO_ASYNC
                                                    : il::Function::kNotCoroutine;
    if (fn.coroKind != wanted) {
        d.check.verdict = JsFunctionCheck::Different;
        d.check.why = "is a generator or async where the source is not, or not where it is";
        return d;
    }
    for (const il::Param& p : fn.params) {
        if (p.type != il::Type::Dynamic) return notCovered("a parameter of a machine type");
    }
    const auto* e = dynamic_cast<const ast::FunctionExpr*>(js.node);
    const auto* f = dynamic_cast<const ast::FunctionDecl*>(js.node);
    js_steps::Source source;
    source.params = js.params;
    source.body = js.body;
    source.isTop = isTop;
    source.isAsync = js.isAsync;
    source.isGenerator = js.isGenerator;
    source.strict = isTop ? source_.strict : e ? e->strict : f ? f->strict : true;
    source.isArrow = e && e->isArrow;
    source.consoleKept = facts_.consoleKept;
    source.mathKept = module_.mathPinned;
    source.bound = &facts_.bound;
    if (const auto at = facts_.classes.find(js.node); at != facts_.classes.end()) source.classes = at->second;
    if (ofClass) {
        source.classes.push_back(elementsOf(ofClass));
        source.constructs = *isClass(ofClass) ? js_steps::Source::OfDerived : js_steps::Source::OfBase;
    }
    Steps steps;
    if (!js_steps::stepsOf(source, steps, why)) return notCovered(why);
    if (e && !e->isArrow) steps.itself = e->name;
    // First with the states that meet joined, and if that says too little, each by itself.
    for (const bool joins : {true, false}) {
        d.needs = {};
        for (size_t round = 0; round < 40; ++round) {
            d.check.states = d.check.events = 0;
            try {
                Comparison(*this, module_, fn, steps, d.needs, joins, source.isArrow, isTop, js.body, d.check).run();
            } catch (const Again&) {
                continue;
            }
            break;
        }
        if (d.check.verdict != JsFunctionCheck::NotShown) break;
    }
    return d;
}

}  // namespace bronze::check::js_compare

namespace bronze::check {

JsProgramCheck compareWithSource(const ast::Module& source, const il::Module& compiled) {
    const std::optional<il::Module> back = withLoopsBack(compiled);
    const il::Module& lowered = back ? *back : compiled;
    js_compare::Program program(source, lowered);
    JsProgramCheck all;
    for (uint32_t i = 0; i < lowered.functions.size(); ++i) {
        const il::Function& fn = lowered.functions[i];
        // A body is told of with the function that starts it.
        if (fn.isExternal || fn.isCoroutineBody() || (fn.sourceEnd == 0 && !fn.isEntryPoint)) continue;
        all.functions.push_back(program.of(i).check);
    }
    const std::vector<bool> settled = program.settled();
    for (JsFunctionCheck& f : all.functions) f.settled = settled[f.function];
    return all;
}

}  // namespace bronze::check

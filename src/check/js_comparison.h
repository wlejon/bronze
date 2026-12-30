#pragma once

// The walk of one function beside its source (js_compare.h), and the program it is of.

#include "abi/bronze_abi.h"
#include "check/js_compare.h"
#include "check/js_facts.h"
#include "check/prove_js_il_find.h"
#include "types/math_builtins.h"

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace bronze::check::js_compare {

using js_steps::Step;
using js_steps::Steps;
using js_terms::Kind;
using js_terms::Outcome;
using js_terms::Terms;

// Syntax or an instruction this does not walk.
struct NotCovered {
    std::string why;
};
// The two do different things.
struct Parted {
    std::string why;
};
// What the walk took for granted is more than it began with: it begins again.
struct Again {};

constexpr const char* kPrototype = "prototype of the class";
// The runtime's `super()` where one has given an object: it makes another, and throws after.
constexpr const char* kSuperAgain = "bronze_super_rebind";
// The slot of a derived constructor that has undefined until `super()`
// returns, and then what `this` is: arrows in it ask there.
constexpr const char* kSuperState = "%super";

constexpr size_t kMostStates = 40000;
constexpr uint32_t kMostAlone = 500;  // passes of a loop by one side only, each of which is known more of
constexpr size_t kMostSilent = 100000;  // of one side between two operations
constexpr size_t kStatesApart = 4;      // at one point of both, before they are joined

// What a function is found to need of the scopes around it.
struct Needs {
    std::map<std::string, Use> uses;
    std::map<Place, std::string> places;
    // The functions it makes in the source that compiled code has no object of,
    // and the instruction it was at when the source did.
    std::map<uint32_t, std::pair<il::BlockId, size_t>> unmade;
    // Of the functions it declares and first speaks of later (js_later.h),
    // the instructions it was at when it came to that.
    std::map<uint32_t, std::set<std::pair<il::BlockId, size_t>>> reached;
    // The functions made here, whose needs were asked of the scopes here.
    std::set<uint32_t> asked;
};

// What one side comes to when it goes on alone.
struct Stop {
    enum What { Operation, Question, Returns, Throws, LoopHead } what = LoopHead;
    std::string name;
    std::vector<Term> args;
    Kind gives = Kind::Any;
    bool squares = false, negates = false;
    Term condition = kNoTerm;            // of a question
    Term value = kNoTerm;                // returned or thrown
    uint32_t function = UINT32_MAX;      // of a closure, compiled
    const ast::Node* node = nullptr;     // of a closure, in the source
    Term scope = kNoTerm;                // of a closure, or of a function called by itself
    uint32_t scopeUp = 0;                // or the one so many links up from it, out of here
};

// The functions of a module, each compared once, those inside before the one they are made in.
class Program {
public:
    Program(const ast::Module& source, const il::Module& module) : source_(source), module_(module), done_(module.functions.size()), facts_(factsOf(source)), written_(source) {}

    struct Done {
        JsFunctionCheck check;
        Needs needs;
        const ast::Node* node = nullptr;
    };
    const Done& of(uint32_t index) {
        if (done_[index]) return *done_[index];
        // No source has a function in itself.
        if (!running_.insert(index).second) throw Parted{"makes a function it is itself in"};
        try {
            Done d = compare(index);
            if (d.check.verdict == JsFunctionCheck::Same) {
                if (std::string why = objectDiffers(module_.functions[index], d.node); !why.empty()) {
                    d.check.verdict = JsFunctionCheck::Different;
                    d.check.why = std::move(why);
                }
            }
            done_[index] = std::move(d);
        } catch (...) {
            running_.erase(index);
            throw;
        }
        running_.erase(index);
        return *done_[index];
    }
    // Of each function whether it was made by one that is the same as its source, and so on up to the top level.
    // Every one has been compared by then.
    std::vector<bool> settled();
    const SourceFacts& facts() const { return facts_; }
    // The compiled function made from `node`, none if there is not exactly one.
    std::optional<uint32_t> functionOf(const ast::Node* node);
    const ast::Node* nodeOf(uint32_t function);
    bool isTopLevel(uint32_t function);
    // Whether nothing else in the program asks for the same template object, or for one of the same place.
    bool isOnlyTemplate(const il::Instruction& cached);

private:
    Done compare(uint32_t index);
    Done starts(uint32_t index);
    // What an object of the function says of itself that one of the source does not, or nothing.
    std::string objectDiffers(const il::Function& fn, const ast::Node* node) const;
    bool find(const il::Function& fn, js_il_detail::JsFunction& js, std::string& why, const ast::Node** ofClass) const;

    const ast::Module& source_;
    const il::Module& module_;
    std::vector<std::optional<Done>> done_;
    std::set<uint32_t> running_;  // those being compared, each made in the one before
    const SourceFacts facts_;
    const js_il_detail::FunctionsByText written_;
    std::vector<std::optional<const ast::Node*>> nodes_;
    std::map<int32_t, size_t> templateSites_;  // how often each is asked for
    std::map<std::string, size_t> templatePlaces_;
};

class Comparison {
public:
    Comparison(Program& program, const il::Module& module, const il::Function& fn, const Steps& steps, Needs& needs, bool joins,
               bool isArrow, bool isTop, const Body* body, JsFunctionCheck& result)
        : program_(program), module_(module), fn_(fn), steps_(steps), needs_(needs), joins_(joins), isArrow_(isArrow), result_(result), live_(steps, fn),
          isTop_(isTop), body_(body) {}

    void run();

private:
    [[noreturn]] void part(const State& s, const std::string& why) {
        (void)s;
        throw Parted{why};
    }
    const std::string& key(uint32_t index) const { return module_.keyConstants.at(index); }

    // -- bindings outside -----------------------------------------------------
    Use& use(const std::string& name) { return needs_.uses[name]; }
    template <class Set>
    void need(const std::string& name, Set&& set) {
        Use& u = needs_.uses[name];
        const Use was = u;
        set(u);
        if (!(u == was)) again_ = true;
    }
    void place(const Place& p, const std::string& name) {
        needs_.uses.try_emplace(name);
        const auto [at, fresh] = needs_.places.try_emplace(p, name);
        if (!fresh && at->second != name) throw Parted{"one place outside is both `" + at->second + "` and `" + name + "`"};
    }
    Term outside(const State& s, const std::string& name) {
        return outsideValue(terms_, name, use(name).fixed ? terms_.undefined() : s.epoch);
    }
    // Whether it is still without a value, a question unless that is ruled out.
    Term isEmpty(Term v) {
        if (!terms_.isApply(v, "outside")) return terms_.boolean(false);
        if (use(terms_[terms_[v].of[0]].text).initialized) return terms_.boolean(false);
        return terms_.apply("empty", {v}, Kind::Boolean);
    }
    // Where the compiled function never asks, it takes for granted that there is a value.
    void unasked(const std::string& name) {
        if (!asks_.contains(name)) need(name, [](Use& u) { u.initialized = true; });
    }
    // Where it never reads the binding: the number a `const` of the name around it is. That may be in what it has another number for.
    void takesForNumber(const std::string& name) {
        const std::set<double>* const all = reads_.contains(name) ? nullptr : program_.facts().numbersAround(body_, name);
        if (!all) return;
        for (const double n : *all) {
            if (numbers_.contains(n) || (all->size() == 1 && !asks_.contains(name))) return need(name, [&](Use& u) { u.number = n; });
        }
    }
    Term functionItself(uint32_t f) { return terms_.apply("function", {terms_.number(f)}, Kind::Object); }
    // What a binding outside with a value holds: a number, if that is taken for granted of it.
    Term inIt(const std::string& name, Term held) {
        const Use& u = use(name);
        if (u.function && terms_.isApply(held, "outside")) return functionItself(*u.function);
        return u.number && terms_.isApply(held, "outside") ? terms_.number(*u.number) : held;
    }
    // -- classes made here --------------------------------------------------------
    // The class `t` is, or whose `prototype` it is, and whether it is the class itself; none made here.
    std::optional<std::pair<Term, bool>> classOf(Term t) const {
        const bool isPrototype = terms_.isApply(t, kPrototype);
        const Term c = isPrototype ? terms_[t].of[0] : t;
        const auto at = made_.find(c);
        if (at == made_.end() || at->second.of == Made::NoClass) return std::nullopt;
        return std::pair{c, !isPrototype};
    }
    Term isExtended(Term c) { return terms_.apply("extended", {c}, Kind::Boolean); }
    Term isKey(Term t) { return terms_.apply("is a key", {t}, Kind::Boolean); }
    // Whether making a property key of it runs no code.
    bool isKeyAlready(const State& s, Term t) {
        const Kind k = terms_.kind(t);
        return (k != Kind::Any && k != Kind::Object) || s.facts.contains(isKey(t));
    }
    // What an operation on a class made here does, which no other code has a
    // hold of until it is whole.
    struct Effect {
        bool throws = false;
        bool runs = false;           // code, which may read and write anything out in the world
        std::vector<Term> escapes;   // what it gives to the world
    };
    Effect effectOf(const State& s, const Stop& a) {
        const auto of = a.args.empty() ? std::nullopt : classOf(a.args[0]);
        const auto mayBePrototype = [&](Term key) {
            return !terms_.isConstant(key) || terms_.kind(key) != Kind::String || terms_[key].text == "prototype";
        };
        if (of && (a.name == "define method" || a.name == "define accessor")) {
            const bool runs = !isKeyAlready(s, a.args[1]);
            return {runs || (of->second && mayBePrototype(a.args[1])), runs, {a.args[1]}};
        }
        if (of && a.name == "define" && isKeyAlready(s, a.args[1])) return {true, false, {a.args[2]}};
        if (of && a.name == "extend class") {
            // Of another class made here there is only its `prototype` to read, which is an object.
            const auto base = classOf(a.args[1]);
            const bool known = base && base->second && (made_.at(base->first).of == Made::Class || s.facts.contains(isExtended(base->first)));
            return known ? Effect{} : Effect{true, true, {a.args[1]}};
        }
        if (a.name == "name function") return {};  // of a new function, whose `name` nothing has touched (10.2.9)
        // A throw it is resumed with is one of the ways it is resumed.
        if (a.name.starts_with("suspend ")) return {false, true, a.args};
        if (a.name == "private get" || a.name == "has private") return {true, false, {}};
        if (a.name == "private set" || a.name == "private add") return {true, false, {a.args[2]}};
        return {mayThrow(a.name), runsCode(a.name), onlyMakes(a.name) ? std::vector<Term>{} : a.args};
    }

    // Math is frozen, and so is the binding: what it holds is always the same.
    Outcome perform(const State& s, std::string_view name, const std::vector<Term>& args) {
        // A class's `prototype` can be neither written nor deleted, once `extends` has made it.
        if (name == "get" && terms_.isConstant(args[1]) && terms_.kind(args[1]) == Kind::String && terms_[args[1]].text == "prototype") {
            if (const auto c = classOf(args[0]); c && c->second) {
                if (made_.at(c->first).of == Made::Extending && !s.facts.contains(isExtended(c->first))) {
                    throw NotCovered{"a class's `prototype` read before what it extends is known"};
                }
                Outcome o;
                o.value = terms_.apply(kPrototype, {c->first}, Kind::Object);
                return o;
            }
        }
        if (name == "get" && args[0] == list_ && isCounted(s) && args[1] == terms_.string("length")) {
            Outcome o;
            o.value = count_;
            return o;
        }
        if (name == "get" && module_.mathPinned && args[0] == outsideValue(terms_, "Math", terms_.undefined())) {
            Outcome o;
            if (terms_.isConstant(args[1]) && terms_.kind(args[1]) == Kind::String) {
                if (const auto n = types::mathValueProperty(terms_[args[1]].text)) {
                    o.value = terms_.number(*n);
                    return o;
                }
            }
            o.value = terms_.apply("get", args, Kind::Any);
            return o;
        }
        if (name == "get" && module_.numberPinned && terms_.isApply(args[0], "outside") && terms_.isConstant(args[1]) &&
            terms_.kind(args[1]) == Kind::String && terms_[terms_[args[0]].of[0]].text == "Number") {
            if (const auto n = types::numberValueProperty(terms_[args[1]].text)) {
                if (program_.facts().bound.contains("Number")) throw NotCovered{"`Number` where the program binds the name too"};
                Outcome o;
                o.value = terms_.number(*n);
                return o;
            }
        }
        return terms_.perform(name, args);
    }
    // -- `arguments` ---------------------------------------------------------------
    // A function that only reads them is given their number in place of the
    // list, where they are no more than its parameters.
    bool isCounted(const State& s) const {
        // Who has the list may change it, and one made after is another.
        if (s.counted == State::IsGivenAway) throw NotCovered{"`arguments` used again after it was given away, where each use makes it"};
        return s.counted == State::IsCounted;
    }
    bool areParameters(const il::Instruction& i, size_t from) const;
    size_t listMadeAt(const State& s) const;
    std::optional<std::string> templateAt(const State& s) const;
    Term referenceError(const std::string& name) { return terms_.apply("ReferenceError", {terms_.string(name)}, Kind::Object); }
    Term immutableError(const std::string& name) { return terms_.apply("TypeError", {terms_.string(name)}, Kind::Object); }

    std::optional<bool> known(const State& s, Term condition) const {
        if (terms_.isTrue(condition)) return true;
        if (terms_.isFalse(condition)) return false;
        bool turned = false;
        if (terms_.isApply(condition, "not")) {
            condition = terms_[condition].of[0];
            turned = true;
        }
        const auto at = s.facts.find(condition);
        if (at == s.facts.end()) return std::nullopt;
        return at->second != turned;
    }
    void learn(State& s, Term condition, bool holds) {
        if (terms_.isApply(condition, "not")) {
            condition = terms_[condition].of[0];
            holds = !holds;
        }
        s.facts[condition] = holds;
        // A binding of a scope with a value keeps one. One of the global object can go.
        if (!holds && terms_.isApply(condition, "empty")) {
            const std::string name = terms_[terms_[terms_[condition].of[0]].of[0]].text;
            if ((name == "this" || program_.facts().bound.contains(name)) && !resolved_.contains(name)) s.facts[terms_.apply("empty", {terms_.string(name)}, Kind::Boolean)] = false;
        }
    }
    bool hasValue(const State& s, const std::string& name) {
        return s.facts.contains(terms_.apply("empty", {terms_.string(name)}, Kind::Boolean));
    }

    // -- the standard's steps ---------------------------------------------------
    Term in(const State& s, const Step& step, size_t i) const {
        const auto at = s.registers.find(step.in[i]);
        if (at == s.registers.end()) throw NotCovered{"a value of the source used before it is made"};
        return at->second;
    }
    // False: out of the function.
    bool sourceThrows(State& s, Term value) {
        const Step& step = steps_.steps[s.at];
        if (step.handler == js_steps::kNone) return false;
        s.registers[step.thrown] = value;
        s.at = step.handler;
        s.sourcePasses = false;
        return true;
    }
    void sourceGoesOn(State& s, js_steps::At to) {
        s.at = to;
        s.sourcePasses = false;
    }
    std::optional<Stop> sourceStep(State& s);
    static Stop threw(Term value) {
        Stop stop;
        stop.what = Stop::Throws;
        stop.value = value;
        return stop;
    }
    Stop source(State& s) {
        if (s.sourceThrew != kNoTerm) return threw(s.sourceThrew);
        for (size_t i = 0; i < kMostSilent; ++i) {
            if (auto stop = sourceStep(s)) return *stop;
        }
        throw NotCovered{"too many steps between two operations"};
    }

    // -- the compiled function ---------------------------------------------------
    Term value(const State& s, il::ValueId v) const {
        const auto at = s.values.find(v);
        if (at == s.values.end()) throw Parted{"a compiled value is used before it is made: %" + std::to_string(v)};
        return at->second;
    }
    void enter(State& s, const il::BlockTarget& to) {
        const il::Block& b = fn_.blocks[to.block];
        std::vector<Term> args;
        for (const il::ValueId a : to.args) args.push_back(value(s, a));
        for (size_t i = 0; i < args.size(); ++i) s.values[b.params[i].id] = args[i];
        s.block = to.block;
        s.instruction = 0;
        s.compiledPasses = false;
    }
    bool compiledThrows(State& s, Term value) {
        const il::BlockId handler = fn_.blocks[s.block].handler;
        s.phase = 0;
        s.held = kNoTerm;
        if (handler == il::kNoBlock) return false;
        s.block = handler;
        s.instruction = 0;
        s.thrown = value;
        s.compiledPasses = false;
        return true;
    }
    // Where the slot of the record `up` links from `env` is.
    struct Found {
        Term record = kNoTerm;  // one made here
        uint32_t slot = 0;
        std::string name;  // or a binding outside
        Place place;
    };
    Found slot(State& s, const il::Instruction& i, Term env) {
        uint32_t up = i.envDepth;
        for (;;) {
            const auto r = s.compiled.find(env);
            if (r == s.compiled.end()) break;
            if (up == 0) {
                if (i.envIndex >= r->second.slots.size()) throw Parted{"a slot past the end of its record"};
                return {env, i.envIndex, {}, {}};
            }
            --up;
            env = r->second.parent;
        }
        Found f;
        if (env == closure_) f.place.of = Place::Closure;
        else if (env == moduleRecord_) f.place.of = Place::Module;
        else throw Parted{"a slot of what is no record"};
        f.place.up = up;
        f.place.slot = f.slot = i.envIndex;
        f.name = key(i.keyIndex);
        place(f.place, f.name);
        return f;
    }
    Term outsideCompiled(const State& s, const Found& f) {
        const auto at = s.compiledOutside.find(f.place);
        return at != s.compiledOutside.end() ? at->second : outside(s, f.name);
    }
    std::optional<Stop> compiledStep(State& s);
    std::optional<Stop> performs(State& s, const il::Instruction& i, std::string_view name, std::vector<Term> args);
    Stop compiled(State& s) {
        if (s.compiledThrew != kNoTerm) return threw(s.compiledThrew);
        for (size_t i = 0; i < kMostSilent; ++i) {
            if (auto stop = compiledStep(s)) return *stop;
        }
        throw NotCovered{"too many instructions between two operations"};
    }

    // -- both ----------------------------------------------------------------------
    bool same(Term a, Term b) const { return a == b; }
    static bool runsCode(const std::string& name) { return mayThrow(name) && name != "join"; }
    static bool onlyMakes(const std::string& name) { return name == "closure" || name.starts_with("array") || name.starts_with("object"); }
    static bool onlyAsks(const std::string& name) { return name.starts_with("is ") || name == "iterator value" || name == "prototype of home"; }
    static bool mayThrow(const std::string& name) { return !onlyMakes(name) && !onlyAsks(name) && !name.starts_with("print"); }
    // Known of an iterator once a step of it has thrown, or it was closed: closing it does nothing then.
    Term isDone(Term iterator) { return terms_.apply("done", {iterator}, Kind::Boolean); }
    bool closesNothing(const State& s, std::string_view name, const std::vector<Term>& args) {
        return closes(name) && s.facts.contains(isDone(args[0]));
    }
    static bool closes(std::string_view name) { return name.starts_with("iterator close") || name.starts_with("async iterator close"); }
    void escape(State& s, Term v);
    void escapeAll(State& s);
    void sharedAgree(State& s, const char* when);
    void codeRan(State& s);
    void closureMade(State& s, const Stop& a, uint32_t function, Term scope, Term made);
    bool madeEarly(State& s, const Stop& a);
    void checkConstant(State& s, const std::string& name, const Use& u, bool constant);
    void makeEarly(State& s, const Stop& b);
    bool neverMade(State& s, const Stop& a);
    void holds(Term object, const std::vector<Term>& with);
    std::string shown(const Stop& x);  // an operation
    void operation(State s, const Stop& a, const Stop& b);
    void ends(State& s, const Stop& a, const Stop& b);
    void goOn(State s);
    void walk(State s);
    void begin(State s);
    void findLists();
    // The binding of the standard's a slot is held to.
    static const std::string& standsFor(const std::string& slot) {
        static const std::string self = "this";
        return slot == kSuperState ? self : slot;
    }
    // Puts what the list at the end of `args` has there in its place. False if it is none.
    bool unpack(const State& s, std::vector<Term>& args) const {
        const auto list = s.lists.find(args.back());
        if (list == s.lists.end()) return false;
        args.pop_back();
        args.insert(args.end(), list->second.begin(), list->second.end());
        return true;
    }

    using Point = std::tuple<js_steps::At, il::BlockId, size_t, uint32_t, State::Counted, bool, bool, Term, Term>;
    Point pointOf(const State& s) const {
        return {s.at, s.block, s.instruction, s.phase, s.counted,s.sourceThrew != kNoTerm, s.compiledThrew != kNoTerm, s.sourceResumed, s.compiledResumed};
    }
    // The ways a function goes on after a suspension.
    std::vector<uint32_t> resumptions(const State& s, const Stop& a) {
        if (a.name == "suspend start") return {BRONZE_ABI_RESUME_NEXT};
        if (a.name != "suspend await") return {BRONZE_ABI_RESUME_NEXT, BRONZE_ABI_RESUME_THROW, BRONZE_ABI_RESUME_RETURN};
        if (s.facts.contains(neverFails(a.args[0]))) return {BRONZE_ABI_RESUME_NEXT};
        return {BRONZE_ABI_RESUME_NEXT, BRONZE_ABI_RESUME_THROW};
    }
    // Of what quietly closing an async iterator gives to wait for.
    Term neverFails(Term promise) { return terms_.apply("never fails", {promise}, Kind::Boolean); }
    // Whether the state goes on, or what it does was walked already.
    bool isNew(State& s, bool atLoop);

    Program& program_;
    const il::Module& module_;
    const il::Function& fn_;
    const Steps& steps_;
    Needs& needs_;
    bool joins_;
    bool isArrow_;
    JsFunctionCheck& result_;
    Terms terms_;
    Liveness live_;
    MadeFunctions made_;
    std::set<std::string> reads_;    // names it reads a binding of
    std::map<std::string, uint32_t> calls_;  // names of functions of an inner scope it calls as what they are
    std::set<uint32_t> creates_;             // the functions it makes function objects of
    std::set<double> numbers_;       // the numbers it has in it
    bool again_ = false;
    bool current_ = false;            // the state walked stands for more than were met
    std::set<std::string> refused_;  // names a write of is compiled to throw
    std::set<std::string> asks_;     // names it asks a value of before it reads them
    std::set<std::string> resolved_;  // names it looks up on the global object
    std::set<std::string> soft_;     // names `typeof` is compiled to ask for
    // The arrays compiled code only passes arguments in: each is appended to,
    // one value at a time, and then given to a call that takes them out.
    std::set<il::ValueId> lists_;
    // The reads of kSuperState.
    std::set<il::ValueId> unbound_;
    Term scope_ = kNoTerm;
    const bool isTop_;  // the statements of the module
    const Body* const body_;  // as the source has it, of a class's constructor too
    Term self_ = kNoTerm;       // the receiver it is called with
    Term newTarget_ = kNoTerm;
    Term list_ = kNoTerm;   // `arguments`
    Term count_ = kNoTerm;  // how many there are
    const bool isGivenCount_ = fn_.argumentsIsCount;
    Term closure_ = kNoTerm;
    Term moduleRecord_ = kNoTerm;
    std::map<Point, std::vector<State>> walked_;
    std::vector<State> left_;
};

}  // namespace bronze::check::js_compare

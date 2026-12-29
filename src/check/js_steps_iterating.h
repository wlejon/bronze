#pragma once

// The steps of what goes through values: `for`-`of`, `for`-`in` and patterns.
//
// An iterator here is a record as the standard has one, with whether it is
// done: a step of one that is done gives nothing, and closing one does nothing.
// A step that fails leaves it done, so nothing closes it then.
//
// Three things are written as the runtime has them, not as the standard does,
// where the standard's steps come to the same: a plain array and a typed array
// as it was made are gone through by index, asking for the length each time;
// a short pattern reads the elements of a dense array at once; and the keys of
// a `for`-`in` are listed first, and each asked for again before its turn if
// anything was removed since.

#include "check/js_steps_suspending.h"

#include "ast/queries.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace bronze::check::js_steps {

class Iterating : protected Suspending {
protected:
    using Suspending::Suspending;
    ~Iterating() = default;

    // A property reference (6.2.5): what it is of, and its key.
    struct Reference {
        Reg base = kNone;
        Reg key = kNone;
        Reg receiver = kNone;     // of `super.x`: `this`, where `base` is where the search starts
        std::string privateName;  // `#x`, where there is no key
    };
    virtual Reg named(const ast::Expr& e, const std::string& name) = 0;
    virtual Reference reference(const ast::Expr& e) = 0;
    virtual void write(const Reference& r, Reg v) = 0;
    virtual bool isGlobal(const std::string& name) = 0;

    // -- scopes -------------------------------------------------------------------
    Reg record(std::vector<std::string> names, std::vector<bool> immutable) {
        Step s;
        s.what = Do::NewRecord;
        s.in = {scope_};
        s.names = std::move(names);
        s.immutable = std::move(immutable);
        s.out = reg();
        const Reg out = s.out;
        add(std::move(s));
        return out;
    }
    void initialize(const std::string& name, Reg value) { give2Text(Do::Initialize, {scope_, value}, name); }
    void give2Text(Do what, std::vector<Reg> in, const std::string& text) {
        Step s;
        s.what = what;
        s.in = std::move(in);
        s.text = text;
        add(std::move(s));
    }

    // Goes on after a statement, if any way leads there.
    void reach(Place& after) {
        if (open_ || !after.from.empty()) here(after);
    }
    // A step that throws land on, whose way on is `place`'s. Nothing falls into it.
    At landing(Place& place) {
        const auto loose = std::exchange(loose_, {});
        const bool was = std::exchange(open_, true);
        const At at = static_cast<At>(out_.steps.size());
        go(place);
        open_ = was;
        loose_ = loose;
        return at;
    }
    Reg number(double n) { return literal(Literal::Number, {}, n); }

    // -- patterns -------------------------------------------------------------------
    // What a pattern's names are: bindings of the scope it is in without a value
    // yet, or whatever the name finds.
    enum class Into { New, Var, Assigned };

    void pattern(const ast::BindingPattern& p, Reg from, Into into) {
        const Reg checked = perform(p.isObject ? "check for an object pattern" : "check for an array pattern", {from});
        if (p.isObject) objectPattern(p, checked, into);
        else arrayPattern(p, checked, into);
    }
    void bind(const std::string& name, Reg v, Into into) {
        if (into == Into::New) initialize(name, v);
        else give2Text(Do::Write, {scope_, v}, name);
    }
    // 8.6.3 and 13.15.5.6: the default, and where the value goes.
    void element(const ast::PatternElement& e, Reg given, const Reference& target, Into into) {
        Reg v = given;
        if (e.defaultValue) {
            v = reg();
            moveTo(v, given);
            const At is = test(give(Do::IsUndefined, {given}));
            Place on;
            moveTo(v, e.pattern || e.name.empty() ? value(*e.defaultValue) : named(*e.defaultValue, e.name));
            go(on);
            otherwise(is);
            here(on);
        }
        if (e.pattern) pattern(*e.pattern, v, into);
        else if (e.target) write(target, v);
        else if (!e.name.empty()) bind(e.name, v, into);
    }
    Reference targetOf(const ast::PatternElement& e) {
        if (!e.target) return {};
        if (!dynamic_cast<const ast::MemberAccess*>(e.target.get()) && !dynamic_cast<const ast::IndexAccess*>(e.target.get())) {
            throw Unsupported{"a pattern with a target of another kind"};
        }
        return reference(*e.target);
    }

    void objectPattern(const ast::BindingPattern& p, Reg from, Into into) {
        const bool hasRest = !p.elements.empty() && p.elements.back().isRest;
        const Reg taken = hasRest ? perform("array", {}) : kNone;
        for (const ast::PatternElement& e : p.elements) {
            if (e.isRest) {
                const Reference target = targetOf(e);
                element(e, perform("rest of", {from, taken}), target, into);
                break;
            }
            const Reg key = e.keyExpr ? perform("to property key", {from, value(*e.keyExpr)}) : string(e.key);
            if (hasRest) perform("append", {taken, key});
            const Reference target = targetOf(e);
            element(e, perform("get", {from, key}), target, into);
        }
    }

    // Whether evaluating it is seen by nothing.
    static bool doesNothing(const ast::Expr& e) {
        if (const auto* a = dynamic_cast<const ast::ArrayLit*>(&e)) return a->elements.empty();
        if (const auto* o = dynamic_cast<const ast::ObjectLit*>(&e)) return o->props.empty();
        return dynamic_cast<const ast::NumberLit*>(&e) || dynamic_cast<const ast::StringLit*>(&e) || dynamic_cast<const ast::BoolLit*>(&e) ||
               dynamic_cast<const ast::NullLit*>(&e) || dynamic_cast<const ast::UndefinedLit*>(&e) || dynamic_cast<const ast::FunctionExpr*>(&e);
    }
    // Whether nothing between two steps can change an array's elements.
    static bool readsAtOnce(const ast::BindingPattern& p, Into into) {
        return !p.elements.empty() && p.elements.size() <= 8 && std::all_of(p.elements.begin(), p.elements.end(), [&](const ast::PatternElement& e) {
            if (e.isRest || e.target) return false;
            if (into == Into::Assigned && (e.pattern || e.defaultValue || e.name.empty())) return false;
            return !e.defaultValue || doesNothing(*e.defaultValue);
        });
    }

    void arrayPattern(const ast::BindingPattern& p, Reg from, Into into) {
        const Reg iterator = reg();
        std::vector<Reg> read;
        Reg wasRead = kNone;
        if (readsAtOnce(p, into)) {
            wasRead = reg();
            for (size_t i = 0; i < p.elements.size(); ++i) read.push_back(reg());
            Place ready;
            const auto readAll = [&](Reg asked) {
                const At is = test(asked);
                for (size_t i = 0; i < read.size(); ++i) moveTo(read[i], perform("get", {from, string(std::to_string(i))}));
                moveTo(iterator, literal(Literal::Undefined));
                moveTo(wasRead, literal(Literal::True));
                go(ready);
                otherwise(is);
            };
            readAll(perform("is a dense array to", {from, number(static_cast<double>(read.size() - 1))}));
            readAll(perform("is a Float32Array as made", {from}));
            moveTo(iterator, perform("iterate", {from}));
            for (const Reg r : read) moveTo(r, literal(Literal::Undefined));
            moveTo(wasRead, literal(Literal::False));
            here(ready);
        } else {
            moveTo(iterator, perform("iterate", {from}));
        }
        // 8.6.2 step 4: whatever fails but the iterator itself closes it.
        const Context outer = context();
        Place threw, bound;
        const Reg pending = reg();
        const At land = landing(threw);
        const auto guarded = [&](bool is) {
            handler_ = is ? land : outer.handler;
            thrown_ = is ? pending : outer.thrown;
        };
        // So does a generator told to return from a `yield` in here.
        Around closes;
        closes.kind = Around::Close;
        closes.iterator = iterator;
        closes.unless = wasRead;
        push(std::move(closes));
        bool drained = false;
        for (size_t i = 0; i < p.elements.size(); ++i) {
            const ast::PatternElement& e = p.elements[i];
            guarded(true);
            const Reference target = targetOf(e);
            const Reg v = reg();
            guarded(false);
            Place stepped;
            if (wasRead != kNone) {
                const At is = test(wasRead);
                moveTo(v, read[i]);
                go(stepped);
                otherwise(is);
            }
            if (e.isRest) {
                moveTo(v, perform("iterator rest", {iterator}));
                drained = true;
            } else if (e.name.empty() && !e.pattern && !e.target) {
                // An elision: the value there is not read.
                moveTo(v, perform("iterator skip", {iterator}));
            } else {
                perform("iterator step", {iterator});
                moveTo(v, perform("iterator value", {iterator}));
            }
            here(stepped);
            guarded(true);
            element(e, v, target, into);
        }
        guarded(false);
        pop();
        go(bound);
        here(threw);
        closeIterator(iterator, wasRead, true);
        give2(Do::Throw, {pending});
        here(bound);
        if (!drained) closeIterator(iterator, wasRead, false);
    }

    // -- loops ----------------------------------------------------------------------
    // The names a loop's head declares, for each pass anew.
    template <class Loop>
    static std::vector<std::string> headNames(const Loop& f) {
        if (!f.isConst && !f.isLet) return {};
        return f.pattern ? ast::patternBoundNames(*f.pattern) : std::vector<std::string>{f.name};
    }
    // 14.7.5.6 step 2: what is gone through is evaluated where those names are
    // bound already, and have no value.
    template <class Loop>
    Reg subject(const Loop& f, const std::function<Reg()>& evaluate) {
        const Reg was = scope_;
        const std::vector<std::string> names = headNames(f);
        if (!names.empty()) scope_ = record(names, std::vector<bool>(names.size(), f.isConst));
        const Reg v = evaluate();
        scope_ = was;
        return v;
    }

    void forOf(const std::vector<std::string>& labels, const ast::ForOfStmt& f) {
        if (f.isUsing || f.isAwaitUsing) throw Unsupported{"`using` in a loop"};
        if (f.isAwait) return forAwait(labels, f);
        // The keys of `Object.keys(o)` go no further than the loop.
        const auto* call = dynamic_cast<const ast::Call*>(f.iterable.get());
        const auto* m = call ? dynamic_cast<const ast::MemberAccess*>(call->callee.get()) : nullptr;
        const auto* of = m ? dynamic_cast<const ast::Ident*>(m->object.get()) : nullptr;
        const bool keys = of && of->name == "Object" && m->property == "keys" && !m->optional && !call->optional && call->args.size() == 1 &&
                          !dynamic_cast<const ast::SpreadElement*>(call->args[0].get()) && isGlobal("Object");
        const Reg from = subject(f, [&] {
            if (!keys) return value(*f.iterable);
            const Reg object = value(*of);
            const Reg argument = value(*call->args[0]);
            return perform("own keys to visit", {argument, object});
        });
        through(labels, f, from, kNone, kNone);
    }
    void forIn(const std::vector<std::string>& labels, const ast::ForInStmt& f) {
        const Reg object = subject(f, [&] { return value(*f.object); });
        const Reg keys = perform("keys to visit", {object});
        const Reg mark = perform("removals before", {keys});
        through(labels, f, keys, object, mark);
    }

    // One pass of a loop, with the value `v`: whatever throws goes to `land`.
    template <class Loop>
    void pass(const std::vector<std::string>& labels, const Loop& f, Reg v, Around closes, Place& after, Place& again, At land, Reg pending,
              const std::function<void()>& first) {
        Around target;
        target.labels = labels;
        target.isLoop = target.breaks = target.closes = true;
        target.after = &after;
        target.again = &again;
        push(std::move(target));
        push(std::move(closes));
        handler_ = land;
        thrown_ = pending;
        first();
        const std::vector<std::string> names = headNames(f);
        if (!names.empty()) scope_ = record(names, std::vector<bool>(names.size(), f.isConst));
        const Into into = names.empty() ? Into::Assigned : Into::New;
        if (f.pattern) pattern(*f.pattern, v, into);
        else bind(f.name, v, into);
        block(f.body);
        pop();
        pop();
    }

    // 14.7.5.7 of an async iterator. One whose own step fails is not closed.
    void forAwait(const std::vector<std::string>& labels, const ast::ForOfStmt& f) {
        const Reg iterator = perform("async iterate", {subject(f, [&] { return value(*f.iterable); })});
        const Context outer = context();
        Place top, again, after, threw;
        const Reg pending = reg();
        const At land = landing(threw);
        here(top, true);
        const Reg result = awaitedResult(perform("async iterator next", {iterator}));
        const At done = test(perform("to boolean", {ofResult(result, "done")}));
        go(after);
        otherwise(done);
        const Reg v = ofResult(result, "value");
        Around closes;
        closes.kind = Around::Close;
        closes.iterator = iterator;
        closes.isAsync = true;
        pass(labels, f, v, std::move(closes), after, again, land, pending, [] {});
        restore(outer);
        if (open_ || !again.from.empty()) {
            here(again);
            go(top);
        }
        here(threw);
        closeAsync(iterator, true);
        give2(Do::Throw, {pending});
        here(after);
    }

    // 14.7.5.7, of the values of `from`. `object` and `mark` are of a `for`-`in`.
    template <class Loop>
    void through(const std::vector<std::string>& labels, const Loop& f, Reg from, Reg object, Reg mark) {
        const bool ofKeys = object != kNone;
        const Reg byIndex = reg(), isView = reg(), iterator = reg(), index = reg();
        Place begins;
        const auto begin = [&](Reg indexed, Reg view, Reg record) {
            moveTo(iterator, record);
            moveTo(byIndex, indexed);
            moveTo(isView, view);
            go(begins);
        };
        const Reg plain = perform("is a plain array", {from});
        const At isPlain = test(plain);
        begin(ofKeys ? plain : literal(Literal::True), literal(Literal::False), literal(Literal::Undefined));
        otherwise(isPlain);
        if (!ofKeys) {
            const At is = test(perform("is a typed array as made", {from}));
            begin(literal(Literal::True), literal(Literal::True), literal(Literal::Undefined));
            otherwise(is);
        }
        begin(ofKeys ? plain : literal(Literal::False), literal(Literal::False), perform("iterate", {from}));
        here(begins);
        moveTo(index, number(0));

        const auto length = [&] { return perform("to number", {perform("get", {from, string("length")})}); };
        const auto position = [&] { return perform(">>>", {index, number(0)}); };
        // Goes one way by index and the other by the iterator, to one value.
        const auto either = [&](const std::function<Reg()>& indexed, const std::function<Reg()>& iterated) {
            const Reg out = reg();
            Place on;
            const At is = test(byIndex);
            moveTo(out, indexed());
            go(on);
            otherwise(is);
            moveTo(out, iterated());
            here(on);
            return out;
        };

        const Context outer = context();
        Place top, again, after, threw;
        const Reg pending = reg();
        const At land = landing(threw);
        here(top, true);
        const At leaves = test(either([&] {
            const Reg n = length();
            return perform("<", {position(), n});
        }, [&] { return perform("iterator step", {iterator}); }));
        const Reg v = either([&] { return perform("get", {from, position()}); }, [&] { return perform("iterator value", {iterator}); });

        Around closes;
        closes.kind = Around::Close;
        closes.iterator = iterator;
        closes.unless = byIndex;
        pass(labels, f, v, std::move(closes), after, again, land, pending, [&] {
            if (!ofKeys) return;
            Place visits;
            const At same = test(perform("is without removals since", {mark}));
            go(visits);
            otherwise(same);
            const At there = test(perform("still has", {object, v}));
            go(visits);
            otherwise(there);
            go(again);
            here(visits);
        });
        restore(outer);
        if (open_ || !again.from.empty()) {
            here(again);
            moveTo(index, perform("+", {index, number(1)}));
            go(top);
        }
        here(threw);
        closeIterator(iterator, byIndex, true);
        give2(Do::Throw, {pending});

        otherwise(leaves);
        if (!ofKeys) {
            // A step past the end of a view that lost its buffer throws (23.1.5.1).
            const At is = test(isView);
            const At none = test(perform("===", {length(), number(0)}));
            perform("iterator step", {perform("iterate", {from})});
            go(after);
            otherwise(none);
            go(after);
            otherwise(is);
        }
        here(after);
    }
};

}  // namespace bronze::check::js_steps

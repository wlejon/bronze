#pragma once

// The steps of what suspends a function: `await`, `yield` and `yield*`.
//
// A suspension is an operation that gives what the function is resumed with.
// How it is resumed is asked right after, by "resumption": a number, of the
// next value (0), a throw (1) or a return (2). The function goes on from there
// as if it had thrown or returned at that point itself.
//
// `yield*` hands every resumption to the iterator it goes through with one
// operation, "delegate to iterator" of the record, the way and the value, which
// gives the result, or undefined for a return the iterator has no method for.

#include "check/js_steps_building.h"

#include <string>
#include <utility>
#include <vector>

namespace bronze::check::js_steps {

class Suspending : protected Building {
protected:
    enum Resumed { Next = 0, Throws = 1, Returns = 2 };

    Suspending(Steps& out, bool isAsync, bool isGenerator) : Building(out), isAsync_(isAsync), isGenerator_(isGenerator) {}
    ~Suspending() = default;

    virtual Reg value(const ast::Expr& e) = 0;

    Reg way(Resumed r) { return literal(Literal::Number, {}, r); }
    Reg is(Reg how, Resumed r) { return perform("===", {how, way(r)}); }
    // The way it is resumed after a suspension is taken before any other step.
    Reg suspended(const std::string& kind, Reg v, Reg& how) {
        const Reg sent = perform("suspend " + kind, {v});
        how = perform("resumption", {});
        return sent;
    }
    // 15.5.3 step 3, 15.6.2 step 4: the arguments are bound, and the rest is for the first `next`.
    void suspendAtStart() {
        if (isGenerator_) perform("suspend start", {literal(Literal::Undefined)});
    }

    // 27.7.5.3 Await.
    Reg awaited(Reg v) {
        Reg how = kNone;
        const Reg sent = suspended("await", v, how);
        const At thrown = test(is(how, Throws));
        give2(Do::Throw, {sent});
        otherwise(thrown);
        return sent;
    }

    // The function returns `v` from here, through what stands around.
    void returns(Reg v) {
        const Context was = context();
        leave(0);
        if (open_) give2(Do::Return, {v});
        restore(was);
    }
    // 14.10.1 step 3 and 27.6.3.7: an async generator waits for what it returns.
    void returnsAwaited(Reg v) { returns(isAsync_ && isGenerator_ ? awaited(v) : v); }

    Reg suspension(const ast::YieldExpr& y) {
        const Reg v = value(*y.argument);
        if (y.isAwait) return awaited(v);
        return y.delegate ? delegated(v) : yielded(v);
    }

    // 27.5.3.7 Yield.
    Reg yielded(Reg v) {
        Reg how = kNone;
        const Reg sent = suspended("yield", isAsync_ ? awaited(v) : v, how);
        const At thrown = test(is(how, Throws));
        give2(Do::Throw, {sent});
        otherwise(thrown);
        const At returned = test(is(how, Returns));
        returnsAwaited(sent);
        otherwise(returned);
        return sent;
    }

    // 7.4.4 and 27.1.6.4: what a method of an async iterator gave, waited for, is an object.
    Reg awaitedResult(Reg v) { return perform("check iterator result", {awaited(v)}); }
    Reg ofResult(Reg result, const char* name) { return perform("get", {result, string(name)}); }

    // 15.5.5, `yield*`.
    Reg delegated(Reg v) {
        const Reg iterator = perform(isAsync_ ? "async iterate" : "iterate", {v});
        const Reg how = reg(), received = reg(), out = reg();
        moveTo(how, way(Next));
        moveTo(received, literal(Literal::Undefined));
        Place top, has, after;
        here(top, true);
        Reg result = perform("delegate to iterator", {iterator, how, received});
        const Reg returning = is(how, Returns);
        const At returned = test(returning);
        const At none = test(give(Do::IsNullish, {result}));
        returnsAwaited(received);
        otherwise(none);
        go(has);
        otherwise(returned);
        here(has);
        if (isAsync_) result = awaitedResult(result);

        const At done = test(perform("to boolean", {ofResult(result, "done")}));
        const Reg last = ofResult(result, "value");
        const At ends = test(returning);
        returns(last);
        otherwise(ends);
        moveTo(out, last);
        go(after);

        otherwise(done);
        const auto again = [&](Reg way, Reg with) {
            moveTo(how, way);
            moveTo(received, with);
            go(top);
        };
        Reg resumed = kNone;
        const Reg sent = isAsync_ ? suspended("yield", ofResult(result, "value"), resumed) : suspended("delegate", result, resumed);
        if (isAsync_) {
            // 27.6.3.7 AsyncGeneratorUnwrapYieldResumption: a return of what fails is a throw.
            const At returns = test(is(resumed, Returns));
            Reg settled = kNone;
            const Reg unwrapped = suspended("await", sent, settled);
            const At fails = test(is(settled, Throws));
            again(settled, unwrapped);
            otherwise(fails);
            again(resumed, unwrapped);
            otherwise(returns);
        }
        again(resumed, sent);
        here(after);
        return out;
    }

    // 7.4.13 AsyncIteratorClose. Quietly: a throw is on its way.
    void closeAsync(Reg iterator, bool quietly) override {
        const Reg closing = perform(quietly ? "async iterator close quietly" : "async iterator close", {iterator});
        Place on;
        const At none = test(give(Do::IsNullish, {closing}));
        go(on);
        otherwise(none);
        if (quietly) awaited(closing);
        else awaitedResult(closing);
        here(on);
    }

    const bool isAsync_;
    const bool isGenerator_;
};

}  // namespace bronze::check::js_steps

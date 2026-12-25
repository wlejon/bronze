// `yield*` at the runtime's end of it: ONE resumption forwarded to the iterator
// a delegating yield opened (ECMA-262 27.5.3.7 steps 5.a, 5.b and 5.c).
//
// The LOOP those steps sit in is compiled code and cannot be here. A delegation
// yields, and a yield in bronze is a RETURN from the resume function — so the
// repeat of 27.5.3.7 step 5 is a cycle through the generator object's `next`,
// which is to say through the caller. What is left for the runtime is the part
// of each step that is not control flow: which method of the inner iterator
// this resumption calls, whether it has one at all, and the three checks
// 7.4.4/7.4.5 need a real object for.
//
// Its own unit rather than more of iterator.cpp, because it is a different
// question about the same record. That file decides how a value is WALKED —
// the cursor kinds and the protocol kind, opened once and stepped; this one
// decides how a walk already opened answers a resumption it did not ask for.
//
// The cursor kinds (an array, a string, a typed array, a Map, a Set) have no
// iterator object in bronze, so they have no `throw` and no `return` to look
// up. That is not an approximation here: ECMA-262 gives %ArrayIteratorPrototype%
// and %StringIteratorPrototype% neither method either, so "there is no method"
// is the answer a spec engine gives too, and the paths below that fire on a
// missing method are the ones a delegation to an array really takes.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/generator.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/iterator.h"
#include "runtime/iterator_internal.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/value.h"

namespace bronze::runtime {
namespace {

// 7.4.1 CreateIterResultObject, in the spec's field order — `value` then
// `done`, which is the order `Object.keys` of one reports.
//
// Reached only for a cursor kind. A protocol iterator's result object is the
// one IT built, and the delegation forwards that object by identity (27.5.3.8
// GeneratorYield takes the iterator result and hands it on unchanged), so
// building a second one would be observable as a different object.
Value cursorResult(Rooted<Value>& value, bool done) {
    return rtCreateIterResult(value, done);
}

// 7.3.11 GetMethod: `undefined` and `null` both answer "no method", anything
// else that is not callable is a TypeError, and only a callable comes back.
//
// The distinction matters more here than anywhere else GetMethod is used:
// 27.5.3.7 5.b.iii closes the iterator before reporting a MISSING `throw`, and
// does not close it for a `throw` that is present and uncallable — that one is
// GetMethod's own abrupt completion, propagated by the `?` in step 5.b.i.
Value getMethod(Rooted<Value>& obj, const char* name) {
    Rooted<Value> key{rtMakeString(name)};
    Rooted<Value> found{Value(bronze_elem_get(obj.get().rawBits(), key.get().rawBits()))};
    if (found.get().isUndefined() || found.get().isNull()) return Value::fromUndefined();
    if (!isCallable(found.get())) {
        rtThrowTypeError(std::string("the delegated iterator's `") + name +
                         "` is not a function");
        return Value::fromUndefined();
    }
    return found.get();
}

// The three "if innerResult is not an Object, throw a TypeError" steps
// (5.a.iii, 5.b.ii.3 and 5.c.vi), which are one rule: a delegation reads `done`
// and `value` off whatever came back, and a primitive has neither.
Value requireResultObject(Value result) {
    if (result.isObject()) return result;
    return rtThrowTypeError("the delegated iterator's result is not an object");
}

// One call into the inner iterator, with the received value as its single
// argument. `method` and `receiver` are already rooted by the caller; the
// argument array is not, and does not need to be — `FunctionHeader::call`
// publishes it as the callee's argument frame, which is a root source.
Value callUnchecked(Rooted<Value>& method, Rooted<Value>& receiver, Rooted<Value>& sent) {
    uint64_t args[1] = {sent.get().rawBits()};
    return Value(bronze_dynamic_call(method.get().rawBits(), receiver.get().rawBits(), 1, args));
}

Value callWithReceived(Rooted<Value>& method, Rooted<Value>& receiver, Rooted<Value>& sent) {
    return requireResultObject(callUnchecked(method, receiver, sent));
}

constexpr const char* kNoThrowMethod =
    "the delegated iterator has no `throw` method, so the exception cannot be forwarded into it";

IterRecordHeader* recordOf(Value recVal) {
    if (!recVal.isObject() ||
        recVal.asObject<HeapObjectHeader>()->flags != IterRecordHeader::kFlags) {
        fatal("internal: iter.delegate on a value that is not an iteration record");
    }
    return recVal.asObject<IterRecordHeader>();
}

// 5.a: a NORMAL resumption calls the iterator's `next` with the value the outer
// `next(v)` supplied. The `next` method is the one GetIterator read at open
// time (7.4.2 step 3 reads it once), which is why an iterator that replaces its
// own `next` mid-delegation does not change what this calls.
Value delegateNext(Rooted<Value>& recRoot, Rooted<Value>& sent) {
    IterRecordHeader* rec = recordOf(recRoot.get());
    if (rec->kindOf() == IterRecordHeader::Generator) {
        Rooted<Value> gen{rec->target};
        return requireResultObject(rtGeneratorDelegateNext(gen, sent));
    }
    if (rec->kindOf() != IterRecordHeader::Protocol) {
        const bool more = bronze_iter_step(recRoot.get().rawBits());
        Rooted<Value> produced{more ? Value(bronze_iter_value(recRoot.get().rawBits()))
                                    : Value::fromUndefined()};
        return cursorResult(produced, !more);
    }
    Rooted<Value> nextFn{rec->nextFn};
    Rooted<Value> iterObj{rec->target};
    return callWithReceived(nextFn, iterObj, sent);
}

// 5.b: a THROW resumption looks for the inner iterator's `throw`. The clause
// worth reading twice is 5.b.iii — an iterator WITHOUT one is closed first and
// the TypeError raised second, so an inner `return` method still runs before
// the protocol violation is reported. Close-then-throw, not throw-instead-of-
// close.
Value delegateThrow(Rooted<Value>& recRoot, Rooted<Value>& sent) {
    IterRecordHeader* rec = recordOf(recRoot.get());
    // Every Protocol-compatible kind holds an iterator OBJECT in `target`, and a
    // built-in one may have been given a `return` or `throw` after the open.
    const bool protocol = rec->kindOf() >= IterRecordHeader::Protocol &&
                          rec->kindOf() != IterRecordHeader::PlainArrayLike;
    Rooted<Value> iterObj{protocol ? rec->target : Value::fromUndefined()};
    Rooted<Value> thrower{protocol ? getMethod(iterObj, "throw") : Value::fromUndefined()};
    if (!isCallable(thrower.get())) {
        bronze_iter_close(recRoot.get().rawBits(), /*suppress=*/false);
        // 7.4.9 propagates an error the `return` method raised, and it replaces
        // the TypeError below rather than being replaced by it: step 5 of
        // IteratorClose returns that completion before 5.b.iii.5 is reached.
        return rtThrowTypeError(kNoThrowMethod);
    }
    return callWithReceived(thrower, iterObj, sent);
}

// 5.c: a RETURN resumption looks for the inner iterator's `return`. Two answers
// and not one: an iterator with no `return` lets the return completion pass
// straight through the delegation (5.c.iii), which no result object can say —
// so `undefined` says it, and every other path here produces an Object or
// throws.
Value delegateReturn(Rooted<Value>& recRoot, Rooted<Value>& sent) {
    IterRecordHeader* rec = recordOf(recRoot.get());
    // Every Protocol-compatible kind holds an iterator OBJECT in `target`, and a
    // built-in one may have been given a `return` or `throw` after the open.
    const bool protocol = rec->kindOf() >= IterRecordHeader::Protocol &&
                          rec->kindOf() != IterRecordHeader::PlainArrayLike;
    Rooted<Value> iterObj{protocol ? rec->target : Value::fromUndefined()};
    Rooted<Value> returner{protocol ? getMethod(iterObj, "return") : Value::fromUndefined()};
    if (!isCallable(returner.get())) return Value::fromUndefined();
    return callWithReceived(returner, iterObj, sent);
}

// ---- an async generator's `yield*` ------------------------------------------
//
// The body awaits what these answer and then has it checked
// (BRONZE_ABI_DELEGATE_CHECK), so a method's result goes back as it came.

uint64_t rejectWithNoThrowMethod(uint64_t env, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> promise{Value(env)};
    Rooted<Value> reason{rtNewErrorValue(ErrorKind::TypeError, kNoThrowMethod)};
    rtRejectPromise(promise, reason);
    return Value::fromUndefined().rawBits();
}

uint64_t rejectWithReason(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> promise{Value(env)};
    Rooted<Value> reason{argc > 0 ? Value(argv[0]) : Value::fromUndefined()};
    rtRejectPromise(promise, reason);
    return Value::fromUndefined().rawBits();
}

// 5.b.iii: AsyncIteratorClose waits for what `return` answers, and only then
// is the missing `throw` reported.
Value closeThenReport(Rooted<Value>& recRoot) {
    Rooted<Value> closing{Value(bronze_async_iter_close(recRoot.get().rawBits(), /*suppress=*/false))};
    if (closing.get().isUndefined()) return rtThrowTypeError(kNoThrowMethod);
    Rooted<Value> closed{rtPromiseResolveValue(closing)};
    Rooted<Value> promise{rtNewPromise()};
    Rooted<Value> onClosed{rtMakeNativeClosure(rejectWithNoThrowMethod, promise, 0)};
    Rooted<Value> onRejected{rtMakeNativeClosure(rejectWithReason, promise, 1)};
    Rooted<Value> noCapability{Value::fromUndefined()};
    rtPerformPromiseThen(closed, onClosed, onRejected, noCapability);
    return promise.get();
}

Value delegateToAsync(Rooted<Value>& recRoot, uint32_t mode, Rooted<Value>& sent) {
    Rooted<Value> iterObj{recordOf(recRoot.get())->target};
    if (mode == GeneratorResumeMode::Next) {
        Rooted<Value> nextFn{recordOf(recRoot.get())->nextFn};
        return callUnchecked(nextFn, iterObj, sent);
    }
    const bool isThrow = mode == GeneratorResumeMode::Throw;
    Rooted<Value> method{getMethod(iterObj, isThrow ? "throw" : "return")};
    if (!isCallable(method.get())) {
        return isThrow ? closeThenReport(recRoot) : Value::fromUndefined();
    }
    return callUnchecked(method, iterObj, sent);
}

// 27.1.6.2: the sync iterator's own answer, or its throw, becomes a promise.
Value delegateToSync(Rooted<Value>& syncRoot, uint32_t mode, Rooted<Value>& sent) {
    Rooted<Value> result{Value::fromUndefined()};
    Value thrown;
    const bool threw = rtTryCatch(
        [&] {
            if (mode == GeneratorResumeMode::Next) {
                result.set(delegateNext(syncRoot, sent));
            } else if (mode == GeneratorResumeMode::Throw) {
                result.set(delegateThrow(syncRoot, sent));
            } else {
                result.set(delegateReturn(syncRoot, sent));
            }
        },
        thrown);
    if (threw) {
        Rooted<Value> reason{thrown};
        Rooted<Value> promise{rtNewPromise()};
        rtRejectPromise(promise, reason);
        return promise.get();
    }
    // An iterator with no `return` ends the delegation with the value sent,
    // which `undefined` says to the body.
    if (result.get().isUndefined()) return Value::fromUndefined();
    return asyncFromSyncContinue(syncRoot, result, mode != GeneratorResumeMode::Return);
}

}  // namespace

extern "C" {

uint64_t bronze_iter_delegate(uint64_t recBits, uint64_t modeBits, uint64_t sentBits) {
    Rooted<Value> recRoot{Value(recBits)};
    Rooted<Value> sent{Value(sentBits)};
    // The resumption kind arrives as a boxed NUMBER (a BRONZE_ABI_RESUME_*),
    // the one argument type every helper of this family takes: the body
    // boxes the i32 `coro.mode` read, so it is Int32-tagged.
    const Value modeValue(modeBits);
    const auto mode = modeValue.isInt32() ? static_cast<uint32_t>(modeValue.payload() & 0xFFFFFFFFu)
                                          : static_cast<uint32_t>(modeValue.asNumber());
    if (mode == BRONZE_ABI_DELEGATE_CHECK) return requireResultObject(sent.get()).rawBits();
    const uint32_t kind = recordOf(recRoot.get())->kindOf();
    if (mode <= GeneratorResumeMode::Return && kind == IterRecordHeader::AsyncProtocol) {
        return delegateToAsync(recRoot, mode, sent).rawBits();
    }
    if (mode <= GeneratorResumeMode::Return && kind == IterRecordHeader::AsyncFromSync) {
        Rooted<Value> syncRoot{recordOf(recRoot.get())->target};
        return delegateToSync(syncRoot, mode, sent).rawBits();
    }
    switch (mode) {
        case GeneratorResumeMode::Next: return delegateNext(recRoot, sent).rawBits();
        case GeneratorResumeMode::Throw: return delegateThrow(recRoot, sent).rawBits();
        case GeneratorResumeMode::Return: return delegateReturn(recRoot, sent).rawBits();
        default: break;
    }
    fatal("internal: iter.delegate with an unknown resumption mode");
}

}  // extern "C"

}  // namespace bronze::runtime

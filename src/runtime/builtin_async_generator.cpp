// %AsyncGeneratorPrototype% (ECMA-262 27.6.1) and the async generator object's
// three methods (next, return, throw), each returning a Promise.
//
// Maintains the [[AsyncGeneratorQueue]] and resumes the generator's body
// (runtime/coro.h) when requests are processed.

#include "runtime/async_generator.h"

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/coro.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/generator.h"
#include "runtime/heap.h"
#include "runtime/iterator.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

Value readSlot(Rooted<Value>& obj, uint32_t slot) {
    return obj.get().asObject<ObjectHeader>()->internalSlot(slot);
}

void writeSlot(Rooted<Value>& obj, uint32_t slot, Value val) {
    obj.get().asObject<ObjectHeader>()->setInternalSlot(slot, val);
}

uint32_t stateOf(Rooted<Value>& gen) {
    return static_cast<uint32_t>(readSlot(gen, AsyncGeneratorSlot::State).asNumber());
}

void setState(Rooted<Value>& gen, uint32_t state) {
    writeSlot(gen, AsyncGeneratorSlot::State, Value::fromDouble(static_cast<double>(state)));
}

uint32_t queueLength(Rooted<Value>& queue) {
    if (!queue.get().isObject()) return 0;
    return queue.get().asObject<ArrayHeader>()->length;
}

Value queuePeek(Rooted<Value>& queue, uint32_t index) {
    return queue.get().asObject<ArrayHeader>()->getElem(index);
}

void queuePopFront(Rooted<Value>& queue) {
    auto* arr = queue.get().asObject<ArrayHeader>();
    if (arr->length == 0) return;
    for (uint32_t i = 1; i < arr->length; ++i) {
        Rooted<Value> el{arr->getElem(i)};
        arr->setElem(rtHeap(), i - 1, el);
    }
    Rooted<Value> undef{Value::fromUndefined()};
    arr->setElem(rtHeap(), arr->length - 1, undef);
    arr->length--;
}

void setDone(Rooted<Value>& gen) { setState(gen, static_cast<uint32_t>(AsyncGeneratorState::Completed)); }

// The mode, the value and the promise of the request at the head of the queue.
Value requestField(Rooted<Value>& gen, uint32_t field) {
    Rooted<Value> queue{readSlot(gen, AsyncGeneratorSlot::Queue)};
    return queuePeek(queue, 0).asObject<ArrayHeader>()->getElem(field);
}

uint32_t requestMode(Rooted<Value>& gen) { return static_cast<uint32_t>(requestField(gen, 0).asNumber()); }

bool hasRequests(Rooted<Value>& gen) {
    Rooted<Value> queue{readSlot(gen, AsyncGeneratorSlot::Queue)};
    return queueLength(queue) > 0;
}

// 27.6.3.4 AsyncGeneratorCompleteStep: the first request leaves the queue with
// its answer.
void completeStep(Rooted<Value>& gen, bool threw, Rooted<Value>& value, bool done) {
    Rooted<Value> promise{requestField(gen, 2)};
    Rooted<Value> queue{readSlot(gen, AsyncGeneratorSlot::Queue)};
    queuePopFront(queue);
    if (threw) {
        rtRejectPromise(promise, value);
        return;
    }
    Rooted<Value> result{rtCreateIterResult(value, done)};
    rtResolvePromise(promise, result);
}

void drainQueue(Rooted<Value>& gen);

uint64_t returnAwaited(Value env, bool threw, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> gen{env};
    Rooted<Value> value{args[0]};
    completeStep(gen, threw, value, /*done=*/true);
    drainQueue(gen);
    return Value::fromUndefined().rawBits();
}

uint64_t returnFulfilled(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    return returnAwaited(Value(env), /*threw=*/false, argc, argv);
}

uint64_t returnRejected(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    return returnAwaited(Value(env), /*threw=*/true, argc, argv);
}

// 27.6.3.9 AsyncGeneratorAwaitReturn, of the `return` at the head of the queue
// of a generator whose body is over: its value is awaited. False where there
// was nothing to wait for, the promise being a broken one.
bool awaitReturn(Rooted<Value>& gen) {
    setState(gen, static_cast<uint32_t>(AsyncGeneratorState::DrainingQueue));
    Rooted<Value> value{requestField(gen, 1)};
    Rooted<Value> promise{Value::fromUndefined()};
    Value caught;
    if (rtTryCatch([&] { promise.set(rtPromiseResolveValue(value)); }, caught)) {
        Rooted<Value> thrown{caught};
        completeStep(gen, /*threw=*/true, thrown, /*done=*/true);
        return false;
    }
    Rooted<Value> onFulfilled{rtMakeNativeClosure(returnFulfilled, gen, 1)};
    Rooted<Value> onRejected{rtMakeNativeClosure(returnRejected, gen, 1)};
    Rooted<Value> noCapability{Value::fromUndefined()};
    rtPerformPromiseThen(promise, onFulfilled, onRejected, noCapability);
    return true;
}

// 27.6.3.10 AsyncGeneratorDrainQueue: what was asked while the body ran, once
// it is over.
void drainQueue(Rooted<Value>& gen) {
    while (hasRequests(gen)) {
        const uint32_t mode = requestMode(gen);
        if (mode == GeneratorResumeMode::Return) {
            if (awaitReturn(gen)) return;
            continue;
        }
        const bool threw = mode == GeneratorResumeMode::Throw;
        Rooted<Value> value{threw ? requestField(gen, 1) : Value::fromUndefined()};
        completeStep(gen, threw, value, /*done=*/true);
    }
    setDone(gen);
}

// The body is over: it never runs again, so the generator lets go of the frame
// and everything the frame held.
void bodyEnded(Rooted<Value>& gen, bool threw, Rooted<Value>& value) {
    setState(gen, static_cast<uint32_t>(AsyncGeneratorState::DrainingQueue));
    writeSlot(gen, AsyncGeneratorSlot::Frame, Value::fromUndefined());
    completeStep(gen, threw, value, /*done=*/true);
    drainQueue(gen);
}

// Runs the body one resumption and hands its completion on: to the request at
// the head of the queue for a `yield` or the body's end, to the awaited
// value's subscription for an `await`.
void resumeBody(Rooted<Value>& gen, uint32_t mode, Rooted<Value>& sent) {
    Rooted<Value> value{sent.get()};
    for (;;) {
        Rooted<Value> frame{readSlot(gen, AsyncGeneratorSlot::Frame)};
        Rooted<Value> out{Value::fromUndefined()};
        CoroStep step;
        Value caught;
        if (rtTryCatch([&] { step = rtCoroResume(frame, mode, value, out); }, caught)) {
            Rooted<Value> thrown{caught};
            return bodyEnded(gen, /*threw=*/true, thrown);
        }
        if (step.done) return bodyEnded(gen, /*threw=*/false, out);
        if (step.kind == BRONZE_ABI_SUSPEND_AWAIT) {
            // Still executing as far as the queue is concerned: a request
            // made meanwhile waits its turn.
            Rooted<Value> thrown{Value::fromUndefined()};
            if (rtCoroAwait(gen, out, thrown)) return;
            mode = GeneratorResumeMode::Throw;
            value.set(thrown.get());
            continue;
        }
        // 27.6.3.8 AsyncGeneratorYield: a request already waiting goes on at once.
        completeStep(gen, /*threw=*/false, out, /*done=*/false);
        if (!hasRequests(gen)) {
            setState(gen, static_cast<uint32_t>(AsyncGeneratorState::SuspendedYield));
            return;
        }
        mode = requestMode(gen);
        value.set(requestField(gen, 1));
    }
}

// 27.6.1.2 to 27.6.1.4. A receiver that is no async generator is a rejection,
// never a throw.
uint64_t enqueueRequest(uint64_t thisBits, uint32_t mode, Rooted<Value>& sent,
                        const char* method) {
    Rooted<Value> self{Value(thisBits)};
    Rooted<Value> promise{rtNewPromise()};
    if (!rtIsIteratorObject(self.get(), IteratorProto::AsyncGenerator)) {
        Rooted<Value> err{rtNewErrorValue(ErrorKind::TypeError, "AsyncGenerator.prototype." + std::string(method) +
                                                                    " called on a value that is not an async generator")};
        rtRejectPromise(promise, err);
        return promise.get().rawBits();
    }

    auto state = static_cast<AsyncGeneratorState>(stateOf(self));
    if (state == AsyncGeneratorState::SuspendedStart && mode != GeneratorResumeMode::Next) {
        // The body never runs.
        writeSlot(self, AsyncGeneratorSlot::Frame, Value::fromUndefined());
        setDone(self);
        state = AsyncGeneratorState::Completed;
    }
    if (state == AsyncGeneratorState::Completed && mode != GeneratorResumeMode::Return) {
        if (mode == GeneratorResumeMode::Throw) {
            rtRejectPromise(promise, sent);
        } else {
            Rooted<Value> none{Value::fromUndefined()};
            Rooted<Value> result{rtCreateIterResult(none, true)};
            rtResolvePromise(promise, result);
        }
        return promise.get().rawBits();
    }

    Rooted<Value> req{Value(bronze_create_array(3))};
    Rooted<Value> modeRoot{Value::fromDouble(static_cast<double>(mode))};
    req.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, modeRoot);
    req.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, sent);
    req.get().asObject<ArrayHeader>()->setElem(rtHeap(), 2, promise);
    Rooted<Value> queue{readSlot(self, AsyncGeneratorSlot::Queue)};
    const uint32_t at = queue.get().asObject<ArrayHeader>()->length;
    queue.get().asObject<ArrayHeader>()->setElem(rtHeap(), at, req);

    if (state == AsyncGeneratorState::Completed) {
        if (!awaitReturn(self)) drainQueue(self);
    } else if (state == AsyncGeneratorState::SuspendedStart || state == AsyncGeneratorState::SuspendedYield) {
        setState(self, static_cast<uint32_t>(AsyncGeneratorState::Executing));
        resumeBody(self, mode, sent);
    }
    return promise.get().rawBits();
}

uint64_t asyncGeneratorNext(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> sent{args[0]};
    return enqueueRequest(thisBits, GeneratorResumeMode::Next, sent, "next");
}

uint64_t asyncGeneratorReturn(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> sent{args[0]};
    return enqueueRequest(thisBits, GeneratorResumeMode::Return, sent, "return");
}

uint64_t asyncGeneratorThrow(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> sent{args[0]};
    return enqueueRequest(thisBits, GeneratorResumeMode::Throw, sent, "throw");
}

}  // namespace

void rtInstallAsyncGeneratorPrototype(Rooted<Value>& proto) {
    // 27.6.1.2 through 27.6.1.4, each of length 1.
    const NativeMethod methods[] = {
        {"next", asyncGeneratorNext, 0, 1},
        {"return", asyncGeneratorReturn, 0, 1},
        {"throw", asyncGeneratorThrow, 0, 1},
    };
    for (const auto& method : methods) {
        Rooted<Value> fn{rtNativeFunction(method.code, method.arity, method.name, method.length)};
        Rooted<Value> key{rtMakeString(method.name)};
        // Non-enumerable, as every builtin method is (ECMA-262 18).
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fn, /*ic=*/nullptr,
                                                      /*enumerable=*/false, /*defineOwn=*/true);
    }
}

void rtAsyncGeneratorResumeFromAwait(Rooted<Value>& gen, uint32_t mode, Rooted<Value>& sent) {
    setState(gen, static_cast<uint32_t>(AsyncGeneratorState::Executing));
    resumeBody(gen, mode, sent);
}

// The async generator object over `frame`. As for a generator (15.5.3), the
// arguments are bound at the call: the body runs here to its START suspension.
Value rtCreateAsyncGeneratorObject(Rooted<Value>& frame) {
    Rooted<Value> gen{rtNewIteratorObject(IteratorProto::AsyncGenerator)};
    Rooted<Value> queue{Value(bronze_create_array(0))};
    setState(gen, static_cast<uint32_t>(AsyncGeneratorState::Executing));
    writeSlot(gen, AsyncGeneratorSlot::Frame, frame.get());
    writeSlot(gen, AsyncGeneratorSlot::Queue, queue.get());
    writeSlot(gen, AsyncGeneratorSlot::Brand, Value::fromBool(true));
    rtCoroAdopt(frame);
    Rooted<Value> undef{Value::fromUndefined()};
    Rooted<Value> out{Value::fromUndefined()};
    const CoroStep step = rtCoroResume(frame, GeneratorResumeMode::Next, undef, out);
    if (step.done || step.kind != BRONZE_ABI_SUSPEND_START) {
        fatal("internal: an async generator body did not stop at its start");
    }
    setState(gen, static_cast<uint32_t>(AsyncGeneratorState::SuspendedStart));
    return gen.get();
}

}  // namespace bronze::runtime

// 27.1.6 CreateAsyncFromSyncIterator, without the wrapper object: `for await`
// and an async generator's `yield*` over a sync iterable hold the sync record
// (inside an AsyncFromSync one), and each step does what the wrapper's methods
// and AsyncFromSyncIteratorContinuation (27.1.6.4) would. Nothing a program
// can reach ever sees the wrapper.

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/iterator.h"
#include "runtime/iterator_internal.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/rt_state.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

// Record: the sync record to close when the value rejects, or undefined.
namespace AsyncFromSyncSlot {
enum : uint32_t { Promise, Record, Done, kCount };
}

Value slotOf(Rooted<Value>& state, uint32_t slot) {
    return state.get().asObject<ObjectHeader>()->internalSlot(slot);
}

// IfAbruptRejectPromise: the caught throw becomes the rejection.
void rejectWithThrown(Rooted<Value>& promise, Value thrown) {
    Rooted<Value> reason{thrown};
    rtRejectPromise(promise, reason);
}

// 27.1.6.4 step 8, the fulfilled half: `{ value: v, done }`.
uint64_t asyncFromSyncOnValue(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> state{Value(env)};
    Rooted<Value> value{argc > 0 ? Value(argv[0]) : Value::fromUndefined()};
    Rooted<Value> result{rtCreateIterResult(value, slotOf(state, AsyncFromSyncSlot::Done).asBool())};
    Rooted<Value> promise{slotOf(state, AsyncFromSyncSlot::Promise)};
    rtResolvePromise(promise, result);
    return Value::fromUndefined().rawBits();
}

// 27.1.6.4 step 10-11 (ES2025's closeOnRejection): a value that REJECTS closes
// the sync iterator — its `return` runs, and anything that throws is discarded
// in favour of the rejection, as IteratorClose with a throw completion does —
// and then rejects the step, which the loop throws.
uint64_t asyncFromSyncOnRejected(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> state{Value(env)};
    Rooted<Value> reason{argc > 0 ? Value(argv[0]) : Value::fromUndefined()};
    Rooted<Value> record{slotOf(state, AsyncFromSyncSlot::Record)};
    if (!record.get().isUndefined()) bronze_iter_close(record.get().rawBits(), /*suppress=*/true);
    Rooted<Value> promise{slotOf(state, AsyncFromSyncSlot::Promise)};
    rtRejectPromise(promise, reason);
    return Value::fromUndefined().rawBits();
}

// 27.1.6.4 from step 5: `promise` settles as `value` does. `closing` is the
// sync record to close when that is a rejection, or undefined.
void continueWith(Rooted<Value>& promise, Rooted<Value>& closing, Rooted<Value>& value, bool done) {
    // PromiseResolve(%Promise%, value): a thenable's `then` getter may throw,
    // and that too closes the iterator (27.1.6.4 step 6).
    Rooted<Value> wrapper{Value::fromUndefined()};
    Value thrown;
    if (rtTryCatch([&] { wrapper.set(rtPromiseResolveValue(value)); }, thrown)) {
        Rooted<Value> reason{thrown};
        if (!closing.get().isUndefined()) {
            bronze_iter_close(closing.get().rawBits(), /*suppress=*/true);
        }
        rtRejectPromise(promise, reason);
        return;
    }
    Rooted<Value> state{Value::fromObject(ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtPlainObjectShape(), AsyncFromSyncSlot::kCount))};
    auto* slots = state.get().asObject<ObjectHeader>();
    slots->header.flags = HeapKind::Plain;
    slots->setInternalSlot(AsyncFromSyncSlot::Promise, promise.get());
    slots->setInternalSlot(AsyncFromSyncSlot::Record, closing.get());
    slots->setInternalSlot(AsyncFromSyncSlot::Done, Value::fromBool(done));
    Rooted<Value> onFulfilled{rtMakeNativeClosure(asyncFromSyncOnValue, state, 1)};
    Rooted<Value> onRejected{rtMakeNativeClosure(asyncFromSyncOnRejected, state, 1)};
    Rooted<Value> noCapability{Value::fromUndefined()};
    rtPerformPromiseThen(wrapper, onFulfilled, onRejected, noCapability);
}

}  // namespace

// The sync step itself is not wrapped: its throw is the iterator's own, so it
// rejects the step without closing anything (27.1.6.2.1 step 5).
Value asyncFromSyncNext(Rooted<Value>& syncRecord) {
    Rooted<Value> promise{rtNewPromise()};
    bool more = false;
    Value thrown;
    if (rtTryCatch([&] { more = bronze_iter_step(syncRecord.get().rawBits()); }, thrown)) {
        rejectWithThrown(promise, thrown);
        return promise.get();
    }
    if (!more) {
        Rooted<Value> undef{Value::fromUndefined()};
        Rooted<Value> result{rtCreateIterResult(undef, true)};
        rtResolvePromise(promise, result);
        return promise.get();
    }
    Rooted<Value> value{Value(bronze_iter_value(syncRecord.get().rawBits()))};
    continueWith(promise, syncRecord, value, false);
    return promise.get();
}

Value asyncFromSyncContinue(Rooted<Value>& syncRecord, Rooted<Value>& result, bool closeOnRejection) {
    Rooted<Value> promise{rtNewPromise()};
    Rooted<Value> value{Value::fromUndefined()};
    bool done = false;
    Value thrown;
    if (rtTryCatch(
            [&] {
                done = bronze_truthy(namedProp(result.get(), keyDone()).rawBits());
                value.set(namedProp(result.get(), keyValue()));
            },
            thrown)) {
        rejectWithThrown(promise, thrown);
        return promise.get();
    }
    Rooted<Value> closing{closeOnRejection && !done ? syncRecord.get() : Value::fromUndefined()};
    continueWith(promise, closing, value, done);
    return promise.get();
}

}  // namespace bronze::runtime

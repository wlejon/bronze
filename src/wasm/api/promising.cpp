#include "wasm/api/internal.h"

#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/realm.h"
#include "runtime/tls_block.h"
#include "wasm/rt/store.h"

#include <brass/gc/fiber.hpp>
#include <brass/runtime/exception.hpp>

#include <exception>
#include <unordered_map>
#include <utility>

// JS promise integration: WebAssembly.promising and WebAssembly.Suspending.
//
// A call through a promising function runs on a stack of its own (a fiber). An
// import wrapped in a Suspending whose function returns a promise switches
// away from that stack, and the promise's reaction, a microtask, switches back
// to it.
//
// Only WebAssembly and the runtime under it run there. Whatever may run JS code
// (a call of an import, the conversion of an argument) is done on the stack
// that started or resumed the call, which waits in `run`. So a suspension never
// takes a JS frame with it, microtasks go in the queue of the stack that drains
// them, and a compartment can interrupt its JS code as ever.

namespace bronze::wasm::api {

namespace {

constexpr size_t kStackBytes = 1024 * 1024;

struct PromisingStack {
    uint32_t id = 0;
    uint32_t realm = 0;  // the slot of the realm the call was made in
    std::unique_ptr<brass::gc::Fiber> fiber;

    // The call, whose arguments and promise are in the starter's frame. That
    // is there until the first suspension.
    const Func* func = nullptr;
    RootedArgs* args = nullptr;
    Rooted<Value>* promise = nullptr;

    // What the stack wants of the one it switched to: this call run, or, when
    // `awaiting`, nothing until the promise settles.
    void (*call)(void* arg) = nullptr;
    void* arg = nullptr;
    bool awaiting = false;

    // What it gets back: a JS value, thrown or not, which is read before
    // anything allocates, or a C++ exception. An `error` left when the fiber
    // has finished is for the stack that resumed it.
    bool threw = false;
    uint64_t value = 0;
    std::exception_ptr error;
};

constinit thread_local bool t_ended = false;

struct Stacks {
    std::unordered_map<uint32_t, std::unique_ptr<PromisingStack>> live;
    uint32_t nextId = 1;
    ~Stacks() { t_ended = true; }
};
thread_local Stacks t_stacks;

// The stack the running code is on, null on any other.
constinit thread_local PromisingStack* t_running = nullptr;

// Runs the stack's `call` here, keeping what it throws for the stack.
void serve(PromisingStack& stack) {
    try {
        const CalleeRealmScope realm(stack.realm);
        const ShadowStackFrame frame;
        stack.call(stack.arg);
    } catch (const brass::runtime::BrassException& thrown) {
        stack.threw = true;
        stack.value = thrown.value().raw();
    } catch (...) {
        stack.error = std::current_exception();
    }
}

// Runs the stack until it awaits a promise or ends. One that has ended is gone
// afterwards, and an exception no JS code can catch goes on from here.
void run(PromisingStack& stack) {
    PromisingStack* const outer = t_running;
    for (;;) {
        t_running = &stack;
        stack.fiber->resume();
        t_running = outer;
        if (stack.fiber->finished()) break;
        if (stack.awaiting) return;
        serve(stack);
    }
    const std::exception_ptr error = std::exchange(stack.error, nullptr);
    t_stacks.live.erase(stack.id);
    if (error) std::rethrow_exception(error);
}

// Switches away, and throws what is to be thrown on the way back.
void switchAway(PromisingStack& stack) {
    brass::gc::Fiber::suspend();
    if (stack.error) std::rethrow_exception(std::exchange(stack.error, nullptr));
    if (std::exchange(stack.threw, false)) runtime::rtThrow(Value(stack.value));
}

void stackMain(void* arg) {
    PromisingStack& stack = *static_cast<PromisingStack*>(arg);
    try {
        uintptr_t low = 0;
        uintptr_t high = 0;
        stack.fiber->stack_bounds(low, high);
        runtime::rtSetStackLimit(runtime::rtStackLimitFor(low, high));
        const CalleeRealmScope realm(stack.realm);
        const ShadowStackFrame frame;
        Rooted<Value> promise{stack.promise->get()};
        Rooted<Value> result{Value::fromUndefined()};
        Value caught;
        const bool threw =
            runtime::rtTryCatch([&] { result.set(callFromJs(stack.func, *stack.args)); }, caught);
        if (threw) result.set(caught);
        onCallerStack([&] {
            if (threw) {
                runtime::rtRejectPromise(promise, result);
            } else {
                runtime::rtResolvePromise(promise, result);
            }
        });
    } catch (...) {
        stack.error = std::current_exception();
    }
}

// The code of a promising function, whose environment is the exported one.
uint64_t callPromising(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> target{Value(env)};
    RootedArgs args{argc, argv};
    Rooted<Value> promise{runtime::rtNewPromise()};

    auto made = std::make_unique<PromisingStack>();
    PromisingStack& stack = *made;
    stack.fiber = brass::gc::Fiber::create(&stackMain, &stack, kStackBytes);
    if (!stack.fiber) runtime::rtThrowRangeError("WebAssembly.promising: no memory for the call's stack");
    stack.id = t_stacks.nextId++;
    stack.realm = rtCurrentRealmSlot();
    stack.func = functionOf(target.get());
    stack.args = &args;
    stack.promise = &promise;
    t_stacks.live.emplace(stack.id, std::move(made));
    run(stack);
    return promise.get().rawBits();
}

// The reactions of an awaited promise, whose environment is the stack's id.
uint64_t settled(bool rejected, uint64_t env, uint32_t argc, const uint64_t* argv) {
    const auto found = t_stacks.live.find(static_cast<uint32_t>(Value(env).asNumber()));
    if (found != t_stacks.live.end() && found->second->awaiting) {
        PromisingStack& stack = *found->second;
        stack.awaiting = false;
        stack.threw = rejected;
        stack.value = argc > 0 ? argv[0] : Value::fromUndefined().rawBits();
        run(stack);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t fulfilledWith(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    return settled(false, env, argc, argv);
}
uint64_t rejectedWith(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    return settled(true, env, argc, argv);
}

uint64_t constructSuspending(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Suspending")};
    RootedArgs args{argc, argv};
    if (!runtime::rtIsCallableValue(args[0])) {
        runtime::rtThrowTypeError("WebAssembly.Suspending(): Argument 0 must be a function");
    }
    Rooted<Value> function{args[0]};
    return makeSuspending(function, prototype).rawBits();
}

}  // namespace

bool onPromisingStack() { return t_running != nullptr; }

void runOnCallerStack(void (*call)(void* arg), void* arg) {
    PromisingStack& stack = *t_running;
    stack.call = call;
    stack.arg = arg;
    switchAway(stack);
}

void awaitPromise(Rooted<Value>& value) {
    if (!t_running) {
        throwError(ErrorClass::SuspendError, "trying to suspend without WebAssembly.promising");
    }
    PromisingStack& stack = *t_running;
    onCallerStack([&] {
        Rooted<Value> promise{runtime::rtPromiseResolveValue(value)};
        const Value id = Value::fromDouble(stack.id);
        Rooted<Value> fulfilled{makeFunction(&fulfilledWith, "", 1, id)};
        Rooted<Value> rejected{makeFunction(&rejectedWith, "", 1, id)};
        Rooted<Value> none{Value::fromUndefined()};
        runtime::rtPerformPromiseThen(promise, fulfilled, rejected, none);
    });
    stack.awaiting = true;
    switchAway(stack);
    value.set(Value(stack.value));
}

void dropPromisingStacks(uint32_t realmSlot) {
    if (t_ended) return;
    std::vector<uint32_t> ids;
    for (const auto& [id, stack] : t_stacks.live) {
        if (stack->awaiting && stack->realm == realmSlot) ids.push_back(id);
    }
    for (const uint32_t id : ids) {
        const auto found = t_stacks.live.find(id);
        if (found == t_stacks.live.end()) continue;
        if (!Store::existing()) {
            // The thread is ending, and what the frames would let go of is gone.
            t_stacks.live.erase(found);
            continue;
        }
        PromisingStack& stack = *found->second;
        stack.awaiting = false;
        stack.error = std::make_exception_ptr(brass::runtime::TerminationException());
        try {
            run(stack);
        } catch (const brass::runtime::TerminationException&) {
            // It has unwound the stack.
        }
    }
}

uint64_t promising(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    const Func* func = functionOf(args[0]);
    if (!func) {
        runtime::rtThrowTypeError("WebAssembly.promising(): Argument 0 must be a WebAssembly exported function");
    }
    return makeFunction(&callPromising, "", static_cast<uint32_t>(func->signature->params.size()), args[0]).rawBits();
}

const ClassSpec& suspendingClass() {
    static constexpr ClassSpec kSpec{"Suspending", &constructSuspending, 1, {}, {}, {}};
    return kSpec;
}

}  // namespace bronze::wasm::api

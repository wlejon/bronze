#pragma once

#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/tls_block.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/rt_builtins.h"
#include "runtime/value.h"

extern "C" uint64_t bronze_dynamic_call(uint64_t calleeBits, uint64_t thisBits, uint32_t argc,
                                        const uint64_t* argvBits);

namespace bronze::runtime {

// A callee the RUNTIME calls many times in one operation: a sort's comparator,
// a `forEach` body, a JSON replacer.
//
// The generic route for those is `bronze_dynamic_call`, and per element it
// re-answers a question that cannot have changed since the last element: is
// this value an object, is it a function rather than a proxy, does its arity
// fit the argument count. A comparator cannot become a proxy between two
// comparisons — the sort holds the one value it was given — so the ladder is
// re-run 54,000 times a frame on three.js's render list for one answer.
//
// `DirectCallee` asks once. What it may NOT do is cache the answer as a
// pointer: the collector moves function objects, and `code`/`env_record` read
// before an allocating call are addresses from before it. So the binding is a
// FACT (this value is an ordinary function whose arity fits), and the two
// fields are re-read through the caller's root on every call — two loads,
// against a guard ladder plus an out-of-line helper entry. What the entry
// itself looks up per call (the enter hook, the TLS block) is the thread's
// and not the callee's, so the bind takes it once too (JsEntryContext).
//
// The `NewTargetScope(undefined)` push is the other half, and the expensive
// half — a rooted slot and a linked-list link, per call, measured at about
// 5.5 ns of the 66 a three.js render-list comparison costs. It moves OUT of
// the per-element loop and around the whole operation, which the caller does
// (see builtin_array_sort.cpp) rather than this class, because the scope's
// extent is a fact about the operation and not about one call.
//
// That is a real change and not a free one, so it is spelled out. The old
// shape pushed and POPPED per call, so anything the runtime ran between two
// calls — `ToNumber` of a comparator's answer, which can reach a user
// `valueOf` — saw whatever new.target was ambient outside the sort. Under one
// hoisted scope it sees `undefined`. Undefined is what 13.3.12 says a plain
// call's new.target is, and every one of these calls IS a plain call, so the
// hoisted answer is the correct one; the per-call shape was reporting a
// constructor's new.target to a function the constructor never constructed.
// The caller does the hoist unconditionally. `array_sort_callout` pins the
// answer.
class DirectCallee {
public:
    // True when `callee` is an ordinary function object that `argc` arguments
    // reach without padding and whose call does not throw by construction —
    // the exact condition under which `bronze_dynamic_call` would have called
    // `fn->code` directly. Everything
    // else (a proxy, a non-function, a callee needing under-arity padding)
    // answers false, and the caller keeps the helper for every element.
    //
    // `arity == 0` is the variadic native's marking, not "takes nothing":
    // fn.h explains why, and the helper reads it the same way.
    bool bind(Value callee, uint32_t argc) noexcept {
        bound_ = false;
        if (!callee.isObject()) return false;
        HeapObjectHeader* hdr = callee.asObject<HeapObjectHeader>();
        if (hdr->flags != HeapKind::Function) return false;
        const FunctionHeader* fn = reinterpret_cast<const FunctionHeader*>(hdr);
        if (!fn->code) return false;
        // A class constructor's call must throw (10.2.1 step 2), which only
        // the helper does; its code would run the body as a plain call.
        if ((fn->function_flags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) != 0) return false;
        if (fn->arity != 0 && argc < fn->arity) return false;
        entry_ = JsEntryContext::current();
        bound_ = true;
        return true;
    }

    bool bound() const noexcept { return bound_; }
    const JsEntryContext& entryContext() const noexcept { return entry_; }

    // `calleeRoot` must be the SAME value `bind` accepted, held in a root
    // across every allocation since — which is what makes re-reading the two
    // header fields here safe rather than merely usual.
    uint64_t call(Rooted<Value>& calleeRoot, uint64_t thisBits, uint32_t argc,
                  const uint64_t* argv) const {
        FunctionHeader* fn = calleeRoot.get().asObject<FunctionHeader>();
        return rtEnterJsIn(entry_, fn->code, fn->env_record.rawBits(), thisBits, argc, argv);
    }

private:
    bool bound_ = false;
    // Looked up once at the bind, for the whole operation (fn.h).
    JsEntryContext entry_;
};

// The callback of a method that calls it once per element with `argc`
// arguments: bound once, with the operation's new.target scope around every
// call. `fn` and `thisArg` are the caller's roots.
class ElementCallback {
public:
    ElementCallback(Rooted<Value>& fn, Rooted<Value>& thisArg, uint32_t argc) : fn_(fn), this_(thisArg) {
        direct_.bind(fn.get(), argc);
    }
    ElementCallback(const ElementCallback&) = delete;
    ElementCallback& operator=(const ElementCallback&) = delete;

    // As many arguments as were bound.
    template <typename... Args>
    Value operator()(Args... args) const {
        const uint64_t block[] = {args.rawBits()...};
        constexpr auto argc = static_cast<uint32_t>(sizeof...(args));
        if (direct_.bound()) return Value(direct_.call(fn_, this_.get().rawBits(), argc, block));
        return Value(bronze_dynamic_call(fn_.get().rawBits(), this_.get().rawBits(), argc, block));
    }

private:
    Rooted<Value>& fn_;
    Rooted<Value>& this_;
    DirectCallee direct_;
    NewTargetScope scope_{Value::fromUndefined()};
};

}  // namespace bronze::runtime

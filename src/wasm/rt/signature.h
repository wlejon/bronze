#pragma once

#include "wasm/types.h"

#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

// The process's function types. A signature is made once for each distinct list
// of parameters and results and lives as long as the process, so two functions
// of any modules have the same type exactly when their Signature is one object,
// and compiled code compares ids.

namespace bronze::wasm {

struct Signature {
    uint32_t id = 0;
    std::vector<ValType> params;
    std::vector<ValType> results;

    // Compiled once for the signature by compileSignatureThunks
    // (compile/thunks.h), null before.
    //
    // enter: a bronze_fn_code called as (Func*, ThreadContext*, 0, Slot*): it
    //   calls the function on the arguments in the slots and leaves the results
    //   there.
    // host:  Func::code of a host function: it gathers the arguments into slots
    //   and calls the runtime (helpers.h, hostCall).
    // tail:  (ThreadContext*) -> first result: runs the pending tail call.
    // drain: (ThreadContext*) -> first result: runs the pending tail call and
    //   every one that leaves in turn.
    mutable std::atomic<const void*> enter{nullptr};
    mutable std::atomic<const void*> host{nullptr};
    mutable std::atomic<const void*> tail{nullptr};
    mutable std::atomic<const void*> drain{nullptr};
};

// The one Signature of these types. Any thread.
const Signature* internSignature(std::span<const ValType> params, std::span<const ValType> results);

// "[i32 i64] -> [f64]".
std::string signatureText(const Signature& signature);

}  // namespace bronze::wasm

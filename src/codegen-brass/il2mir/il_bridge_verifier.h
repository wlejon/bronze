#pragma once

#include <brass/core/diagnostics.hpp>
#include <brass/mir/function.hpp>
#include <brass/mir/module.hpp>
#include <string>
#include <vector>

namespace il2mir {

struct BridgeVerifyError {
    std::string function_name;
    uint32_t block_id = 0;
    std::string message;
};

struct BridgeVerifyResult {
    bool ok = true;
    std::vector<BridgeVerifyError> errors;
};

// Verify Bronze IL -> Brass MIR bridge invariants on a single function or
// module:
//  1. Structural MIR verification (brass::verify_function / verify_module).
//  2. NaN-box canonicalization invariant: every bitcast_i64_f64 of an unsafe
//     f64 (one that may carry a non-canonical negative NaN > 0xFFF8FFFFFFFFFFFF)
//     must either feed a sign-masked range check (& 0x7FFFFFFFFFFFFFFF) or be
//     gated by the canonical-NaN select (f != f ? 0x7FF8000000000000 : bits)
//     so payload-carrying negative NaNs (0xFFF9..0xFFFF) never leak into
//     the NaN-box tag space (> 0xFFF8FFFFFFFFFFFF).
//  3. Unsigned NaN-box tag comparison invariant: ordering comparisons against
//     NaN-box tag boundaries (0xFFF8FFFFFFFFFFFF, 0x7FF0000000000000,
//     0x43E0000000000000, etc.) must use unsigned predicates (ult/ule/ugt/uge),
//     never signed predicates (slt/sle/sgt/sge).
//  4. Tag-mask comparison invariant: (v & 0xFFFF000000000000) == tag must
//     compare against a valid Bronze shifted tag constant.
//  5. Guard / resume-twin ABI invariants: no uncanonicalized bitcast_i64_f64
//     in guard state maps, valid non-void scalar/tagged state-map entries,
//     and matching twin `(i32, ptr) -> R` signature in module verification.
//  6. Tagged staging buffer invariant: any stack `alloca` passed as a Value
//     buffer (`argv` / `props`) to a collecting runtime helper must be
//     `alloca.tagged` so the GC scans and updates staged values.
// The module forms check the functions on up to `threads` threads (0: the
// machine's hardware threads; a small module uses one) and report in module
// order, as one thread would.
BridgeVerifyResult verify_bridge_function_detailed(const brass::Function& fn);
BridgeVerifyResult verify_bridge_module_detailed(const brass::Module& mod, size_t threads = 1);

// Strips redundant NaN-canonicalizing selects on bitcast_i64_f64(f) when f is
// proven by greatest-fixed-point analysis to never carry a 0xFFF9..0xFFFF NaN.
void strip_safe_f64_canonicalization(brass::Module& mod, size_t threads = 1);

bool verify_bridge_function(const brass::Function& fn, brass::DiagnosticReporter* diag = nullptr);
bool verify_bridge_module(const brass::Module& mod, brass::DiagnosticReporter* diag = nullptr, size_t threads = 1);

} // namespace il2mir

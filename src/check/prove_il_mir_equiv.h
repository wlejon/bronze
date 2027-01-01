#pragma once

#include <brass/mir/function.hpp>
#include <brass/verify/smt_equiv.hpp>

#include <climits>
#include <cstdint>
#include <string>
#include <vector>

#include "il/il.h"

namespace bronze::check {

/// TypedArray element kinds supported by 3-stage certified JS->IL->MIR TV.
enum class CertifiedTypedArrayKind : uint8_t {
    Int32 = 0,
    Uint32 = 1,
    Float32 = 2,
    Uint8 = 3,
};

/// Contract declaring that source parameter `paramIndex` is a non-aliasing
/// TypedArray of element kind `kind` and fixed element length `length` (`1..32`).
struct CertifiedTypedArrayParam {
    uint32_t paramIndex = 0;
    CertifiedTypedArrayKind kind = CertifiedTypedArrayKind::Int32;
    uint32_t length = 0;
};

/// Contract declaring that source parameter `paramIndex` may hold any enabled
/// NaN-boxed primitive JS value (Number in `[domainMin, domainMax]`, Bool,
/// `undefined`, or `null`).
struct CertifiedDynamicParam {
    uint32_t paramIndex = 0;
    bool allowNumber = true;
    bool allowBool = true;
    bool allowUndefined = true;
    bool allowNull = true;
};

/// Contract declaring a captured environment slot at `(depth, index)` reachable
/// from implicit parameter 0 (`__env`). When `initialized == false`, the slot
/// starts with `BRONZE_ABI_UNINITIALIZED_BITS` (TDZ sentinel).
struct CertifiedEnvSlot {
    uint32_t depth = 0;
    uint32_t index = 0;
    bool initialized = true;
    bool isDynamic = false;  // false: numeric i32 in [domainMin, domainMax]; true: NaN-boxed primitive
};

/// Options for certified Bronze IL pass TV (`IL_before == IL_after`) and
/// certified Bronze IL == Brass MIR lowering TV (`codegen-brass` / `il2mir`).
struct CertifiedIlTvOptions {
    bool strictJs32Bitwise = true;
    /// Use IEEE-754 double (JS Number) symbolic semantics on the Bronze IL side.
    /// Required when comparing against `il2mir`-lowered NaN-boxed Brass MIR.
    bool floatMode = true;
    /// Build BV queries without algebraic rewrites (`BVContext(raw_no_rewrite)`).
    bool rawNoRewrite = false;
    /// Require pure LRAT proofs (or genuine ConstantFalse) for every UNSAT VC.
    bool preferLratOnly = true;
    /// Retain canonical SAT proof payloads so zero-SAT certificate recheck succeeds.
    bool retainSatProof = true;
    /// Constrain symbolic 32-bit integer inputs to `[domainMin, domainMax]`.
    int32_t domainMin = INT32_MIN;
    int32_t domainMax = INT32_MAX;
    uint32_t maxSatConflicts = 50000;
    /// Maximum backedge unroll bound across JS AST, Bronze IL (TypedArray mode),
    /// and Brass MIR symbolic execution.
    uint32_t loopUnrollBound = 8;
    /// Optional TypedArray parameter contracts (0-based source parameter index).
    std::vector<CertifiedTypedArrayParam> typedArrayParams;
    /// Optional dynamic NaN-boxed primitive parameter contracts (0-based source param index).
    std::vector<CertifiedDynamicParam> dynamicParams;
    /// Optional captured environment record slot contracts reachable from `__env` (param 0).
    std::vector<CertifiedEnvSlot> envSlots;
    /// Allow `try`/`catch` handlers, `throw`, `exc.take`, and `invoke`/`landing_pad`.
    bool allowExceptions = false;
};

/// Certified Bronze IL optimizer pass translation validation (`beforeFn == afterFn`)
/// over shared symbolic inputs inside one `brass::verify::BVContext`, emitting
/// independently verified LRAT/ConstantFalse certificates for return value
/// (exact IEEE-754 SameValue distinguishing -0.0 from +0.0), JS value kind,
/// throw behavior, and loop-unroll completeness. Restricted to pure primitive
/// functions (no heap/string/object/closure/global/rest/arguments effects).
brass::verify::CertifiedMirEquivResult proveIlPassEquivCertified(
    const il::Module& beforeMod,
    const il::Function& beforeFn,
    const il::Module& afterMod,
    const il::Function& afterFn,
    const CertifiedIlTvOptions& opts = {});

/// Zero-SAT-search certificate re-verifier for `proveIlPassEquivCertified`:
/// re-derives the exact same Bronze IL pass VCs and checks every VC's SMT-LIB2
/// SHA-256, canonical DIMACS CNF SHA-256, and LRAT proof with zero SAT search.
bool verifyIlPassCertificate(
    const il::Module& beforeMod,
    const il::Function& beforeFn,
    const il::Module& afterMod,
    const il::Function& afterFn,
    const brass::verify::CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts = {},
    std::string* errOut = nullptr);

/// Certified Bronze IL == Brass MIR (`il2mir`) lowering translation validation:
/// symbolically executes `ilFn` via `SymbolicIlBuilder` and `mirFn` via
/// `brass::verify::symbolically_execute_mir_region` in the SAME `BVContext`,
/// proving return value (under exact Bronze NaN-boxing ABI and SameValue
/// `-0.0 != +0.0` semantics), exception/trap behavior, unreachability of
/// unmodeled runtime slow paths, absence of non-local memory stores, and
/// loop-unroll completeness with LRAT certificates.
/// Requires `opts.floatMode == true`. Pre-seeds `tls->stack_limit = 0` to model
/// normal non-stack-overflow execution.
brass::verify::CertifiedMirEquivResult proveIlToBrassMirEquivCertified(
    const il::Module& ilMod,
    const il::Function& ilFn,
    const brass::Function& mirFn,
    const CertifiedIlTvOptions& opts = {});

/// Zero-SAT-search certificate re-verifier for `proveIlToBrassMirEquivCertified`.
bool verifyIlToBrassMirCertificate(
    const il::Module& ilMod,
    const il::Function& ilFn,
    const brass::Function& mirFn,
    const brass::verify::CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts = {},
    std::string* errOut = nullptr);

}  // namespace bronze::check

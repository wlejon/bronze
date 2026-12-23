#pragma once

#include "check/prove_il_mir_equiv.h"
#include "il/il.h"

#include <verify/bv_solver.hpp>
#include <verify/mir_sym_exec.hpp>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace bronze::check {

inline constexpr uint32_t kMaxCertifiedTypedArrayLength = 32;
inline constexpr uint64_t kMirSymTaTlsBase = 0x7FFE000000000000ULL;
inline constexpr uint64_t kMirSymTaTblBase = 0x0000080000000000ULL;
inline constexpr uint64_t kMirSymTaShapeBase = 0x0000090000000000ULL;
inline constexpr uint64_t kMirSymTaHdrBase = 0x0000100000000000ULL;
inline constexpr uint64_t kMirSymTaDataBase = 0x0000200000000000ULL;
inline constexpr uint64_t kMirSymTaHdrStride = 0x1000ULL;
inline constexpr uint64_t kMirSymTaDataStride = 0x10000ULL;

uint32_t taElemBytes(CertifiedTypedArrayKind kind) noexcept;
uint32_t taElemBitWidth(CertifiedTypedArrayKind kind) noexcept;
int32_t taAbiKind(CertifiedTypedArrayKind kind) noexcept;
const char* taKindName(CertifiedTypedArrayKind kind) noexcept;

bool validateTypedArrayParams(const CertifiedIlTvOptions& opts, size_t nParams, std::string& errOut);

struct CertifiedTaBuffer {
    uint32_t paramIndex = 0;
    CertifiedTypedArrayKind kind = CertifiedTypedArrayKind::Int32;
    uint32_t length = 0;
    std::vector<brass::verify::BVNodeId> elems;  // native 32-bit or 8-bit BV per element
};

struct CertifiedTaState {
    std::vector<CertifiedTaBuffer> buffers;
    brass::verify::BVNodeId oob = 0;     // 1-bit BV: any out-of-bounds or non-int32 index access
    brass::verify::BVNodeId badVal = 0;  // 1-bit BV: non-Number or out-of-i64-range integer store

    void initFromSpecs(brass::verify::BVContext& ctx,
                       const std::vector<CertifiedTypedArrayParam>& specs);

    const CertifiedTaBuffer* findByParam(uint32_t paramIndex, size_t* outSlot = nullptr) const noexcept;

    brass::verify::BVNodeId readElementF64(brass::verify::BVContext& ctx,
                                           size_t slotIdx,
                                           brass::verify::BVNodeId idxF64,
                                           brass::verify::BVNodeId idxKind,
                                           brass::verify::BVNodeId guard);

    void writeElementF64(brass::verify::BVContext& ctx,
                         size_t slotIdx,
                         brass::verify::BVNodeId idxF64,
                         brass::verify::BVNodeId idxKind,
                         brass::verify::BVNodeId valF64,
                         brass::verify::BVNodeId valKind,
                         brass::verify::BVNodeId guard);

    std::vector<std::vector<brass::verify::BVNodeId>> snapshotElems() const;
    void restoreElems(const std::vector<std::vector<brass::verify::BVNodeId>>& snap);
    void mergeElems(brass::verify::BVContext& ctx,
                    brass::verify::BVNodeId cond,
                    const std::vector<std::vector<brass::verify::BVNodeId>>& thenSnap,
                    const std::vector<std::vector<brass::verify::BVNodeId>>& elseSnap);
};

/// Build a 1-bit BV predicate that holds iff any TypedArray element in `a` and `b`
/// differs (bit-exact for Int32/Uint32/Uint8; IEEE-754 SameValue for Float32).
brass::verify::BVNodeId buildTaBuffersDiff(brass::verify::BVContext& ctx,
                                           const CertifiedTaState& a,
                                           const CertifiedTaState& b);

/// Seed `InitMemEnv` with TLS `ta_length_tbl`, `proto_epoch`, TypedArray object headers,
/// and initial backing data bytes matching `initialState`, and return the NaN-boxed
/// object-tagged `BVNodeId` for each TypedArray slot (indexed by `slotIdx`).
std::vector<brass::verify::BVNodeId> seedMirTypedArrayEnv(
    brass::verify::BVContext& ctx,
    const CertifiedTaState& initialState,
    brass::verify::InitMemEnv& initMem);

/// Validate every non-local store in `mirStores` lies within one of the declared
/// TypedArray data buffers (otherwise sets `outExternalStore`), and compare the final
/// bytes of every TypedArray element in `(initMem, mirStores)` against `expectedState`.
void checkMirTypedArrayFinalState(
    brass::verify::BVContext& ctx,
    const CertifiedTaState& expectedState,
    const brass::verify::InitMemEnv& initMem,
    const std::vector<brass::verify::SymStore>& mirStores,
    brass::verify::BVNodeId& outExternalStore,
    brass::verify::BVNodeId& outBufferDiff);

/// Validate that `fn` (and any pure helpers it calls) uses only pure primitives
/// (and pinned Math.* / FunctionRef when `allowDynamicMathAndFuncRef` is true).
bool checkPureIlForTv(const il::Module& mod,
                      const il::Function& fn,
                      bool floatMode,
                      bool allowDynamicMathAndFuncRef,
                      std::string& reasonOut);

/// Validate that `fn` (and any pure helpers it calls) uses only pure primitives and
/// TypedArray ops (`ElemGet`, `ElemSet`, `PropGet "length"`, `IsTypedArray`,
/// `TypedLength`, `TypedLoad`, `TypedStore`) with non-escaping TypedArray parameters.
bool checkTypedArrayIlFunction(const il::Module& mod,
                               const il::Function& fn,
                               const std::vector<CertifiedTypedArrayParam>& taSpecs,
                               bool allowDynamicMathAndFuncRef,
                               std::string& reasonOut);

/// Execute `fn` symbolically over `(argNodes, initialTaState)` in exact IEEE-754
/// float mode with explicit TypedArray element arrays, bounds checks, and `opts.loopUnrollBound`.
bool runTypedArrayIlSymbolic(
    brass::verify::BVContext& ctx,
    const il::Module& mod,
    const il::Function& fn,
    const std::vector<brass::verify::BVNodeId>& argNodes,
    const CertifiedTaState& initialTaState,
    const CertifiedIlTvOptions& opts,
    brass::verify::BVNodeId& outRet,
    brass::verify::BVNodeId& outKind,
    brass::verify::BVNodeId& outThrew,
    brass::verify::BVNodeId& outExceed,
    CertifiedTaState& outTaState,
    std::string& reasonOut);

}  // namespace bronze::check

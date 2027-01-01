#pragma once

#include "check/prove_il_mir_equiv.h"
#include "il/il.h"

#include <brass/mir/function.hpp>
#include <brass/verify/smt_equiv.hpp>

#include <cstdint>
#include <string>

namespace bronze::check {

inline constexpr uint64_t kMirSymRichTlsBase = 0x7FFE000000000000ULL;
inline constexpr uint64_t kMirSymEnvBase = 0x0000300000000000ULL;
inline constexpr uint64_t kMirSymEnvStride = 0x1000ULL;
inline constexpr uint64_t kMirSymTdzErrToken = 0xFFFF0000000000F1ULL;

inline bool usesRichIlMirTv(const CertifiedIlTvOptions& opts) noexcept {
    return !opts.dynamicParams.empty() || !opts.envSlots.empty() || opts.allowExceptions;
}

brass::verify::CertifiedMirEquivResult proveRichIlPassEquivCertified(
    const il::Module& beforeMod,
    const il::Function& beforeFn,
    const il::Module& afterMod,
    const il::Function& afterFn,
    const CertifiedIlTvOptions& opts);

bool verifyRichIlPassCertificate(
    const il::Module& beforeMod,
    const il::Function& beforeFn,
    const il::Module& afterMod,
    const il::Function& afterFn,
    const brass::verify::CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts,
    std::string* errOut);

brass::verify::CertifiedMirEquivResult proveRichIlToBrassMirEquivCertified(
    const il::Module& ilMod,
    const il::Function& ilFn,
    const brass::Function& mirFn,
    const CertifiedIlTvOptions& opts);

bool verifyRichIlToBrassMirCertificate(
    const il::Module& ilMod,
    const il::Function& ilFn,
    const brass::Function& mirFn,
    const brass::verify::CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts,
    std::string* errOut);

}  // namespace bronze::check

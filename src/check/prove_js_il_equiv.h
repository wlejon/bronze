#pragma once

#include <brass/verify/smt_equiv.hpp>

#include <string>
#include <string_view>

#include "ast/ast.h"
#include "check/prove_il_mir_equiv.h"
#include "il/il.h"

namespace bronze::check {

/// Independently verify semantic equivalence between a parsed JavaScript AST
/// function (`astFn`) and its lowered Bronze IL function (`ilFn`) inside a
/// shared `brass::verify::BVContext`, emitting LRAT/ConstantFalse certificates
/// for return value (exact IEEE-754 SameValue distinguishing `-0.0` from `+0.0`),
/// JS primitive kind (`Number`, `Bool`, `Undefined`, `Null`), exception behavior,
/// and bounded-loop completeness.
///
/// Covers core control flow (`if`/`else`, `?:`, `&&`/`||`/`??`, `switch` with
/// arbitrary `default:` and fallthrough, bounded `for`/`while`/`do...while` with
/// `break`/`continue`, block-scoped `let`/`const` shadowing, early `return`) and
/// ECMA-262 primitive coercions (`ToBoolean`, `ToNumber`, `ToInt32`, `ToUint32`,
/// unary `!`/`~`/`+`/`-`/`void`/`++`/`--`, arithmetic, bitwise/shifts, strict &
/// abstract equality, compound assignments). Fail-closed (`Unsupported`) on
/// closures, heap/object/string effects, `var` hoisting, or unsupported syntax.
brass::verify::CertifiedMirEquivResult proveJsToIlEquivCertified(
    const ast::FunctionDecl& astFn,
    const il::Module& ilMod,
    const il::Function& ilFn,
    const CertifiedIlTvOptions& opts = {});

/// Zero-SAT-search certificate re-verifier for `proveJsToIlEquivCertified`.
bool verifyJsToIlCertificate(
    const ast::FunctionDecl& astFn,
    const il::Module& ilMod,
    const il::Function& ilFn,
    const brass::verify::CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts = {},
    std::string* errOut = nullptr);

/// Convenience wrapper: parses `jsSource`, finds the function `ilFn` was lowered
/// from by its source text (a declaration at any depth, an arrow, a method, an
/// accessor; js_il_detail::findJsFunction), and runs
/// `proveJsToIlEquivCertified`.
brass::verify::CertifiedMirEquivResult proveJsSourceToIlEquivCertified(
    std::string_view jsSource,
    const il::Module& ilMod,
    const il::Function& ilFn,
    const CertifiedIlTvOptions& opts = {});

/// Zero-SAT-search certificate re-verifier for `proveJsSourceToIlEquivCertified`.
bool verifyJsSourceToIlCertificate(
    std::string_view jsSource,
    const il::Module& ilMod,
    const il::Function& ilFn,
    const brass::verify::CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts = {},
    std::string* errOut = nullptr);

}  // namespace bronze::check

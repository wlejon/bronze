#pragma once

#include <optional>
#include <string>
#include <vector>

#include "ast/ast.h"
#include "support/diagnostics.h"
#include "types/result.h"

namespace bronze::types {

// Runs inference over a parsed module and returns the side table lowering
// reads. The AST is not mutated.
//
// Failing to prove something is never a failure: it is a fallback to
// `Dynamic`, which is the designed answer. `std::nullopt` means an internal
// impossibility was hit — an AST node kind the analysis does not know, or a
// fixpoint that did not converge — and a diagnostic naming it is in `diags`.
//
// `hostGlobals` is the `--host-globals` manifest, when the caller has one: a
// host that registers its own `Math`, `Number`, `Float64Array` or
// `Float32Array` replaces the builtin the builtin-identity proofs name, so
// those proofs are withheld. Null means no manifest. Nothing else withholds
// `Math` and `Number` but a declaration of the name in the program: every
// thread's builtins are locked down (runtime/lockdown.h), the two objects
// frozen behind read-only global bindings, so no text of the program's can
// change what the names mean.
std::optional<InferenceResult> inferModule(const ast::Module& module, DiagnosticSink& diags,
                                           const std::vector<std::string>* hostGlobals = nullptr);

// Syntactic-only subset of `inferModule` that populates the two tables
// `Lowerer` actually reads (`classLayouts` and `moduleLiterals`) without
// running the multi-round interprocedural flow fixpoint.
InferenceResult inferForLowering(const ast::Module& module,
                                 const std::vector<std::string>* hostGlobals = nullptr);

}  // namespace bronze::types

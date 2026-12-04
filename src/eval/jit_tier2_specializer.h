#pragma once

#include <memory>
#include <string>

#include "il/il.h"

namespace bronze {
class BrassTieredProgram;
}

namespace bronze::eval {

// Installs a live in-memory IC + slow-counter Tier-2 module provider on
// `program`'s Brass MultiTierPipeline. When a hot function crosses Tier-2's
// threshold, its live IC & slow-counter ranges are snapshotted on the mutator
// thread, specialized via opt::optimizeModule on a CompilePool worker, and
// lowered into a compact MIR module (specialized root + resume twin(s)) with
// private cell/IC backing memory owned by the FunctionHandle.
void installLiveTier2Specializer(BrassTieredProgram& program,
                                 std::shared_ptr<const il::Module> baseIl,
                                 const std::string& entrySymbol);

}  // namespace bronze::eval

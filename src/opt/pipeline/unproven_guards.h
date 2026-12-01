#pragma once

#include <string>

#include "il/il.h"
#include "opt/pipeline/pipeline.h"

namespace bronze::opt {

// Walks speculated functions (or functions matching `options.reportFnFilter`)
// after optimization and formats a ranked report of surviving dynamic guards,
// checked conversions, and why FactEnv/IndexFacts/LICM did not fold them.
std::string analyzeUnprovenGuards(const il::Module& module, const OptimizeOptions& options);

}  // namespace bronze::opt

#include "codegen-brass/tier_functions.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "codegen-brass/brass_backend.h"
#include "support/tier_policy.h"

namespace bronze::codegen {

namespace {

std::string placeOf(const il::Module& module, const il::Function& fn) {
    if (fn.sourceEnd == 0 || fn.sourceFile >= module.sourceFiles.size() || fn.sourceFile >= module.lineTables.size()) {
        return {};
    }
    return module.sourceFiles[fn.sourceFile] + ":" +
           std::to_string(module.lineTables[fn.sourceFile].lineCol(fn.sourceBegin).line);
}

}  // namespace

std::function<bool(uint32_t)> tierFilter(const il::Module& module) {
    const support::TierPolicy& policy = support::tierPolicy();
    if (policy.skipped.empty() && policy.listPath.empty()) return {};
    const std::vector<std::string> names = computeUniqueFunctionNames(module);
    if (!policy.listPath.empty()) {
        std::vector<std::string> lines;
        for (size_t i = 0; i < module.functions.size(); ++i) {
            const il::Function& fn = module.functions[i];
            if (fn.isExternal || fn.blocks.empty()) continue;
            lines.push_back(names[i] + "\t" + (fn.isEntryPoint ? "(top level)" : fn.displayName) + "\t" +
                            placeOf(module, fn));
        }
        support::appendTierList(lines);
    }
    if (policy.skipped.empty()) return {};
    auto allowed = std::make_shared<std::vector<char>>(names.size());
    for (size_t i = 0; i < names.size(); ++i) (*allowed)[i] = policy.mayOptimize(names[i]) ? 1 : 0;
    // A function the optimizer adds later is not one of these.
    return [allowed](uint32_t fn) { return fn >= allowed->size() || (*allowed)[fn] != 0; };
}

}  // namespace bronze::codegen

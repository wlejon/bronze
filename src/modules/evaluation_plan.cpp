// The order a graph's modules are evaluated in where some of them wait
// (modules.h EvaluationPlan).

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "ast/ast.h"
#include "ast/queries.h"
#include "modules/commonjs.h"
#include "modules/graph.h"

namespace bronze::modules {

std::vector<uint16_t> importedModules(const ModuleFile& file) {
    std::vector<uint16_t> out;
    const auto follow = [&](const std::string& key) {
        if (const auto dep = file.deps.find(key); dep != file.deps.end()) out.push_back(dep->second);
    };
    for (const auto* imp : file.imports) follow(edgeKey(*imp));
    for (const auto* exp : file.exports) {
        if (exp->hasFrom) follow(edgeKey(exp->fromSpecifier, exp->attributeType));
    }
    // What is left is what it reaches by `import()`, where the program holds
    // that too (ModuleOptions::importsAtRun is off): evaluated before the file,
    // whose namespace bindings read it. A CommonJS file's are its requires.
    if (file.commonjs) return out;
    for (const auto& [key, dep] : file.deps) {
        if (std::ranges::find(out, dep) == out.end()) out.push_back(dep);
    }
    return out;
}

// ECMA-262 16.2.1.6.1.3.1 InnerModuleEvaluation, step 16: the modules of a cycle
// of imports are evaluated when its root is, the member the load came to first.
// Until then they wait for it, and what it throws all of them throw.
std::vector<std::vector<uint16_t>> evaluatedAfter(const Graph& graph) {
    struct State {
        uint32_t index = 0, ancestor = 0;  // [[DFSIndex]], from 1, and [[DFSAncestorIndex]]
        bool onStack = false;
    };
    std::vector<State> states(graph.modules.size());
    std::vector<uint16_t> stack;
    std::vector<std::vector<uint16_t>> after(graph.modules.size());
    uint32_t next = 1;
    const auto visit = [&](const auto& self, uint16_t id) -> void {
        states[id] = {next, next, true};
        ++next;
        stack.push_back(id);
        for (const uint16_t dep : importedModules(*graph.modules[id])) {
            if (graph.modules[dep]->isExternal) continue;
            if (states[dep].index == 0) self(self, dep);
            if (states[dep].onStack) states[id].ancestor = std::min(states[id].ancestor, states[dep].ancestor);
        }
        if (states[id].ancestor != states[id].index) return;
        uint16_t member = 0;
        do {
            member = stack.back();
            stack.pop_back();
            states[member].onStack = false;
            after[id].push_back(member);
        } while (member != id);
    };
    // From the entry, as the load went.
    for (auto it = graph.evaluationOrder.rbegin(); it != graph.evaluationOrder.rend(); ++it) {
        if (states[*it].index == 0 && !graph.modules[*it]->isExternal) visit(visit, *it);
    }
    return after;
}

bool planEvaluation(const Graph& graph, EvaluationPlan& plan) {
    for (const uint16_t id : graph.evaluationOrder) {
        const ModuleFile& file = *graph.modules[id];
        // A require() calls into the program the file is in, so a graph that has
        // one is a program of its own.
        if (file.commonjs && (id == 0 || !file.commonjs->specifiers.empty() ||
                              !(file.commonjs->evaluated || file.commonjs->published))) {
            return false;
        }
        for (const auto* imp : file.imports) {
            if (imp->isRequire) return false;
        }
    }
    constexpr size_t kNone = SIZE_MAX;
    const std::vector<std::vector<uint16_t>> after = evaluatedAfter(graph);
    std::vector<size_t> stepOf(graph.modules.size(), kNone);
    std::vector<bool> suspends;  // by step: its last module awaits
    std::vector<bool> awaiting(graph.modules.size());  // by module: it is that one, or of its cycle
    std::vector<EvaluationStep>& steps = plan.steps;
    const auto isLate = [&](size_t step) {
        return suspends[step] || !steps[step].after.empty() || !steps[step].waitsFor.empty();
    };
    const auto holds = [](const auto& all, const auto& some) {
        return std::includes(all.begin(), all.end(), some.begin(), some.end());
    };
    for (const uint16_t root : graph.evaluationOrder) {
        if (after[root].empty()) continue;
        if (graph.modules[root]->commonjs && graph.modules[root]->commonjs->published) continue;
        bool awaits = false, isEntry = false;
        std::set<size_t> needs;
        std::set<std::string> outside;
        for (const uint16_t member : after[root]) {
            awaits |= ast::containsYield(graph.modules[member]->ast->body);
            isEntry |= member == 0;
            for (const uint16_t dep : importedModules(*graph.modules[member])) {
                if (graph.modules[dep]->isRunning) outside.insert(graph.modules[dep]->displayName);
                if (stepOf[dep] == kNone) continue;
                // What comes before the one that awaits has been evaluated when
                // the step suspends.
                if (suspends[stepOf[dep]] && !awaiting[dep]) continue;
                needs.insert(stepOf[dep]);
            }
        }
        const size_t last = steps.size() - 1;  // where there is one
        const bool needsLast = !steps.empty() && needs.contains(last);
        std::set<size_t> waits;
        for (const size_t step : needs) {
            if (!(needsLast && step == last) && isLate(step)) waits.insert(step);
        }
        // It is evaluated right after the step before it where nothing can come
        // between the two: that one does not suspend, and it waits for what
        // that one waits for. What starts a program may follow what suspends,
        // since nothing waits for that alone. And what suspends does not follow
        // what waits: others may wait for that and not for it.
        bool joins = !steps.empty() && (!suspends[last] || (isEntry && needsLast)) && !(awaits && !isEntry && isLate(last));
        if (joins && needsLast) {
            joins = holds(steps[last].after, waits) && holds(steps[last].waitsFor, outside);
        } else if (joins) {
            joins = std::ranges::equal(steps[last].after, waits) && std::ranges::equal(steps[last].waitsFor, outside);
        }
        if (!joins) {
            if (needsLast && isLate(last)) waits.insert(last);
            steps.push_back({});
            suspends.push_back(false);
            steps.back().after.assign(waits.begin(), waits.end());
            steps.back().waitsFor.assign(outside.begin(), outside.end());
        }
        const size_t into = steps.size() - 1;
        suspends[into] = suspends[into] || awaits;
        EvaluationStep& step = steps[into];
        for (const size_t needed : needs) {
            if (needed != into && std::ranges::find(step.needs, needed) == step.needs.end()) step.needs.push_back(needed);
        }
        for (const uint16_t member : after[root]) {
            stepOf[member] = into;
            awaiting[member] = awaits;
            const ModuleFile& file = *graph.modules[member];
            std::vector<std::string>& imports = plan.imports[file.displayName];
            for (const uint16_t dep : importedModules(file)) imports.push_back(graph.modules[dep]->displayName);
            if (member == 0) step.entry = true;
            else (file.commonjs ? step.data : step.modules).push_back(file.displayName);
        }
    }
    if (steps.size() == 1 && steps[0].waitsFor.empty()) steps.clear();
    return !steps.empty();
}

}  // namespace bronze::modules

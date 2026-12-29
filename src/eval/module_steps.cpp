// A program whose modules wait at a top-level `await` before others have run
// (modules::EvaluationPlan), evaluated as ECMA-262 16.2.1.6.1.3 has it: what
// imports such a module waits for it, and everything else goes on.
//
// Each step is compiled as a program when its turn comes, with the modules
// evaluated until then read from the realm's registry. The registry has every
// module of the graph before the first runs, so that an `import()` made
// meanwhile waits for this program's instance of a module and makes none.

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "embed/embed.h"
#include "eval/eval.h"
#include "eval/eval_internal.h"
#include "runtime/module_registry.h"
#include "runtime/promise.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"

namespace bronze::eval::detail {

namespace {

template <typename T>
bool holds(const std::vector<T>& all, const T& one) {
    return std::ranges::find(all, one) != all.end();
}

thread_local std::unordered_map<uint64_t, Settled> g_waiting;
thread_local uint64_t g_waits = 0;

template <bool kRejected>
uint64_t settled(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> value{argc ? Value::fromRawBits(argv[0]) : Value::fromUndefined()};
    const auto it = g_waiting.find(static_cast<uint64_t>(Value::fromRawBits(env).asNumber()));
    if (it != g_waiting.end()) {
        const Settled then = std::move(it->second);
        g_waiting.erase(it);
        then(value.get(), kRejected);
    }
    return Value::fromUndefined().rawBits();
}

struct Step {
    enum class State : uint8_t { Waiting, Running, Ran, Failed };
    modules::EvaluationStep what;
    std::string unit;
    embed::Persistent end;  // the promise of its end
    size_t waits = 0;       // how much it still waits for
    State state = State::Waiting;
};

struct Evaluation : std::enable_shared_from_this<Evaluation> {
    EvalOptions options;
    CompiledScript script;
    Settled done;
    std::string entryPath;
    std::vector<Step> steps;
    embed::ModuleHandle handle = 0;
    uint64_t registry = runtime::rtModuleRegistryGeneration();

    void begin() {
        for (Step& step : steps) {
            // The same name in every run, which the code cache keys it by, and
            // no other's: a module is evaluated in one step.
            step.unit = options.filename + " step " +
                        (step.what.modules.empty() ? std::to_string(&step - steps.data() + 1) : step.what.modules[0]);
            step.end.set(runtime::rtNewPromise());
            runtime::rtMarkPromiseHandled(step.end.get());
            for (const std::string& path : step.what.modules) runtime::rtModuleClaim(path, step.unit, step.end.get());
            if (step.what.entry && !entryPath.empty()) runtime::rtModuleClaim(entryPath, step.unit, step.end.get());
            step.waits = step.what.after.size() + step.what.waitsFor.size();
        }
        const auto self = shared_from_this();
        for (size_t k = 0; k < steps.size(); ++k) {
            if (steps[k].state != Step::State::Waiting) continue;
            for (const std::string& path : steps[k].what.waitsFor) {
                const Value completion = runtime::rtModuleCompletion(path);
                if (!completion.isObject()) {
                    --steps[k].waits;
                    continue;
                }
                whenSettled(completion, [self, k](Value value, bool rejected) {
                    if (rejected) self->failed(k, value);
                    else self->oneLess(k);
                });
            }
            if (steps[k].waits != 0) continue;
            start(k);
            if (steps[k].state != Step::State::Failed) continue;
            // One that throws without waiting ends the evaluation: what comes
            // after it is not evaluated, and can be another time.
            for (size_t rest = k + 1; rest < steps.size(); ++rest) {
                if (steps[rest].state != Step::State::Waiting) continue;
                steps[rest].state = Step::State::Failed;
                runtime::rtModuleReleaseUnit(steps[rest].unit);
            }
            return;
        }
    }

    void oneLess(size_t k) {
        if (steps[k].state == Step::State::Waiting && --steps[k].waits == 0) start(k);
    }

    void start(size_t k) {
        Step& step = steps[k];
        step.state = Step::State::Running;
        // The host has let go of the page this was loading.
        if (registry != runtime::rtModuleRegistryGeneration()) return;
        EvalOptions one = options;
        one.madeByImport = true;  // no jobs are run in between
        one.moduleHandle = handle;
        one.livesForProcess |= handle != 0;  // as a program with a handle does
        one.publishEntry = !entryPath.empty();
        one.part = modules::EvaluationPart{step.what.modules, step.what.entry, step.unit};
        one.part->modules.insert(one.part->modules.end(), step.what.data.begin(), step.what.data.end());
        const auto others = [&](std::vector<std::string> paths) {
            std::erase_if(paths, [&](const std::string& path) {
                return (step.what.entry && path == entryPath) || holds(step.what.modules, path);
            });
            return paths;
        };
        one.externalModules = others(runtime::rtModuleRegistryPaths());
        one.runningModules = others(runtime::rtModuleRegistryRunning());
        one.externalModulesCaptured = true;
        const auto compile = [&] { return script.compileStep(one); };
        auto compiled = options.compilesSteps ? options.compilesSteps(compile) : compile();
        // Or has done so while it waited for the compile.
        if (registry != runtime::rtModuleRegistryGeneration()) return;
        const embed::CallResult result = runCompiledScript(std::move(compiled), one);
        if (result.thrown) {
            failed(k, result.value);
        } else if (embed::isPromise(result.value)) {
            whenSettled(result.value, [self = shared_from_this(), k](Value value, bool rejected) {
                if (rejected) self->failed(k, value);
                else self->ran(k, value);
            });
        } else {
            ran(k, result.value);
        }
    }

    void ran(size_t k, Value value) {
        Rooted<Value> held{value}, end{steps[k].end.get()}, none{Value::fromUndefined()};
        steps[k].state = Step::State::Ran;
        runtime::rtResolvePromise(end, none);
        if (steps[k].what.entry) done(held.get(), false);
        for (size_t next = k + 1; next < steps.size(); ++next) {
            if (holds(steps[next].what.after, k)) oneLess(next);
        }
    }

    // What imports a module that threw has thrown the same, and what does not
    // and was not come to can be evaluated another time.
    void failImporters() {
        for (bool more = true; more;) {
            more = false;
            for (const auto& [path, imported] : script.plan.imports) {
                for (const std::string& from : imported) {
                    Value error;
                    if (runtime::rtModuleError(from, error) && runtime::rtModuleClaimFailed(path, error)) more = true;
                }
            }
        }
    }

    void failed(size_t k, Value reason) {
        if (steps[k].state == Step::State::Failed) return;
        Rooted<Value> held{reason}, end{steps[k].end.get()};
        steps[k].state = Step::State::Failed;
        runtime::rtModuleUnitFailed(steps[k].unit, held.get());
        failImporters();
        runtime::rtModuleReleaseUnit(steps[k].unit);
        runtime::rtRejectPromise(end, held);
        if (steps[k].what.entry) done(held.get(), true);
        for (size_t next = k + 1; next < steps.size(); ++next) {
            if (holds(steps[next].what.needs, k)) failed(next, held.get());
        }
    }
};

}  // namespace

void whenSettled(Value promise, Settled then) {
    const uint64_t id = ++g_waits;
    g_waiting.emplace(id, std::move(then));
    Rooted<Value> held{promise}, env{Value::fromDouble(static_cast<double>(id))}, none{Value::fromUndefined()};
    Rooted<Value> onFulfilled{runtime::rtMakeNativeClosure(settled<false>, env, 1)};
    Rooted<Value> onRejected{runtime::rtMakeNativeClosure(settled<true>, env, 1)};
    runtime::rtPerformPromiseThen(held, onFulfilled, onRejected, none);
}

void evaluateInSteps(const EvalOptions& options, CompiledScript script, Settled done) {
    const auto evaluation = std::make_shared<Evaluation>();
    evaluation->options = options;
    if (options.moduleHandleOut) {
        // One for all of the steps, which go together. The caller's variable
        // may be gone when a later one runs.
        evaluation->handle = *options.moduleHandleOut = embed::beginModuleLoad();
        embed::endModuleLoad(evaluation->handle);
        evaluation->options.moduleHandleOut = nullptr;
    }
    evaluation->done = std::move(done);
    evaluation->entryPath = script.plan.entryPath;
    evaluation->steps.resize(script.plan.steps.size());
    for (size_t k = 0; k < evaluation->steps.size(); ++k) evaluation->steps[k].what = std::move(script.plan.steps[k]);
    evaluation->script = std::move(script);
    evaluation->begin();
}

embed::CallResult evaluateInSteps(const EvalOptions& options, CompiledScript script) {
    struct Outcome {
        embed::Persistent value;
        embed::Persistent promise;  // once it is waited for
        bool settled = false, rejected = false;
    };
    const auto outcome = std::make_shared<Outcome>();
    evaluateInSteps(options, std::move(script), [outcome](Value value, bool rejected) {
        outcome->settled = true;
        outcome->rejected = rejected;
        outcome->value.set(value);
        if (!outcome->promise.get().isObject()) return;
        Rooted<Value> held{value}, promise{outcome->promise.get()};
        if (rejected) runtime::rtRejectPromise(promise, held);
        else runtime::rtResolvePromise(promise, held);
    });
    if (!outcome->settled) outcome->promise.set(runtime::rtNewPromise());
    if (!options.madeByImport) embed::drainMicrotasks();
    if (outcome->promise.get().isObject()) return {outcome->promise.get(), false};
    return {outcome->value.get(), outcome->rejected};
}

}  // namespace bronze::eval::detail

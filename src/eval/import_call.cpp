// `import()` in a program that leaves it to the run (EvalOptions::importsAtRun):
// what installDefaultDynamicHooks answers it with.
//
// The call is a program of its own, `import * as ns from "<specifier>"`, that
// resolves as the importer does and shares the realm's modules
// (runtime/module_registry.h): a module that has been evaluated is the same
// instance, one that threw throws the same, and one that cannot be found or
// compiled is refused where it is asked for.

#include <filesystem>
#include <memory>
#include <string>

#include "embed/embed.h"
#include "eval/eval.h"
#include "eval/eval_internal.h"
#include "runtime/exception.h"
#include "runtime/host_globals.h"
#include "runtime/module_registry.h"
#include "runtime/promise.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"

namespace bronze::eval::detail {

namespace {

// How the program that runs on this thread was compiled.
thread_local EvalOptions g_program;

struct Import {
    embed::Persistent promise;
    std::string specifier;
    std::string referrer;  // the importer's path
    std::string type;
    std::string path;  // the module's
};
thread_local uint64_t g_made = 0;

std::string jsText(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out + '"';
}

std::string pathOfUrl(std::string url) {
    if (url.rfind("file://", 0) != 0) return url;
    url.erase(0, 7);
    if (url.size() > 2 && url[0] == '/' && url[2] == ':') url.erase(0, 1);
    return url;
}

void settle(Import& import, Value value, bool rejected) {
    Rooted<Value> held{value}, promise{import.promise.get()};
    if (rejected) runtime::rtRejectPromise(promise, held);
    else runtime::rtResolvePromise(promise, held);
}

// The module's namespace, or what it threw; false where it has not been loaded.
// One still waiting at a top-level `await` has not been either.
bool answerFromRealm(Import& import) {
    if (Value error; runtime::rtModuleError(import.path, error)) {
        settle(import, error, true);
        return true;
    }
    Value ns;
    if (runtime::rtModuleCompletion(import.path).isObject() || !runtime::rtModuleLookup(import.path, ns)) return false;
    settle(import, ns, false);
    return true;
}

void load(const std::shared_ptr<Import>& import) {
    std::string why;
    bool named = false;
    const std::string specifier = pathOfUrl(import->specifier);
    import->path = modules::resolveForProgram(specifier, import->referrer, g_program.moduleRoots,
                                              g_program.extraModuleExtensions, g_program.settings, why, &named);
    if (!named) {
        const std::string message = "Cannot resolve module " + import->specifier + ": " + why;
        settle(*import, runtime::rtNewErrorValue(runtime::ErrorKind::TypeError, message), true);
        return;
    }
    if (import->type.empty() && !import->path.empty()) {
        if (answerFromRealm(*import)) return;
        if (const Value end = runtime::rtModuleCompletion(import->path);
            end.isObject() && runtime::rtPromiseStateOf(end) == runtime::PromiseState::Pending) {
            whenSettled(end, [import](Value reason, bool rejected) {
                if (rejected) settle(*import, reason, true);
                else load(import);
            });
            return;
        }
    }
    EvalOptions options;
    options.moduleRoots = g_program.moduleRoots;
    options.hostGlobals = g_program.hostGlobals;
    options.extraModuleExtensions = g_program.extraModuleExtensions;
    options.settings = g_program.settings;
    options.emitDebugInfo = g_program.emitDebugInfo;
    options.moduleRegistry = true;
    options.importsAtRun = true;
    options.madeByImport = true;
    options.livesWithFunctions = true;
    // Beside the importer, and never the importer: a module that imports that
    // one back is to find it, not this program.
    options.filename = import->referrer + " import() " + std::to_string(++g_made);
    const std::string with = import->type.empty() ? "" : " with { type: " + jsText(import->type) + " }";
    const std::string source = "import * as ns from " + jsText(specifier) + with + ";\nns\n";
    modules::EvaluationPlan plan;
    options.plan = &plan;
    auto script = compileScript(source, options);
    options.plan = nullptr;
    const Settled done = [import](Value value, bool rejected) { settle(*import, value, rejected); };
    if (!plan.steps.empty()) {
        const auto run = [source](const EvalOptions& step) { return evalScript(source, step); };
        evaluateInSteps(options, std::move(plan), run, done);
        return;
    }
    const embed::CallResult result = runCompiledScript(std::move(script), options);
    if (!result.thrown && embed::isPromise(result.value)) whenSettled(result.value, done);
    else done(result.value, result.thrown);
}

// `env` is the name of the global that holds the program's value.
uint64_t takeProgramValue(uint64_t env, uint64_t, uint32_t, const uint64_t*) {
    const std::string name = embed::toUtf8(Value::fromRawBits(env));
    const embed::GlobalValue left = embed::globalValue(name);
    embed::Persistent value{left.found ? left.value : Value::fromUndefined()};
    if (left.found) embed::deleteProperty(embed::globalValue("globalThis").value, name);
    return value.get().rawBits();
}

}  // namespace

Value endOfAsyncProgram(Value promise, const std::string& resName, const EvalOptions& options) {
    Rooted<Value> program{promise};
    Rooted<Value> name{embed::fromUtf8(resName)}, none{Value::fromUndefined()};
    Rooted<Value> end{runtime::rtNewPromiseCapability(none)};
    Rooted<Value> onFulfilled{runtime::rtMakeNativeClosure(takeProgramValue, name, 0)};
    runtime::rtPerformPromiseThen(program, onFulfilled, none, end);
    // The promise the program is known by, so that whoever loads it hears of its
    // end before those who found it loading.
    if (options.moduleRegistry) runtime::rtModuleUnitWaits(unitOf(options), runtime::rtCapabilityPromise(end.get()));
    return runtime::rtCapabilityPromise(end.get());
}

void noteImportingProgram(const EvalOptions& options) { g_program = options; }

Value answerImport(Value specifier, const std::string& referrerUrl, const std::string& attributeType) {
    const auto import = std::make_shared<Import>();
    import->specifier = embed::toUtf8(specifier);
    import->referrer = pathOfUrl(referrerUrl);
    import->type = attributeType;
    // Code from a string is where the program is.
    std::error_code ec;
    if (!std::filesystem::path(import->referrer).is_absolute()) {
        import->referrer = std::filesystem::absolute(g_program.filename, ec).generic_string();
    }
    import->promise.set(runtime::rtNewPromise());
    embed::Persistent answer{import->promise.get()};
    // In a job of its own, after the code that asked (13.3.10.3 ContinueDynamicImport).
    Rooted<Value> now{runtime::rtNewPromise()}, none{Value::fromUndefined()};
    runtime::rtResolvePromise(now, none);
    whenSettled(now.get(), [import](Value, bool) { load(import); });
    return answer.get();
}

}  // namespace bronze::eval::detail

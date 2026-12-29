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
#include <unordered_map>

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
    std::string unit;  // the entry of the program that loads it
};
thread_local std::unordered_map<uint64_t, std::unique_ptr<Import>> g_imports;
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

std::unique_ptr<Import> take(uint64_t env) {
    const auto it = g_imports.find(static_cast<uint64_t>(Value::fromRawBits(env).asNumber()));
    if (it == g_imports.end()) return nullptr;
    std::unique_ptr<Import> import = std::move(it->second);
    g_imports.erase(it);
    return import;
}

// `then(fulfilled, rejected)` on `promise`, for `import`.
void whenSettled(Value promise, std::unique_ptr<Import> import, NativeFunctionCode fulfilled,
                 NativeFunctionCode rejected) {
    const uint64_t id = ++g_made;
    g_imports.emplace(id, std::move(import));
    Rooted<Value> held{promise}, env{Value::fromDouble(static_cast<double>(id))}, none{Value::fromUndefined()};
    Rooted<Value> onFulfilled{runtime::rtMakeNativeClosure(fulfilled, env, 0)};
    Rooted<Value> onRejected{rejected ? runtime::rtMakeNativeClosure(rejected, env, 1) : Value::fromUndefined()};
    runtime::rtPerformPromiseThen(held, onFulfilled, onRejected, none);
}

uint64_t evaluated(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> ns{argc ? Value::fromRawBits(argv[0]) : Value::fromUndefined()};
    if (const auto import = take(env)) settle(*import, ns.get(), false);
    return Value::fromUndefined().rawBits();
}

uint64_t failed(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> reason{argc ? Value::fromRawBits(argv[0]) : Value::fromUndefined()};
    if (const auto import = take(env)) {
        settle(*import, reason.get(), true);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t load(uint64_t env, uint64_t, uint32_t, const uint64_t*) {
    std::unique_ptr<Import> import = take(env);
    if (!import) return Value::fromUndefined().rawBits();
    std::string why;
    bool named = false;
    const std::string specifier = pathOfUrl(import->specifier);
    import->path = modules::resolveForProgram(specifier, import->referrer, g_program.moduleRoots,
                                              g_program.extraModuleExtensions, g_program.settings, why, &named);
    if (!named) {
        const std::string message = "Cannot resolve module " + import->specifier + ": " + why;
        settle(*import, runtime::rtNewErrorValue(runtime::ErrorKind::TypeError, message), true);
        return Value::fromUndefined().rawBits();
    }
    if (import->type.empty() && !import->path.empty() && answerFromRealm(*import)) {
        return Value::fromUndefined().rawBits();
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
    import->unit = options.filename = import->referrer + " import() " + std::to_string(++g_made);
    const std::string with = import->type.empty() ? "" : " with { type: " + jsText(import->type) + " }";
    const embed::CallResult result =
        evalScript("import * as ns from " + jsText(specifier) + with + ";\nns\n", options);
    if (!result.thrown && embed::isPromise(result.value)) {
        whenSettled(result.value, std::move(import), evaluated, failed);
    } else {
        settle(*import, result.value, result.thrown);
    }
    return Value::fromUndefined().rawBits();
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
    if (options.moduleRegistry) runtime::rtModuleUnitWaits(options.filename, program.get());
    Rooted<Value> name{embed::fromUtf8(resName)}, none{Value::fromUndefined()};
    Rooted<Value> end{runtime::rtNewPromiseCapability(none)};
    Rooted<Value> onFulfilled{runtime::rtMakeNativeClosure(takeProgramValue, name, 0)};
    runtime::rtPerformPromiseThen(program, onFulfilled, none, end);
    return runtime::rtCapabilityPromise(end.get());
}

void noteImportingProgram(const EvalOptions& options) { g_program = options; }

Value answerImport(Value specifier, const std::string& referrerUrl, const std::string& attributeType) {
    auto import = std::make_unique<Import>();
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
    whenSettled(now.get(), std::move(import), load, nullptr);
    return answer.get();
}

}  // namespace bronze::eval::detail

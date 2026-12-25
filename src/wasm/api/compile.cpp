#include "wasm/api/internal.h"

#include "runtime/background_task.h"
#include "runtime/builtin_web_internal.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_convert.h"

#include <algorithm>
#include <exception>
#include <utility>

// The functions of the namespace: validate, compile, instantiate and their
// streaming forms. Bytes are copied when the call is made and compiled by a
// background task, whose finish() settles the promise.

namespace bronze::wasm::api {

using runtime::rtThrowTypeError;

namespace {

// Why a module that is valid by itself is not with these builtins, or "".
std::string builtinsError(const wasm::Module& module, const BuiltinOptions& builtins) {
    if (builtins.repeated) return "compile option 'builtins' names a set twice";
    for (uint32_t i = 0; i < module.imports.size(); ++i) {
        const Import& import = module.imports[i];
        const bool constant = builtins.constants && module.text(import.module) == builtins.constantsModule;
        if (!constant && !builtins.supplies(module, import)) continue;
        const bool fits = constant ? import.kind == ExternKind::Global && builtinImportFits(module, import)
                                   : builtinImportFits(module, import);
        if (fits) continue;
        return "Import #" + std::to_string(i) + " \"" + std::string(module.text(import.module)) + "\" \"" +
               std::string(module.text(import.name)) + "\": " +
               (constant ? "an imported string constant must be an immutable global of type externref"
                         : "imported builtin function has incorrect signature");
    }
    return {};
}

void append(Rooted<Value>& list, Value value) { bronze_array_append(list.get().rawBits(), value.rawBits()); }

void reject(Rooted<Value>& promise, Value reason) {
    Rooted<Value> rooted{reason};
    runtime::rtRejectPromise(promise, rooted);
}

// Runs `body`, rejecting `promise` with what it throws.
template <typename Body>
void settling(Rooted<Value>& promise, Body&& body) {
    Value caught;
    if (runtime::rtTryCatch(body, caught)) reject(promise, caught);
}

// What a compilation is for.
enum class Wanted : uint8_t { Module, Both };

const char* streamingApi(Wanted wanted) {
    return wanted == Wanted::Module ? "WebAssembly.compileStreaming()" : "WebAssembly.instantiateStreaming()";
}

// Compiles off the thread. The held value is [promise, imports].
class CompileTask final : public runtime::BackgroundTask {
public:
    CompileTask(std::vector<uint8_t> bytes, BuiltinOptions builtins, Wanted wanted, const char* api)
        : bytes_(std::move(bytes)), builtins_(std::move(builtins)), wanted_(wanted), api_(api) {}

    void run() override { result_ = compileBytes(std::move(bytes_), builtins_, api_); }

    void finish(Rooted<Value>& held) override {
        Rooted<Value> promise{listAt(held.get(), 0)};
        if (!result_.compiled) {
            reject(promise, makeError(ErrorClass::CompileError, result_.error));
            return;
        }
        settling(promise, [&] {
            const ModuleData data{result_.compiled, builtins_};
            Rooted<Value> prototype{classPrototype(ClassId::Module)};
            Rooted<Value> result{makeModule(data, prototype)};
            if (wanted_ == Wanted::Both) {
                Rooted<Value> imports{listAt(held.get(), 1)};
                Rooted<Value> instancePrototype{classPrototype(ClassId::Instance)};
                Rooted<Value> instance{instantiate(data, imports, instancePrototype, api_)};
                Rooted<Value> both{plainObject()};
                define(both, "module", result);
                define(both, "instance", instance);
                result.set(both.get());
            }
            runtime::rtResolvePromise(promise, result);
        });
    }

private:
    std::vector<uint8_t> bytes_;
    BuiltinOptions builtins_;
    Wanted wanted_;
    const char* api_;
    CompileResult result_;
};

void startCompile(Rooted<Value>& promise, Rooted<Value>& imports, std::vector<uint8_t> bytes,
                  const BuiltinOptions& builtins, Wanted wanted, const char* api) {
    Rooted<Value> held{Value(bronze_create_array(0))};
    append(held, promise.get());
    append(held, imports.get());
    runtime::rtStartBackgroundTask(std::make_unique<CompileTask>(std::move(bytes), builtins, wanted, api),
                                   held.get());
}

void requireImports(Value imports, const char* api) {
    if (!imports.isUndefined() && !imports.isObject()) {
        rtThrowTypeError(std::string(api) + ": Argument 1 must be an object");
    }
}

uint64_t validate(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    const char* api = "WebAssembly.validate()";
    std::vector<uint8_t> bytes = readBytes(args[0], api);
    const BuiltinOptions builtins = readCompileOptions(args[1], api);
    CompileError error;
    const std::unique_ptr<wasm::Module> module = decodeModule(std::move(bytes), error);
    return Value::fromBool(module && builtinsError(*module, builtins).empty()).rawBits();
}

uint64_t compile(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> promise{runtime::rtNewPromise()};
    settling(promise, [&] {
        const char* api = "WebAssembly.compile()";
        std::vector<uint8_t> bytes = readBytes(args[0], api);
        const BuiltinOptions builtins = readCompileOptions(args[1], api);
        Rooted<Value> none{Value::fromUndefined()};
        startCompile(promise, none, std::move(bytes), builtins, Wanted::Module, api);
    });
    return promise.get().rawBits();
}

uint64_t instantiateAsync(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> promise{runtime::rtNewPromise()};
    settling(promise, [&] {
        const char* api = "WebAssembly.instantiate()";
        Rooted<Value> imports{args[1]};
        if (const ModuleData* module = moduleOf(args[0])) {
            requireImports(imports.get(), api);
            Rooted<Value> prototype{classPrototype(ClassId::Instance)};
            Rooted<Value> instance{instantiate(*module, imports, prototype, api)};
            runtime::rtResolvePromise(promise, instance);
            return;
        }
        std::vector<uint8_t> bytes = readBytes(args[0], api);
        requireImports(imports.get(), api);
        const BuiltinOptions builtins = readCompileOptions(args[2], api);
        startCompile(promise, imports, std::move(bytes), builtins, Wanted::Both, api);
    });
    return promise.get().rawBits();
}

// ---------------------------------------------------------------- Streaming

// What the reactions of one streaming call share, a JS array that is their
// environment.
enum StreamSlot : uint32_t {
    kPromise,
    kImports,
    kInstantiates,
    kJsString,
    kRepeated,
    kConstantsModule,  // undefined without one
};

Wanted wantedOf(Value state) { return listAt(state, kInstantiates).asBool() ? Wanted::Both : Wanted::Module; }

uint64_t streamFailed(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> promise{listAt(Value(env), kPromise)};
    reject(promise, args[0]);
    return Value::fromUndefined().rawBits();
}

// Waits for `value`, a promise or not, and goes on with `next`.
void chain(Rooted<Value>& state, Rooted<Value>& value, bronze_fn_code next) {
    Rooted<Value> source{runtime::rtPromiseResolveValue(value)};
    Rooted<Value> fulfilled{runtime::rtMakeNativeClosure(next, state, 1)};
    Rooted<Value> failed{runtime::rtMakeNativeClosure(&streamFailed, state, 1)};
    Rooted<Value> none{Value::fromUndefined()};
    runtime::rtPerformPromiseThen(source, fulfilled, failed, none);
}

// The response's body has arrived, as an ArrayBuffer.
uint64_t streamBody(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> state{Value(env)};
    RootedArgs args{argc, argv};
    Rooted<Value> promise{listAt(state.get(), kPromise)};
    settling(promise, [&] {
        const Wanted wanted = wantedOf(state.get());
        const char* api = streamingApi(wanted);
        BuiltinOptions builtins;
        builtins.jsString = listAt(state.get(), kJsString).asBool();
        builtins.repeated = listAt(state.get(), kRepeated).asBool();
        const Value constants = listAt(state.get(), kConstantsModule);
        builtins.constants = constants.isString();
        if (builtins.constants) builtins.constantsModule = utf8(constants);
        Rooted<Value> imports{listAt(state.get(), kImports)};
        startCompile(promise, imports, readBytes(args[0], api), builtins, wanted, api);
    });
    return Value::fromUndefined().rawBits();
}

// Whether a Content-Type, as a header list gives it, is WebAssembly's: the
// essence alone, no parameters.
bool isWasmType(std::string type) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!type.empty() && space(type.back())) type.pop_back();
    type.erase(type.begin(), std::find_if_not(type.begin(), type.end(), space));
    for (char& c : type) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return type == "application/wasm";
}

// The method `name` of `object` called with `args`; undefined when it has none.
Value callMethod(Rooted<Value>& object, const char* name, std::span<const uint64_t> args) {
    const Value method = get(object, name);
    if (!runtime::rtIsCallableValue(method)) return Value::fromUndefined();
    return Value(bronze_dynamic_call(method.rawBits(), object.get().rawBits(), static_cast<uint32_t>(args.size()),
                                     args.data()));
}

// The response has arrived. A host may bring its own Response class, so one is
// known by what is read of it here. The words are those of Chrome, which names
// `compile` for both functions.
uint64_t streamResponse(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> state{Value(env)};
    RootedArgs args{argc, argv};
    Rooted<Value> promise{listAt(state.get(), kPromise)};
    settling(promise, [&] {
        const std::string failed = "Failed to execute 'compile' on 'WebAssembly': ";
        const std::string notResponse =
            failed + "An argument must be provided, which must be a Response or Promise<Response> object";
        if (!args[0].isObject()) rtThrowTypeError(notResponse);
        Rooted<Value> response{args[0]};
        Rooted<Value> headers{get(response, "headers")};
        if (!headers.get().isObject()) rtThrowTypeError(notResponse);
        RootedBlock name(1);
        name.set(0, runtime::rtMakeString("Content-Type"));
        Rooted<Value> type{callMethod(headers, "get", {name.data(), 1})};
        if (!runtime::rtIsCallableValue(get(response, "arrayBuffer"))) rtThrowTypeError(notResponse);
        const std::string mime = type.get().isString() ? utf8(type.get()) : std::string();
        const Value ok = get(response, "ok");
        if (!bronze_truthy(ok.rawBits())) rtThrowTypeError(failed + "HTTP status code is not ok");
        if (!isWasmType(mime)) {
            rtThrowTypeError(failed + "Incorrect response MIME type. Expected 'application/wasm'.");
        }
        const Value used = get(response, "bodyUsed");
        if (bronze_truthy(used.rawBits())) {
            rtThrowTypeError(failed + "Cannot compile WebAssembly.Module from an already read Response");
        }
        Rooted<Value> body{callMethod(response, "arrayBuffer", {})};
        chain(state, body, &streamBody);
    });
    return Value::fromUndefined().rawBits();
}

uint64_t stream(Wanted wanted, const RootedArgs& args) {
    Rooted<Value> promise{runtime::rtNewPromise()};
    settling(promise, [&] {
        const char* api = streamingApi(wanted);
        const bool both = wanted == Wanted::Both;
        Rooted<Value> imports{both ? args[1] : Value::fromUndefined()};
        requireImports(imports.get(), api);
        const BuiltinOptions builtins = readCompileOptions(args[both ? 2 : 1], api);
        Rooted<Value> state{Value(bronze_create_array(0))};
        append(state, promise.get());
        append(state, imports.get());
        append(state, Value::fromBool(both));
        append(state, Value::fromBool(builtins.jsString));
        append(state, Value::fromBool(builtins.repeated));
        append(state, builtins.constants ? runtime::rtMakeString(builtins.constantsModule)
                                         : Value::fromUndefined());
        Rooted<Value> source{args[0]};
        chain(state, source, &streamResponse);
    });
    return promise.get().rawBits();
}

uint64_t compileStreaming(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    const RootedArgs args{argc, argv};
    return stream(Wanted::Module, args);
}

uint64_t instantiateStreaming(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    const RootedArgs args{argc, argv};
    return stream(Wanted::Both, args);
}

constexpr Method kMethods[] = {
    {"validate", &validate, 1},
    {"compile", &compile, 1},
    {"instantiate", &instantiateAsync, 1},
    {"compileStreaming", &compileStreaming, 1},
    {"instantiateStreaming", &instantiateStreaming, 1},
    {"promising", &promising, 1},
};

}  // namespace

CompileResult compileBytes(std::vector<uint8_t> bytes, const BuiltinOptions& builtins, const char* api) {
    CompileResult result;
    const std::string prefix = std::string(api) + ": ";
    try {
        CompileError error;
        std::unique_ptr<const wasm::Module> module = decodeModule(std::move(bytes), error);
        if (!module) {
            result.error = error.format(api);
            return result;
        }
        const std::string refused = builtinsError(*module, builtins);
        if (!refused.empty()) {
            result.error = prefix + refused;
            return result;
        }
        std::string failure;
        result.compiled = compileModule(std::move(module), failure);
        if (!result.compiled) result.error = prefix + failure;
    } catch (const std::exception& e) {
        result.compiled = nullptr;
        result.error = prefix + e.what();
    }
    return result;
}

BuiltinOptions readCompileOptions(Value options, const char* api) {
    BuiltinOptions builtins;
    if (options.isUndefined() || options.isNull()) return builtins;
    if (!options.isObject()) rtThrowTypeError(std::string(api) + ": compile options must be an object");
    Rooted<Value> object{options};
    Rooted<Value> sets{get(object, "builtins")};
    if (!sets.get().isUndefined()) {
        if (!sets.get().isObject()) {
            rtThrowTypeError(std::string(api) + ": compile option 'builtins' must be a sequence of strings");
        }
        Rooted<Value> list{listOf(sets)};
        std::vector<std::string> names;
        for (uint32_t i = 0; i < listLength(list.get()); ++i) {
            Rooted<Value> name{runtime::rtValueToString(listAt(list.get(), i))};
            std::string text = utf8(name.get());
            if (std::find(names.begin(), names.end(), text) != names.end()) builtins.repeated = true;
            // A set the engine does not know is left to the import object, so
            // that a program can tell.
            if (text == "js-string") builtins.jsString = true;
            names.push_back(std::move(text));
        }
    }
    Rooted<Value> constants{get(object, "importedStringConstants")};
    if (!constants.get().isUndefined() && !constants.get().isNull()) {
        Rooted<Value> name{runtime::rtValueToString(constants.get())};
        builtins.constants = true;
        builtins.constantsModule = utf8(name.get());
    }
    return builtins;
}

std::vector<uint8_t> readBytes(Value source, const char* api) {
    std::vector<uint8_t> bytes;
    if (!runtime::web_detail::appendBufferSource(source, bytes)) {
        rtThrowTypeError(std::string(api) + ": Argument 0 must be a buffer source");
    }
    return bytes;
}

std::span<const Method> namespaceMethods() { return kMethods; }

}  // namespace bronze::wasm::api

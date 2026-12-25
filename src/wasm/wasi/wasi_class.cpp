#include "wasm/wasi/wasi_class.h"

#include "embed/embed.h"
#include "embed/embed_access.h"
#include "embed/embed_host_class.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "wasm/api/internal.h"
#include "wasm/wasi/wasi.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bronze::wasm::wasi {

namespace {

using embed::Persistent;

// What a WASI object owns. Each function of its `wasiImport` holds the object,
// so this lives for as long as a program can call one.
struct Host {
    explicit Host(const Options& options) : process(options) {}

    void useMemory(MemoryObject* object) {
        memory = Pinned<MemoryObject>(object);
        process.setMemory(object);
    }

    Pinned<MemoryObject> memory;
    Process process;
    bool returnOnExit = true;
    bool started = false;
};

embed::HostClass& hostClass() {
    static auto* made = new embed::HostClass();
    return *made;
}

Host& hostOf(Value self, const char* method) {
    auto* host = static_cast<Host*>(hostClass().unwrap(self));
    if (!host) embed::throwTypeError(std::string("WASI.") + method + ": the receiver is not a WASI object");
    return *host;
}

Value argument(std::span<const Value> args, size_t i) { return i < args.size() ? args[i] : embed::undefined(); }

// ---------------------------------------------------------------- Options

// The option, undefined when absent. TypeError unless it is an object.
Value objectOption(const Persistent& options, const char* name) {
    const Value value = embed::getProperty(options.get(), name);
    if (!value.isUndefined() && !value.isObject()) {
        embed::throwTypeError(std::string("WASI: options.") + name + " must be an object");
    }
    return value;
}

std::vector<std::string> readList(const Persistent& options, const char* name) {
    std::vector<std::string> read;
    const Persistent list(embed::getProperty(options.get(), name));
    if (list.get().isUndefined()) return read;
    if (!embed::isArray(list.get())) {
        embed::throwTypeError(std::string("WASI: options.") + name + " must be an array");
    }
    const uint32_t count = api::listLength(list.get());
    for (uint32_t i = 0; i < count; ++i) read.push_back(embed::toUtf8(embed::getElement(list.get(), i)));
    return read;
}

// The enumerable own properties, each as a string. One that is undefined is
// left out, as an environment has no such value.
std::vector<std::pair<std::string, std::string>> readRecord(const Persistent& options, const char* name) {
    std::vector<std::pair<std::string, std::string>> read;
    const Persistent record(objectOption(options, name));
    if (record.get().isUndefined()) return read;
    const Persistent keys(Value(bronze_object_keys(record.get().rawBits())));
    const uint32_t count = api::listLength(keys.get());
    for (uint32_t i = 0; i < count; ++i) {
        std::string key = embed::toUtf8(embed::getElement(keys.get(), i));
        const Value value = embed::getProperty(record.get(), key);
        if (!value.isUndefined()) read.emplace_back(std::move(key), embed::toUtf8(value));
    }
    return read;
}

void requireOwnStream(const Persistent& options, const char* name, int descriptor) {
    const Value value = embed::getProperty(options.get(), name);
    if (value.isUndefined() || (value.isNumber() && value.asNumber() == descriptor)) return;
    embed::throwTypeError(std::string("WASI: options.") + name + " can only be " + std::to_string(descriptor));
}

// ---------------------------------------------------------------- The class

Value construct(Value, std::span<const Value> args) {
    ShadowStackFrame frame;
    const Persistent options(argument(args, 0));
    if (!options.get().isObject()) embed::throwTypeError("WASI: options must be an object");
    const Value version = embed::getProperty(options.get(), "version");
    if (!version.isString() || embed::toUtf8(version) != "preview1") {
        embed::throwTypeError("WASI: options.version must be 'preview1'");
    }
    Options read;
    read.args = readList(options, "args");
    read.env = readRecord(options, "env");
    for (const auto& [name, folder] : readRecord(options, "preopens")) {
        read.preopens.emplace_back(name, std::filesystem::path(std::u8string(folder.begin(), folder.end())));
    }
    requireOwnStream(options, "stdin", 0);
    requireOwnStream(options, "stdout", 1);
    requireOwnStream(options, "stderr", 2);
    const Value returnOnExit = embed::getProperty(options.get(), "returnOnExit");
    if (!returnOnExit.isUndefined() && !returnOnExit.isBool()) {
        embed::throwTypeError("WASI: options.returnOnExit must be a boolean");
    }
    const bool returns = returnOnExit.isUndefined() || returnOnExit.asBool();

    // The host's gate, as every native that reaches a file asks it. What it
    // refuses of the folders is thrown here, and later answered by EACCES.
    struct Refused {
        std::string why;
        std::string path;
    };
    const auto refused = std::make_shared<Refused>();
    read.allows = [refused](const std::string& path, bool write) {
        refused->why = embed::checkAccess(write ? embed::AccessKind::Write : embed::AccessKind::Read, path);
        refused->path = path;
        return refused->why.empty();
    };
    std::unique_ptr<Host> host;
    std::string error;
    try {
        host = std::make_unique<Host>(read);
    } catch (const std::runtime_error& e) {
        error = e.what();
    }
    if (!host && !refused->why.empty()) embed::throwAccessError(refused->why, "EACCES", refused->path);
    if (!host) embed::throwError("WASI: " + error);
    host->returnOnExit = returns;
    Process& process = host->process;

    // Deferred: what it closes and lets go of is not for inside a collection.
    Persistent self(hostClass().createInstance(std::move(host), embed::Finalize::Deferred));
    embed::ObjectBuilder functions;
    for (const std::string_view name : Process::functionNames()) {
        const Pinned<HostFunction> function = process.makeFunction(name, self.get());
        functions.set(name, api::functionObject(function->func()));
    }
    self.set(embed::setProperty(self.get(), "wasiImport", functions.get()));
    return self.get();
}

Value getImportObject(Value thisValue, std::span<const Value>) {
    ShadowStackFrame frame;
    const Persistent self(thisValue);
    hostOf(self.get(), "getImportObject");
    embed::ObjectBuilder imports;
    imports.set("wasi_snapshot_preview1", embed::getProperty(self.get(), "wasiImport"));
    return imports.get();
}

// The instance's exports, after giving the program's memory to its functions.
// `given` is a memory to use in place of the exported one, or undefined.
Value bindInstance(const Persistent& self, const Persistent& instance, const Persistent& given, const char* method) {
    const std::string where = std::string("WASI.") + method + ": ";
    if (hostOf(self.get(), method).started) embed::throwError(where + "the WASI object has already started");
    if (!instance.get().isObject()) embed::throwTypeError(where + "instance must be an object");
    const Persistent exports(embed::getProperty(instance.get(), "exports"));
    if (!exports.get().isObject()) embed::throwTypeError(where + "instance.exports must be an object");
    const Value value =
        given.get().isUndefined() ? embed::getProperty(exports.get(), "memory") : given.get();
    auto* memory = api::objectOf<MemoryObject>(value, api::ClassId::Memory);
    if (!memory) embed::throwTypeError(where + "the memory must be a WebAssembly.Memory");
    // Asked again: a getter above may have started it.
    Host& host = hostOf(self.get(), method);
    if (host.started) embed::throwError(where + "the WASI object has already started");
    host.useMemory(memory);
    host.started = true;
    return exports.get();
}

// Calls the entry point. What the program gave proc_exit, or 0.
Value run(const Persistent& self, const Persistent& entry, const char* method) {
    Value caught;
    const bool threw = runtime::rtTryCatch(
        [&] { bronze_dynamic_call(entry.get().rawBits(), Value::fromUndefined().rawBits(), 0, nullptr); }, caught);
    const Persistent thrown(threw ? caught : embed::undefined());
    const Host& host = hostOf(self.get(), method);
    if (const std::optional<uint32_t> code = host.process.exitCode()) {
        if (!host.returnOnExit) {
            std::fflush(nullptr);
            std::exit(static_cast<int>(*code));
        }
        return embed::fromDouble(*code);
    }
    if (threw) runtime::rtThrow(thrown.get());
    return embed::fromDouble(0);
}

void requireAbsent(const Persistent& exports, const char* name, const char* method) {
    if (embed::getProperty(exports.get(), name).isUndefined()) return;
    embed::throwTypeError(std::string("WASI.") + method + ": the instance must not export " + name);
}

Value start(Value thisValue, std::span<const Value> args) {
    ShadowStackFrame frame;
    const Persistent self(thisValue);
    const Persistent instance(argument(args, 0));
    const Persistent none(embed::undefined());
    const Persistent exports(bindInstance(self, instance, none, "start"));
    requireAbsent(exports, "_initialize", "start");
    const Persistent entry(embed::getProperty(exports.get(), "_start"));
    if (!embed::isFunction(entry.get())) embed::throwTypeError("WASI.start: the instance must export _start");
    return run(self, entry, "start");
}

Value initialize(Value thisValue, std::span<const Value> args) {
    ShadowStackFrame frame;
    const Persistent self(thisValue);
    const Persistent instance(argument(args, 0));
    const Persistent none(embed::undefined());
    const Persistent exports(bindInstance(self, instance, none, "initialize"));
    requireAbsent(exports, "_start", "initialize");
    const Persistent entry(embed::getProperty(exports.get(), "_initialize"));
    if (entry.get().isUndefined()) return embed::undefined();
    if (!embed::isFunction(entry.get())) {
        embed::throwTypeError("WASI.initialize: the export _initialize must be a function");
    }
    run(self, entry, "initialize");
    return embed::undefined();
}

Value finalizeBindings(Value thisValue, std::span<const Value> args) {
    ShadowStackFrame frame;
    const Persistent self(thisValue);
    const Persistent instance(argument(args, 0));
    const Persistent options(argument(args, 1));
    const Persistent memory(options.get().isObject() ? embed::getProperty(options.get(), "memory")
                                                     : embed::undefined());
    bindInstance(self, instance, memory, "finalizeBindings");
    return embed::undefined();
}

}  // namespace

Value wasiClass() {
    embed::HostClass& made = hostClass();
    if (made.constructor().isUndefined()) {
        made.install(
            "WASI", 1, &construct,
            [](embed::ObjectBuilder& prototype) {
                prototype.def("getImportObject", 0, &getImportObject);
                prototype.def("start", 1, &start);
                prototype.def("initialize", 1, &initialize);
                prototype.def("finalizeBindings", 1, &finalizeBindings);
            },
            /*global=*/false);
    }
    return made.constructor();
}

}  // namespace bronze::wasm::wasi

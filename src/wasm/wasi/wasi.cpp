#include "wasm/wasi/wasi.h"

#include "runtime/exception.h"
#include "runtime/gc.h"
#include "wasm/rt/store.h"
#include "wasm/wasi/state.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <limits>
#include <new>
#include <random>
#include <stdexcept>
#include <thread>

// The functions that are not of files, and the Process they all belong to.

namespace bronze::wasm::wasi {

namespace {

using State = Process::State;
using std::chrono::nanoseconds;

// ---------------------------------------------------------------- Arguments, clocks

// Strings, each with a zero after it, and a pointer to each.
void storeStrings(State& s, const std::vector<std::string>& strings, uint64_t pointers, uint64_t text) {
    for (const std::string& one : strings) {
        s.store(pointers, static_cast<uint32_t>(text));
        std::memcpy(s.at(text, one.size() + 1), one.c_str(), one.size() + 1);
        pointers += 4;
        text += one.size() + 1;
    }
}

void storeSizes(State& s, const std::vector<std::string>& strings, uint32_t count, uint32_t bytes) {
    size_t total = 0;
    for (const std::string& one : strings) total += one.size() + 1;
    s.store(count, static_cast<uint32_t>(strings.size()));
    s.store(bytes, static_cast<uint32_t>(total));
}

void argsGet(State& s, const Slot* a) { storeStrings(s, s.args, u32(a[0]), u32(a[1])); }
void argsSizesGet(State& s, const Slot* a) { storeSizes(s, s.args, u32(a[0]), u32(a[1])); }
void environGet(State& s, const Slot* a) { storeStrings(s, s.environment, u32(a[0]), u32(a[1])); }
void environSizesGet(State& s, const Slot* a) { storeSizes(s, s.environment, u32(a[0]), u32(a[1])); }

enum : uint32_t { kRealtime = 0, kMonotonic = 1, kProcessTime = 2, kThreadTime = 3 };

uint64_t clockNow(uint32_t clock) {
    const auto count = [](auto now) {
        return static_cast<uint64_t>(std::chrono::duration_cast<nanoseconds>(now.time_since_epoch()).count());
    };
    switch (clock) {
        case kRealtime: return count(std::chrono::system_clock::now());
        case kMonotonic: return count(std::chrono::steady_clock::now());
        case kProcessTime:
        case kThreadTime:
            return static_cast<uint64_t>(static_cast<double>(std::clock()) * 1e9 / CLOCKS_PER_SEC);
        default: throw Errno::Invalid;
    }
}

void clockResGet(State& s, const Slot* a) {
    const uint32_t clock = u32(a[0]);
    clockNow(clock);
    uint64_t resolution = 1'000'000'000u / CLOCKS_PER_SEC;
    if (clock == kRealtime) resolution = 100;
    if (clock == kMonotonic) resolution = 100;
    s.store(u32(a[1]), resolution);
}

void clockTimeGet(State& s, const Slot* a) { s.store(u32(a[2]), clockNow(u32(a[0]))); }

constexpr uint64_t kNever = std::numeric_limits<uint64_t>::max();
struct Wait {
    uint64_t delay = kNever;
    Errno error = Errno::Success;
    uint8_t kind = 0;
};

// Waits for the first of the subscriptions. A read or write is always said to
// be ready: a wait for input is then the read's own.
void pollOneoff(State& s, const Slot* a) {
    const uint64_t in = u32(a[0]);
    const uint64_t out = u32(a[1]);
    const uint32_t count = u32(a[2]);
    if (count == 0) throw Errno::Invalid;
    s.at(in, uint64_t{count} * 48);
    s.at(out, uint64_t{count} * 32);

    std::vector<Wait> waits(count);
    uint64_t shortest = kNever;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t at = in + uint64_t{i} * 48;
        Wait& wait = waits[i];
        wait.kind = s.load<uint8_t>(at + 8);
        if (wait.kind == 0) {
            const auto clock = s.load<uint32_t>(at + 16);
            const auto timeout = s.load<uint64_t>(at + 24);
            const bool absolute = (s.load<uint16_t>(at + 40) & 1) != 0;
            if (clock > kThreadTime) {
                wait.error = Errno::Invalid;
                wait.delay = 0;
            } else {
                const uint64_t now = absolute ? clockNow(clock) : 0;
                wait.delay = timeout > now ? timeout - now : 0;
            }
        } else if (wait.kind <= 2) {
            if (!s.descriptors.contains(s.load<uint32_t>(at + 16))) wait.error = Errno::BadFd;
            wait.delay = 0;
        } else {
            throw Errno::Invalid;
        }
        shortest = std::min(shortest, wait.delay);
    }
    if (shortest != 0) {
        // A day at a time is as good as forever, and overflows no clock.
        constexpr uint64_t kDay = 86'400'000'000'000ull;
        for (uint64_t left = shortest; left != 0;) {
            const uint64_t part = std::min(left, kDay);
            std::this_thread::sleep_for(nanoseconds(static_cast<int64_t>(part)));
            left -= part;
        }
    }
    uint32_t written = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const Wait& wait = waits[i];
        if (wait.delay > shortest) continue;
        const uint64_t to = out + uint64_t{written++} * 32;
        const auto user = s.load<uint64_t>(in + uint64_t{i} * 48);
        std::memset(s.at(to, 32), 0, 32);
        s.store(to, user);
        s.store(to + 8, static_cast<uint16_t>(wait.error));
        s.store(to + 10, wait.kind);
        if (wait.kind != 0) s.store(to + 16, uint64_t{1});
    }
    s.store(u32(a[3]), written);
}

// ---------------------------------------------------------------- The rest

void procExit(State& s, const Slot* a) { s.exitCode = u32(a[0]); }

void schedYield(State&, const Slot*) { std::this_thread::yield(); }

void randomGet(State& s, const Slot* a) {
    const uint32_t size = u32(a[1]);
    uint8_t* to = s.at(u32(a[0]), size);
    std::random_device source;
    for (uint32_t i = 0; i < size; i += 4) {
        const uint32_t word = source();
        std::memcpy(to + i, &word, std::min<uint32_t>(4, size - i));
    }
}

void unsupported(State&, const Slot*) { throw Errno::NotSupported; }

void notSocket(State& s, const Slot* a) {
    s.descriptor(u32(a[0]));
    throw Errno::NotSocket;
}

const std::vector<Entry>& allEntries() {
    static const std::vector<Entry> all = [] {
        std::vector<Entry> made = systemEntries();
        for (const Entry& entry : fileEntries()) made.push_back(entry);
        for (const Entry& entry : pathEntries()) made.push_back(entry);
        return made;
    }();
    return all;
}

const Entry* findEntry(std::string_view name) {
    for (const Entry& entry : allEntries()) {
        if (name == entry.name) return &entry;
    }
    return nullptr;
}

const Signature* entrySignature(const Entry& entry) {
    std::vector<ValType> params;
    for (const char* p = entry.params; *p != '\0'; ++p) params.push_back(*p == 'I' ? ValType::I64 : ValType::I32);
    const ValType result[1] = {ValType::I32};
    return internSignature(params, {result, entry.run == &procExit ? size_t{0} : size_t{1}});
}

void dispatch(HostCall& call) {
    const auto* bound = static_cast<const State::Bound*>(call.user());
    State& state = *bound->state;
    Slot args[kMaxArguments];
    for (uint32_t i = 0; i < call.argCount(); ++i) args[i] = call.arg(i);
    Errno result = Errno::Success;
    try {
        bound->entry.run(state, args);
    } catch (const Errno error) {
        result = error;
    } catch (const std::bad_alloc&) {
        result = Errno::NoMemory;
    } catch (const std::exception&) {
        // A name that is not one here.
        result = Errno::IllegalBytes;
    }
    if (call.signature().results.empty()) {
        // proc_exit. As a trap, so that no catch_all of the program's stops it.
        const Value error = makeError(ErrorClass::RuntimeError, "the program has exited");
        Store::current().noteTrap(error);
        runtime::rtThrow(error);
    }
    call.setResult(0, Slot::fromI32(static_cast<int32_t>(result)));
}

}  // namespace

std::vector<Entry> systemEntries() {
    return {
        {"args_get", "ii", &argsGet},
        {"args_sizes_get", "ii", &argsSizesGet},
        {"clock_res_get", "ii", &clockResGet},
        {"clock_time_get", "iIi", &clockTimeGet},
        {"environ_get", "ii", &environGet},
        {"environ_sizes_get", "ii", &environSizesGet},
        {"poll_oneoff", "iiii", &pollOneoff},
        {"proc_exit", "i", &procExit},
        {"proc_raise", "i", &unsupported},
        {"random_get", "ii", &randomGet},
        {"sched_yield", "", &schedYield},
        {"sock_accept", "iii", &notSocket},
        {"sock_recv", "iiiiii", &notSocket},
        {"sock_send", "iiiii", &notSocket},
        {"sock_shutdown", "ii", &notSocket},
    };
}

// ---------------------------------------------------------------- Process

Process::Process(const Options& options) : state_(std::make_unique<State>()) {
    State& s = *state_;
    s.args = options.args;
    s.allows = options.allows;
    for (const auto& [name, value] : options.env) s.environment.push_back(name + "=" + value);
    for (int stream = 0; stream < 3; ++stream) {
        Descriptor made;
        made.file = HostFile::standard(stream);
        try {
            made.type = made.file.info().type;
        } catch (const Errno) {
            made.type = FileType::Unknown;
        }
        made.rights &= ~(stream == 0 ? kRightWrite : kRightRead);
        // Without these a program takes a character device for a terminal.
        if (made.type != FileType::Regular) made.rights &= ~(kRightSeek | kRightTell);
        s.add(std::move(made));
    }
    for (const auto& [name, folder] : options.preopens) {
        std::error_code error;
        Descriptor made;
        const std::filesystem::path given(folder);
        const std::u8string text = given.u8string();
        made.folder = std::filesystem::canonical(given, error);
        if (error || !std::filesystem::is_directory(made.folder, error)) {
            throw std::runtime_error("cannot open the folder " + std::string(text.begin(), text.end()));
        }
        const std::u8string spelled = made.folder.u8string();
        if (s.allows && !s.allows(std::string(spelled.begin(), spelled.end()), false)) {
            throw std::runtime_error("the folder " + std::string(text.begin(), text.end()) + " may not be read");
        }
        made.root = made.folder;
        made.preopenName = name;
        made.isPreopen = true;
        made.type = FileType::Directory;
        s.add(std::move(made));
    }
}

Process::~Process() = default;

const Func* Process::function(std::string_view name) {
    const auto known = state_->functions.find(name);
    if (known != state_->functions.end()) return known->second.function->func();
    const Entry* entry = findEntry(name);
    if (!entry) return nullptr;
    State::Bound& bound = state_->functions[std::string(name)];
    bound.state = state_.get();
    bound.entry = *entry;
    bound.function = HostFunction::create(entrySignature(*entry), &dispatch, Value::fromUndefined(), &bound);
    return bound.function->func();
}

std::vector<std::string_view> Process::functionNames() {
    std::vector<std::string_view> names;
    for (const Entry& entry : allEntries()) names.emplace_back(entry.name);
    return names;
}

Pinned<HostFunction> Process::makeFunction(std::string_view name, Value owner) {
    const Entry* entry = findEntry(name);
    if (!entry) return {};
    State::Bound& bound = state_->made.emplace_back();
    bound.state = state_.get();
    bound.entry = *entry;
    return HostFunction::create(entrySignature(*entry), &dispatch, owner, &bound);
}

void Process::setMemory(MemoryObject* memory) { state_->memory = memory; }

std::optional<uint32_t> Process::exitCode() const { return state_->exitCode; }

bool isWasiModule(std::string_view importModule) { return importModule == "wasi_snapshot_preview1"; }

int runProgram(std::shared_ptr<const CompiledModule> program, const Options& options, std::string& error) {
    ShadowStackFrame frame;
    const Module& module = program->module();
    Process process(options);
    std::vector<Extern> imports;
    for (const Import& import : module.imports) {
        const bool known = isWasiModule(module.text(import.module)) && import.kind == ExternKind::Function;
        const Func* function = known ? process.function(module.text(import.name)) : nullptr;
        if (!function) {
            error = "unknown import \"" + std::string(module.text(import.module)) + "\" \"" +
                    std::string(module.text(import.name)) + "\"";
            return 1;
        }
        imports.push_back(Extern::of(function));
    }
    const auto run = [&] {
        const Pinned<Instance> instance = Instance::instantiate(program, imports);
        const Func* entry = nullptr;
        for (uint32_t i = 0; i < module.exports.size(); ++i) {
            const std::string_view name = module.text(module.exports[i].name);
            const ExternKind kind = module.exports[i].kind;
            if (kind == ExternKind::Memory && name == "memory") {
                process.setMemory(static_cast<MemoryObject*>(instance->exportAt(i).entity));
            }
            if (kind == ExternKind::Function && (name == "_start" || name == "_initialize")) {
                entry = instance->exportAt(i).func;
            }
        }
        if (!entry) runtime::rtThrowTypeError("the module exports neither _start nor _initialize");
        if (!entry->signature->params.empty() || !entry->signature->results.empty()) {
            runtime::rtThrowTypeError("the module's entry point takes or returns values");
        }
        callFunc(entry, {}, {});
    };
    Value thrown;
    const bool threw = runtime::rtTryCatch(run, thrown);
    if (process.exitCode()) return static_cast<int>(*process.exitCode());
    if (!threw) return 0;
    error = runtime::rtUncaughtReport(thrown);
    return 1;
}

}  // namespace bronze::wasm::wasi

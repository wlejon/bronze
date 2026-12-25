#include "wasm/text/wast.h"

#include "runtime/exception.h"
#include "runtime/gc.h"
#include "wasm/compile/compile.h"
#include "wasm/reader.h"
#include "wasm/rt/cells.h"
#include "wasm/rt/runtime.h"
#include "wasm/rt/store.h"
#include "wasm/text/module_writer.h"
#include "wasm/text/wat.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>

namespace bronze::wasm::wat {

namespace {

using Exports = std::map<std::string, Extern, std::less<>>;

// Why a command did not do what it should.
struct Failure {
    std::string why;
};
// A command on a module that failed.
struct Skipped {};

enum class Outcome : uint8_t { Returned, Trapped, Exhausted, Threw, Unlinkable };

const char* outcomeName(Outcome outcome) {
    switch (outcome) {
        case Outcome::Returned: return "returned";
        case Outcome::Trapped: return "trapped";
        case Outcome::Exhausted: return "exhausted the stack";
        case Outcome::Threw: return "threw";
        case Outcome::Unlinkable: return "did not link";
    }
    return "";
}

// A name in a map of modules: null for one whose module failed.
struct Loaded {
    Instance* instance = nullptr;
};

void ignoreCall(HostCall&) {}

uint64_t readBytes(const uint8_t* at, uint32_t count) {
    uint64_t out = 0;
    for (uint32_t i = 0; i < count; ++i) out |= static_cast<uint64_t>(at[i]) << (8 * i);
    return out;
}

class ScriptRunner {
public:
    ScriptRunner() { makeSpectest(); }

    WastResult run(std::string_view source) {
        Node root;
        try {
            root = parseSource(source);
        } catch (const TextError& e) {
            report(e.line, e.what());
            return std::move(result_);
        }
        if (!root.items.empty() && isField(root.items[0])) {
            // The whole script is one module's fields.
            counted(root.items[0], [&] { instantiateAs(std::string(), compile(root, 0)); });
            return std::move(result_);
        }
        for (const Node& node : root.items) counted(node, [&] { command(node); });
        return std::move(result_);
    }

private:
    static bool isField(const Node& node) {
        static constexpr std::string_view kFields[] = {"type",  "rec",    "import", "func",  "table", "memory",
                                                       "global", "export", "start",  "elem",  "data",  "tag"};
        return std::find(std::begin(kFields), std::end(kFields), node.head()) != std::end(kFields);
    }

    // Does one command and counts how it went.
    template <typename Body>
    void counted(const Node& node, Body body) {
        ShadowStackFrame frame;
        try {
            body();
            ++result_.passed;
        } catch (const Failure& f) {
            report(node.line, std::string(node.head()) + ": " + f.why);
        } catch (const TextError& e) {
            report(e.line, std::string(node.head()) + ": " + e.what());
        } catch (const Skipped&) {
            ++result_.skipped;
        }
    }

    void report(uint32_t line, const std::string& what) {
        ++result_.failed;
        result_.failures.push_back(std::to_string(line) + ": " + what);
    }

    template <typename T>
    T* keep(const Pinned<T>& made) {
        kept_.emplace_back(made.get());
        return made.get();
    }

    void makeSpectest() {
        Exports& host = registered_["spectest"];
        const auto function = [&](const char* name, std::vector<ValType> params) {
            const Pinned<HostFunction> made =
                HostFunction::create(internSignature(params, {}), &ignoreCall, Value::fromUndefined());
            host[name] = Extern::of(keep(made)->func());
        };
        function("print", {});
        function("print_i32", {ValType::I32});
        function("print_i64", {ValType::I64});
        function("print_f32", {ValType::F32});
        function("print_f64", {ValType::F64});
        function("print_i32_f32", {ValType::I32, ValType::F32});
        function("print_f64_f64", {ValType::F64, ValType::F64});
        const auto global = [&](const char* name, ValType type, const Slot& value) {
            host[name] = Extern::of(keep(GlobalObject::create(type, false, value)));
        };
        global("global_i32", ValType::I32, Slot::fromI32(666));
        global("global_i64", ValType::I64, Slot::fromI64(666));
        global("global_f32", ValType::F32, Slot::fromF32(666.6f));
        global("global_f64", ValType::F64, Slot::fromF64(666.6));
        Limits limits;
        limits.min = 10;
        limits.max = 20;
        limits.hasMax = true;
        host["table"] = Extern::of(keep(TableObject::create(ValType::FuncRef, limits, 0)));
        limits.is64 = true;
        host["table64"] = Extern::of(keep(TableObject::create(ValType::FuncRef, limits, 0)));
        limits.is64 = false;
        limits.min = 1;
        limits.max = 2;
        host["memory"] = Extern::of(keep(MemoryObject::create(limits)));
        limits.shared = true;
        host["shared_memory"] = Extern::of(keep(MemoryObject::create(limits)));
    }

    // ------------------------------------------------------------ Modules

    // Fails with `Failure` when the module is not a valid one.
    static std::shared_ptr<const CompiledModule> compile(const Node& list, size_t first) {
        std::vector<uint8_t> bytes = assembleModule(list, first);
        CompileError invalid;
        std::unique_ptr<Module> module = decodeModule(std::move(bytes), invalid);
        if (!module) throw Failure{invalid.format("compile")};
        std::string error;
        std::shared_ptr<const CompiledModule> compiled = compileModule(std::move(module), error);
        if (!compiled) throw Failure{"brass: " + error};
        return compiled;
    }

    Outcome instantiate(const std::shared_ptr<const CompiledModule>& compiled, Pinned<Instance>& out,
                        std::string& message) {
        const Module& module = compiled->module();
        std::vector<Extern> imports;
        for (const Import& import : module.imports) {
            const auto from = registered_.find(module.text(import.module));
            const Extern* found = nullptr;
            if (from != registered_.end()) {
                const auto item = from->second.find(module.text(import.name));
                if (item != from->second.end()) found = &item->second;
            }
            if (!found) {
                message = "unknown import " + std::string(module.text(import.name));
                return Outcome::Unlinkable;
            }
            imports.push_back(*found);
        }
        return attempt([&] { out = Instance::instantiate(compiled, imports); }, message);
    }

    template <typename Body>
    static Outcome attempt(Body&& body, std::string& message) {
        Value thrown;
        if (!runtime::rtTryCatch(body, thrown)) return Outcome::Returned;
        const bool isTrap = Store::current().isTrap(thrown.rawBits());
        const bool isException = exceptionOf(thrown) != nullptr;
        if (!runtime::rtErrorText(thrown, message)) message = "not an error";
        if (isException) return Outcome::Threw;
        // As a trap too, for no clause may catch it.
        if (message.find("Maximum call stack") != std::string::npos) return Outcome::Exhausted;
        if (isTrap) return Outcome::Trapped;
        if (message.find("Import #") != std::string::npos) return Outcome::Unlinkable;
        // A segment out of bounds.
        if (message.find("WebAssembly.Instance():") != std::string::npos) return Outcome::Trapped;
        return Outcome::Threw;
    }

    static std::string idAt(const Node& list, size_t at) {
        return at < list.items.size() && list.items[at].isId() ? list.items[at].text : std::string();
    }

    void setCurrent(const std::string& id, Instance* instance) {
        current_.instance = instance;
        if (!id.empty()) modules_[id].instance = instance;
    }

    void instantiateAs(const std::string& id, const std::shared_ptr<const CompiledModule>& compiled) {
        Pinned<Instance> made;
        std::string message;
        const Outcome outcome = instantiate(compiled, made, message);
        if (outcome != Outcome::Returned) throw Failure{std::string(outcomeName(outcome)) + ": " + message};
        kept_.emplace_back(made.get());
        setCurrent(id, made.get());
    }

    void moduleCommand(const Node& node) {
        if (node.items.size() > 1 && node.items[1].isAtom("definition")) {
            const std::string id = idAt(node, 2);
            lastDefinition_ = nullptr;
            if (!id.empty()) definitions_[id] = nullptr;
            lastDefinition_ = compile(node, 2);
            if (!id.empty()) definitions_[id] = lastDefinition_;
            return;
        }
        if (node.items.size() > 1 && node.items[1].isAtom("instance")) {
            const std::string id = idAt(node, 2);
            const std::string of = idAt(node, 3);
            setCurrent(id, nullptr);
            const auto found = definitions_.find(of);
            const auto& definition = found != definitions_.end() ? found->second : lastDefinition_;
            if (!definition) throw Skipped{};
            return instantiateAs(id, definition);
        }
        const std::string id = idAt(node, 1);
        setCurrent(id, nullptr);
        instantiateAs(id, compile(node, 1));
    }

    Instance& instanceOf(const std::string& id) {
        Instance* instance = current_.instance;
        if (!id.empty()) {
            const auto found = modules_.find(id);
            if (found == modules_.end()) throw Failure{"unknown module " + id};
            instance = found->second.instance;
        }
        if (!instance) throw Skipped{};
        return *instance;
    }

    void registerCommand(const Node& node) {
        Cursor c(node);
        const std::string& name = c.string("a module name");
        const Node* id = c.takeId();
        registered_.erase(name);
        Instance& instance = instanceOf(id ? id->text : std::string());
        const Module& module = instance.compiled().module();
        Exports exports;
        for (uint32_t i = 0; i < module.exports.size(); ++i) {
            exports[std::string(module.text(module.exports[i].name))] = instance.exportAt(i);
        }
        registered_[name] = std::move(exports);
    }

    // ------------------------------------------------------------ Actions

    Extern exportOf(Instance& instance, const std::string& name) {
        const Module& module = instance.compiled().module();
        for (uint32_t i = 0; i < module.exports.size(); ++i) {
            if (module.text(module.exports[i].name) == name) return instance.exportAt(i);
        }
        throw Failure{"unknown export " + name};
    }

    // A host value by its number: a fraction, for a whole number is an i31.
    static Slot hostReference(const Node& node) {
        return Slot::fromBits(Value::fromDouble(static_cast<double>(number(node)) + 0.5).rawBits());
    }

    static Slot argument(const Node& node, ValType type) {
        const std::string_view head = node.head();
        if (head == "ref.extern" || head == "ref.host") return hostReference(node);
        if (head == "ref.null") return Slot::fromBits(nullRefBits(type));
        if (head == "i32.const" || head == "i64.const") return Slot::fromBits(constantBits(node, 1, head == "i32.const" ? 4 : 8, false));
        if (head == "f32.const" || head == "f64.const") return Slot::fromBits(constantBits(node, 1, head == "f32.const" ? 4 : 8, true));
        if (head == "v128.const") {
            ModuleWriter owner;
            Bytes bytes;
            CodeWriter(owner, bytes).folded(node);
            return Slot{readBytes(bytes.data.data() + 2, 8), readBytes(bytes.data.data() + 10, 8)};
        }
        throw Failure{"unsupported value (" + std::string(head)};
    }

    static uint64_t number(const Node& node) { return node.items.size() > 1 ? parseUnsigned(node.items[1], 32) : 0; }

    static uint64_t constantBits(const Node& node, size_t at, uint32_t bytes, bool isFloat) {
        if (at >= node.items.size()) fail(node, "unexpected end: expected a number");
        const Node& literal = node.items[at];
        if (!isFloat) return parseInteger(literal, bytes * 8);
        return bytes == 4 ? parseF32(literal) : parseF64(literal);
    }

    Outcome perform(const Node& action, std::vector<Slot>& results, std::vector<ValType>& types, std::string& message) {
        Cursor c(action);
        const Node* id = c.takeId();
        const std::string& name = c.string("an export name");
        const Extern item = exportOf(instanceOf(id ? id->text : std::string()), name);
        if (action.isList("get")) {
            if (item.kind != ExternKind::Global) throw Failure{name + " is not a global"};
            auto* global = static_cast<GlobalObject*>(item.entity);
            types = {global->type()};
            results = {global->get()};
            return Outcome::Returned;
        }
        if (!action.isList("invoke")) throw Failure{"unknown action (" + std::string(action.head())};
        if (item.kind != ExternKind::Function) throw Failure{name + " is not a function"};
        const Signature& signature = *item.func->signature;
        std::vector<Slot> args;
        for (const ValType type : signature.params) {
            if (c.done()) throw Failure{"wrong number of arguments"};
            args.push_back(argument(c.next("an argument"), type));
        }
        if (!c.done()) throw Failure{"wrong number of arguments"};
        types = signature.results;
        results.assign(types.size(), Slot{});
        return attempt([&] { callFunc(item.func, args, results); }, message);
    }

    static const Node& operand(const Node& node) {
        if (node.items.size() < 2) fail(node, "unexpected end of a command");
        return node.items[1];
    }

    // ------------------------------------------------------------ Expectations

    static bool matchesFloat(const Node& literal, uint64_t bits, uint32_t bytes) {
        const uint64_t quiet = bytes == 4 ? 0x7FC00000ull : 0x7FF8000000000000ull;
        const uint64_t magnitude = bytes == 4 ? 0x7FFFFFFFull : 0x7FFFFFFFFFFFFFFFull;
        if (literal.isAtom("nan:canonical")) return (bits & magnitude) == quiet;
        if (literal.isAtom("nan:arithmetic")) return (bits & quiet) == quiet;
        return bits == (bytes == 4 ? parseF32(literal) : parseF64(literal));
    }

    static bool matchesVector(const Node& node, const Slot& slot) {
        if (node.items.size() < 3) fail(node, "unexpected end: expected a vector shape");
        const std::string& shape = node.items[1].text;
        const bool isFloat = shape[0] == 'f';
        const uint32_t bytes = static_cast<uint32_t>(std::strtoul(shape.c_str() + 1, nullptr, 10)) / 8;
        if (bytes == 0 || node.items.size() != 2 + 16 / bytes) fail(node, "wrong number of lane literals");
        const V128 value = slot.v128();
        for (uint32_t lane = 0; lane < 16 / bytes; ++lane) {
            const Node& literal = node.items[2 + lane];
            const uint64_t bits = readBytes(value.data() + lane * bytes, bytes);
            if (isFloat ? !matchesFloat(literal, bits, bytes) : bits != parseInteger(literal, bytes * 8)) return false;
        }
        return true;
    }

    static bool matches(const Node& expected, const Slot& slot, ValType type) {
        const std::string_view head = expected.head();
        if (head == "either") {
            return std::any_of(expected.items.begin() + 1, expected.items.end(),
                               [&](const Node& one) { return matches(one, slot, type); });
        }
        if (head == "i32.const") return type == ValType::I32 && (slot.lo & 0xFFFFFFFFu) == constantBits(expected, 1, 4, false);
        if (head == "i64.const") return type == ValType::I64 && slot.lo == constantBits(expected, 1, 8, false);
        if (head == "f32.const") return type == ValType::F32 && matchesFloat(operand(expected), slot.lo & 0xFFFFFFFFu, 4);
        if (head == "f64.const") return type == ValType::F64 && matchesFloat(operand(expected), slot.lo, 8);
        if (head == "v128.const") return type == ValType::V128 && matchesVector(expected, slot);
        if (!isRefType(type)) return false;
        const bool isNull = slot.lo == nullRefBits(type);
        if (head == "ref.null") return isNull;
        if (isNull) return false;
        const RefFamily family = familyOf(type);
        if (head == "ref.func") return family == RefFamily::Func;
        if (head == "ref.exn") return family == RefFamily::Exn;
        if (head == "ref.extern" || head == "ref.host") {
            if (family != (head == "ref.extern" ? RefFamily::Extern : RefFamily::Any)) return false;
            return expected.items.size() < 2 || slot.lo == hostReference(expected).lo;
        }
        static constexpr struct {
            std::string_view head;
            ValType type;
        } kKinds[] = {
            {"ref.any", ValType::AnyRef},       {"ref.eq", ValType::EqRef},       {"ref.i31", ValType::I31Ref},
            {"ref.struct", ValType::StructRef}, {"ref.array", ValType::ArrayRef},
        };
        for (const auto& kind : kKinds) {
            if (kind.head == head) return family == RefFamily::Any && refTest(slot.lo, typeBits(kind.type)) != 0;
        }
        throw Failure{"unsupported expectation (" + std::string(head)};
    }

    static std::string slotText(const Slot& slot, ValType type) {
        if (type == ValType::V128) {
            return formatMessage("v128 0x%016llx%016llx", static_cast<unsigned long long>(slot.hi),
                                 static_cast<unsigned long long>(slot.lo));
        }
        return std::string(valTypeName(type)) + formatMessage(" 0x%llx", static_cast<unsigned long long>(slot.lo));
    }

    void assertReturn(const Node& node) {
        std::vector<Slot> results;
        std::vector<ValType> types;
        std::string message;
        const Outcome outcome = perform(operand(node), results, types, message);
        if (outcome != Outcome::Returned) throw Failure{std::string(outcomeName(outcome)) + ": " + message};
        if (node.items.size() - 2 != results.size()) throw Failure{"wrong number of results"};
        for (size_t i = 0; i < results.size(); ++i) {
            if (!matches(node.items[2 + i], results[i], types[i])) {
                throw Failure{"result " + std::to_string(i) + " is " + slotText(results[i], types[i])};
            }
        }
    }

    // assert_trap, assert_exhaustion, assert_exception, assert_unlinkable: an
    // action or a module that must end so.
    void assertOutcome(const Node& node, Outcome wanted) {
        const Node& subject = operand(node);
        std::string message;
        Outcome outcome = Outcome::Returned;
        if (subject.isList("module")) {
            Pinned<Instance> made;
            outcome = instantiate(compile(subject, 1), made, message);
            // What it left in imported tables may still be called.
            if (made) kept_.emplace_back(made.get());
        } else {
            std::vector<Slot> results;
            std::vector<ValType> types;
            outcome = perform(subject, results, types, message);
        }
        if (outcome != wanted) {
            throw Failure{std::string(outcomeName(outcome)) + (message.empty() ? "" : ": " + message)};
        }
    }

    // assert_malformed and assert_invalid. The text's writer and the decoder
    // draw the line between the two elsewhere, so either refusal serves.
    static void assertRefused(const Node& node) {
        const Node& subject = operand(node);
        try {
            CompileError error;
            if (!decodeModule(assembleModule(subject, 1), error)) return;
        } catch (const TextError&) {
            return;
        }
        throw Failure{"accepted, expected: " + (node.items.size() > 2 ? node.items[2].text : std::string())};
    }

    void command(const Node& node) {
        const std::string_view head = node.head();
        if (head == "module") return moduleCommand(node);
        if (head == "register") return registerCommand(node);
        if (head == "assert_return") return assertReturn(node);
        if (head == "assert_trap") return assertOutcome(node, Outcome::Trapped);
        if (head == "assert_exhaustion") return assertOutcome(node, Outcome::Exhausted);
        if (head == "assert_exception") return assertOutcome(node, Outcome::Threw);
        if (head == "assert_unlinkable") return assertOutcome(node, Outcome::Unlinkable);
        if (head == "assert_malformed" || head == "assert_invalid" || head == "assert_malformed_custom" ||
            head == "assert_invalid_custom") {
            return assertRefused(node);
        }
        if (head == "invoke" || head == "get") {
            std::vector<Slot> results;
            std::vector<ValType> types;
            std::string message;
            const Outcome outcome = perform(node, results, types, message);
            if (outcome != Outcome::Returned) throw Failure{std::string(outcomeName(outcome)) + ": " + message};
            return;
        }
        throw Failure{"unknown command"};
    }

    WastResult result_;
    std::vector<Pinned<Entity>> kept_;
    std::map<std::string, Exports, std::less<>> registered_;
    std::map<std::string, Loaded> modules_;
    std::map<std::string, std::shared_ptr<const CompiledModule>> definitions_;
    std::shared_ptr<const CompiledModule> lastDefinition_;
    Loaded current_;
};

}  // namespace

WastResult runWast(std::string_view source) {
    ShadowStackFrame frame;
    return ScriptRunner().run(source);
}

int runWastPaths(const std::vector<std::string>& paths) {
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    for (const std::string& given : paths) {
        std::error_code error;
        if (!fs::is_directory(given, error)) {
            files.emplace_back(given);
            continue;
        }
        std::vector<fs::path> found;
        for (fs::recursive_directory_iterator at(given, error), end; !error && at != end; at.increment(error)) {
            if (at->path().extension() == ".wast") found.push_back(at->path());
        }
        std::sort(found.begin(), found.end());
        files.insert(files.end(), found.begin(), found.end());
    }
    WastResult total;
    uint32_t clean = 0;
    for (const fs::path& path : files) {
        const std::string shown = path.generic_string();
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            std::printf("%s: cannot be read\n", shown.c_str());
            ++total.failed;
            continue;
        }
        const std::string source{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        const WastResult one = runWast(source);
        total.passed += one.passed;
        total.failed += one.failed;
        total.skipped += one.skipped;
        clean += one.failed == 0 ? 1 : 0;
        std::printf("%s: %u passed, %u failed, %u skipped\n", shown.c_str(), one.passed, one.failed, one.skipped);
        constexpr size_t kShown = 20;
        for (size_t i = 0; i < one.failures.size() && i < kShown; ++i) {
            std::printf("  %s:%s\n", shown.c_str(), one.failures[i].c_str());
        }
        if (one.failures.size() > kShown) std::printf("  and %zu more\n", one.failures.size() - kShown);
        std::fflush(stdout);
    }
    std::printf("%u of %zu files clean; %u passed, %u failed, %u skipped\n", clean, files.size(), total.passed,
                total.failed, total.skipped);
    return total.failed != 0 || files.empty() ? 1 : 0;
}

}  // namespace bronze::wasm::wat

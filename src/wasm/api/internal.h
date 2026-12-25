#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/rt_roots.h"
#include "runtime/value.h"
#include "wasm/compile/compile.h"
#include "wasm/rt/runtime.h"

// The `WebAssembly` namespace over rt/runtime.h: what its files share.
//
// Every interface object is a runtime::rtMakeHandle whose class tag says which
// class it is. A Module's handle owns a ModuleData; the others point at the
// Entity they stand for and own nothing, as runtime.h describes for wrappers.
// The namespace and its classes are made once for each realm, on the first
// read of the global, and may be changed by the realm's code like any other
// web interface.
//
// Every function here that takes or returns a Value may allocate, and needs an
// open ShadowStackFrame.

namespace bronze::wasm::api {

using runtime::RootedArgs;
using runtime::RootedBlock;

enum class ClassId : uint32_t {
    Module,
    Instance,
    Memory,
    Table,
    Global,
    Tag,
    Exception,
    CompileError,
    LinkError,
    RuntimeError,
    SuspendError,
    Suspending,
    Function,
};
inline constexpr size_t kClassCount = 13;

// ---------------------------------------------------------------- realm.cpp

struct RealmState {
    uint32_t slot = 0;
    Value namespaceObject;
    std::array<Value, kClassCount> constructors;
    std::array<Value, kClassCount> prototypes;
    Value jsTag;
};

// The current realm's, made if need be.
RealmState& realmState();
Value classPrototype(ClassId id);

// The thread's own state, which every realm of it shares.
struct ThreadState {
    // WeakMaps: Instance to its exports object, Exception to its stack, and
    // Suspending to its function.
    Value exportsOf;
    Value stackOf;
    Value suspendingOf;
    TagObject* jsTag = nullptr;  // retained for the thread's life
};
ThreadState& threadState();
// The tag of a JS value thrown through WebAssembly.
TagObject* jsTag();

Value weakGet(Value map, Value key);
void weakSet(Value& map, Rooted<Value>& key, Rooted<Value>& value);

// A new own property, writable and configurable.
void define(Rooted<Value>& object, const char* name, Rooted<Value>& value, bool enumerable = true);
Value get(Rooted<Value>& object, const char* name);
// A plain object, for a descriptor or a result.
Value plainObject();

// A native function that is not a constructor. Its code gets `env` as the
// first argument.
Value makeFunction(bronze_fn_code code, std::string_view name, uint32_t length, Value env);

struct Method {
    const char* name;
    bronze_fn_code code;
    uint32_t length;
};
struct Attribute {
    const char* name;
    bronze_fn_code get;
    bronze_fn_code set;  // null for a readonly one
};
struct ClassSpec {
    const char* name;  // without "WebAssembly."
    bronze_fn_code construct;
    uint32_t length;
    std::span<const Method> methods;
    std::span<const Attribute> attributes;
    std::span<const Method> statics;
};
const ClassSpec& moduleClass();
const ClassSpec& instanceClass();
const ClassSpec& memoryClass();
const ClassSpec& tableClass();
const ClassSpec& globalClass();
const ClassSpec& tagClass();
const ClassSpec& exceptionClass();
std::span<const Method> namespaceMethods();

// ---------------------------------------------------------------- objects.cpp

// The constructor bodies' first step. `env` is the class's prototype and
// `made` the receiver, the object `new` made; its prototype, a subclass's when
// one is constructed, is returned. TypeError for a call without `new`.
Value newTargetPrototype(uint64_t env, uint64_t made, const char* className);

// A handle of the class on `prototype` for an entity, which is given it as its
// wrapper. The caller has the entity pinned.
Value wrapNew(Entity* entity, ClassId id, Rooted<Value>& prototype);
// The entity's wrapper, made on the realm's own prototype if it has none.
Value wrapperOf(Entity* entity);
// A realm's WebAssembly.JSTag.
Value jsTagHandle(Rooted<Value>& prototype);

// The entity of a value of the class, or null.
Entity* entityOf(Value value, ClassId id);
template <typename T>
T* objectOf(Value value, ClassId id) {
    return static_cast<T*>(entityOf(value, id));
}
// The same for a method's receiver, TypeError when it is not of the class.
[[noreturn]] void throwBadReceiver(ClassId id, const char* where);
template <typename T>
T* receiver(uint64_t bits, ClassId id, const char* where) {
    T* object = objectOf<T>(Value(bits), id);
    if (!object) throwBadReceiver(id, where);
    return object;
}

// Which imports of a module the engine supplies itself (the compile options).
struct BuiltinOptions {
    bool jsString = false;
    bool constants = false;
    std::string constantsModule;
    // A set named twice, which makes every module invalid.
    bool repeated = false;

    // Whether the import is the engine's, and so neither listed nor looked up.
    bool supplies(const wasm::Module& module, const Import& import) const;
};

struct ModuleData {
    std::shared_ptr<const CompiledModule> compiled;
    BuiltinOptions builtins;
};
// A Suspending for the callable `function`, and the function of one: undefined
// for any other value.
Value makeSuspending(Rooted<Value>& function, Rooted<Value>& prototype);
Value suspendingTarget(Value value);

Value makeModule(const ModuleData& data, Rooted<Value>& prototype);
const ModuleData* moduleOf(Value value);
// Whether the value is an object of the API, a module or an exception included.
bool isApiObject(Value value);

// ---------------------------------------------------------------- values.cpp

// ToWebAssemblyValue. TypeError for a value of no such type, and for v128 and
// exnref whatever it is. Any reference but a function's goes stale at the next
// allocation; converting to one allocates nothing and runs no code.
Slot toSlot(Rooted<Value>& value, ValType type);
// The same for a reference type, false when the value is not of it.
bool toReference(Value value, ValType type, Slot& out);
// ToJSValue. `slot`'s reference is read before anything allocates.
Value fromSlot(const Slot& slot, ValType type);
// The value of an argument left out.
Slot defaultSlot(ValType type);
// Whether values of the type can cross to JS at all.
constexpr bool crossesToJs(ValType type) { return type != ValType::V128 && familyOf(type) != RefFamily::Exn; }

// "i32", ..., "externref", "anyfunc", "anyref", "exnref"; false for others.
bool parseValType(std::string_view text, ValType& type);

// A size, delta or index of an i32 or an i64 address type: an integer in
// [0, 2^32) as a Number, or in [0, 2^64) as a BigInt. TypeError otherwise;
// `what` names the value in the message.
uint64_t toAddress(Value value, bool is64, const std::string& what);
Value fromAddress(uint64_t value, bool is64);
// `initial`, `maximum` and `address` of a memory's or a table's descriptor.
// RangeError when the limits are the wrong way round.
Limits readLimits(Rooted<Value>& descriptor, const std::string& where);

std::string utf8(Value string);  // of a string value
// The elements of an iterable as a JS array.
Value listOf(Rooted<Value>& iterable);
uint32_t listLength(Value list);
Value listAt(Value list, uint32_t index);

// ---------------------------------------------------------------- functions.cpp

// The function object standing for `func`, one for its life. A host function
// has no index of its own and is named for `nameIndex`. The caller keeps
// `func` alive.
Value functionObject(const Func* func, uint32_t nameIndex = 0);
// The function an exported function object stands for, or null.
const Func* functionOf(Value value);

// A host function calling the JS callable `target`, for an import of the type,
// whose id is `typeId` (HostFunction::create).
Pinned<HostFunction> importFunction(const Signature* signature, Rooted<Value>& target, uint32_t typeId = kNoIndex);
// The same for the function of a Suspending: a promise it returns is awaited.
Pinned<HostFunction> importSuspending(const Signature* signature, Rooted<Value>& target, uint32_t typeId);

// Calls an exported function with JS arguments, as its function object does.
Value callFromJs(const Func* func, RootedArgs& args);

// ---------------------------------------------------------------- promising.cpp

const ClassSpec& suspendingClass();
// WebAssembly.promising.
uint64_t promising(uint64_t env, uint64_t self, uint32_t argc, const uint64_t* argv);

// Whether the running code is on the stack of a call made through
// WebAssembly.promising. JS code never is.
bool onPromisingStack();
// Runs call(arg) on the stack that started or resumed the promising call, and
// throws here what it threw. For use on a promising stack.
void runOnCallerStack(void (*call)(void* arg), void* arg);
// Runs `body`, which may run JS code, off any promising stack. The body opens
// its Rooted<>s in a frame of its own.
template <typename Body>
void onCallerStack(Body&& body) {
    if (!onPromisingStack()) {
        body();
        return;
    }
    runOnCallerStack([](void* arg) { (*static_cast<std::remove_reference_t<Body>*>(arg))(); }, std::addressof(body));
}
// Suspends the promising call until the promise in `value` settles, whose
// result takes its place; a rejection is thrown. A SuspendError when there is
// no promising call to suspend.
void awaitPromise(Rooted<Value>& value);
// Ends the suspended calls made in a realm that is about to go.
void dropPromisingStacks(uint32_t realmSlot);

// Throws a value that left WebAssembly to the JS caller: an exception of the
// JSTag as the value it carries.
[[noreturn]] void rethrowToJs(Rooted<Value>& thrown);

// Runs `body`, a call into WebAssembly, as JS sees one. References the call
// left in slots have to be rooted inside the body.
template <typename Body>
void callWasm(Body&& body) {
    Value caught;
    if (!runtime::rtTryCatch(body, caught)) return;
    Rooted<Value> thrown{caught};
    rethrowToJs(thrown);
}

// ---------------------------------------------------------------- memory.cpp

// For ArrayBuffer.prototype.resize (runtime/wasm_hooks.h).
bool resizeMemoryBuffer(Rooted<Value>& buffer, uint32_t newByteLength);

// ---------------------------------------------------------------- types.cpp

// The descriptors `type()` answers, which the constructors take as well.
Value functionType(std::span<const ValType> params, std::span<const ValType> results);
Value tagType(std::span<const ValType> params);
Value memoryType(const Limits& limits);
Value tableType(ValType element, const Limits& limits);
Value globalType(ValType type, bool isMutable);
// The value types in the iterable `descriptor[name]`, at most `most`. TypeError
// for anything else; `where` begins the message.
std::vector<ValType> readValTypes(Rooted<Value>& descriptor, const char* name, uint32_t most,
                                  const std::string& where);

// WebAssembly.Function, whose prototype every exported function has.
const ClassSpec& functionClass();

// ---------------------------------------------------------------- compile.cpp

struct CompileResult {
    std::shared_ptr<const CompiledModule> compiled;
    std::string error;  // a CompileError's message, when `compiled` is null
};
// Any thread. `api` begins the message.
CompileResult compileBytes(std::vector<uint8_t> bytes, const BuiltinOptions& builtins, const char* api);

// The options argument of compile and the like.
BuiltinOptions readCompileOptions(Value options, const char* api);
// A copy of a BufferSource's bytes, TypeError for anything else.
std::vector<uint8_t> readBytes(Value source, const char* api);

// ---------------------------------------------------------------- instance.cpp

// A new Instance's object, its imports read from `imports`.
Value instantiate(const ModuleData& module, Rooted<Value>& imports, Rooted<Value>& prototype,
                  const char* api);

// ---------------------------------------------------------------- js_string.cpp

inline constexpr std::string_view kJsStringModule = "wasm:js-string";
bool isJsStringBuiltin(std::string_view name);
// Whether the import, one the options supply, has the type the engine's
// function or constant has.
bool builtinImportFits(const wasm::Module& module, const Import& import);
// The function for an import that fits, of the type the module declares.
Pinned<HostFunction> jsStringBuiltin(const CompiledModule& compiled, const Import& import);

// ---------------------------------------------------------------- clone.cpp

// Structured clone within the thread (runtime/wasm_hooks.h). A DataCloneError
// for an object of the API that cannot be cloned.
bool cloneValue(Rooted<Value>& in, Rooted<Value>& out);

}  // namespace bronze::wasm::api

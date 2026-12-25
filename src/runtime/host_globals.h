#pragma once

#include <functional>
#include <span>
#include <string>
#include <string_view>

#include "runtime/value.h"

// The host-global registry: names an EMBEDDING host has provided values for,
// consulted by `bronze_global_get` after the builtin ladder and before its
// fatal. This is the runtime half of `--host-globals`: lowering admits the
// names onto its provided-globals list at compile time, and the host registers
// the values before `bronze_main` runs.
//
// Its own header rather than a line among the runtime's internal ones, because
// it has a caller OUTSIDE src/runtime: the embed module wraps
// `rtRegisterHostGlobal` for hosts, and the `rt_*.h` headers are the runtime's
// internal surface. The registry itself
// still lives in rt_state.cpp with the other root sources — embed only calls
// it, and the runtime never learns the embed module exists.

namespace bronze::runtime {

// The registry is PER REALM (Realm::hostGlobals): a registration lands in the
// realm current at the call, and a lookup, a lazy name, the list a compilation
// admits (rtHostGlobalEntries) all read the current realm's. Two realms on one
// thread hold two separate sets, so what a host installs for one — its
// namespaces, its class prototypes, its document — cannot be reached, or
// replaced, from the other; a new realm has none until the host installs them
// there. What is registered before the thread has any realm goes to the
// default realm when it is made.
//
// Register (or replace) a host global. The value is rooted by its realm, so it
// survives collections for the life of the realm. A name
// that collides with a builtin is unreachable: `bronze_global_get` asks the
// builtins first, deliberately — a host must not be able to swap out `Math`
// under compiled code that was optimized against it.
//
// The KIND says what a page's write to the name does (WebIDL's attributes on
// the Window). Replaceable, the default: the write makes it an ordinary own
// data property of the global object, and the realm reads the name from the
// global object from then on. Readonly (`document`, `window`, `top`): a
// non-writable, non-configurable property, so the write is a sloppy no-op and
// a strict TypeError, delete and defineProperty are refused, and the registry
// keeps answering. Accessor kinds are registered
// with rtRegisterHostGlobalAccessor.
enum class HostGlobalKind : uint8_t { Replaceable = 0, Readonly = 1, Accessor = 2 };
void rtRegisterHostGlobal(const std::string& name, Value value,
                          HostGlobalKind kind = HostGlobalKind::Replaceable);

// A host global that is an ACCESSOR on the global object (`location`, `name`,
// `status`, the `on*` handlers): a bare read calls `getter` with the global
// object as receiver, and a write — bare or through `window.x` — calls
// `setter` with the value. `setter` undefined makes it read-only (a sloppy
// no-op, a strict TypeError). Its reads are never cached.
// `configurable` false: an [LegacyUnforgeable] accessor (`location`), which a
// page can neither delete nor redefine.
void rtRegisterHostGlobalAccessor(const std::string& name, Value getter, Value setter,
                                  bool configurable = true);

// A page wrote or defined `name` on `realmGlobal` (rtNoteGlobalObjectWrite):
// a registry name of the Replaceable or Readonly kind is overridden in that
// realm and read from the global object from then on.
void rtNoteHostGlobalOverridden(Value realmGlobal, std::string_view name);

// The registered value for `name`, through the out parameter. False when the
// host never registered the name — which is not the same as a registered
// `undefined`, and why this is not "return undefined for a miss".
bool rtHostGlobalLookup(const std::string& name, Value& out);

// ---- lazy host globals --------------------------------------------------------
//
// A name the host registers now and fills only when a program first reads it:
// the registry lists it (so compiled programs see it on the manifest, and
// `typeof name` answers), and the first lookup runs `init`, which registers
// the real value through rtRegisterHostGlobal. A host's whole wrapper module
// can wait that way until a program touches one of its names. Several names
// may share one init; init must be idempotent, since forcing any one of them
// runs it, and the others' pending entries are dropped as init registers them.
//
// On a realm's global object a pending name is an accessor whose getter forces
// it and whose setter forces it and then registers the assigned value (a
// module's `globalThis.X = ...` while its init runs). The accessor pair is
// made by the hook the embed layer installs (rtSetLazyGlobalAccessorHook):
// building a host function is the embed module's business.
//
// A lookup that forces a name the init did not register answers undefined.
void rtRegisterLazyHostGlobal(const std::string& name, std::function<void()> init);
// Run the pending init for `name`, if it still has one.
void rtForceLazyHostGlobal(const std::string& name);
// Whether `name` is registered, eager or pending, without forcing it.
bool rtHostGlobalRegistered(const std::string& name);
// Whether an init is running on this thread: a module entry run from one does
// not drain the microtask queue, whose jobs belong to the program that
// touched the name.
bool rtInLazyGlobalInit();
// Run `init` as a lazy global's init runs: for a host deferring work behind
// something other than a global name (a namespace accessor).
void rtRunAsLazyInit(const std::function<void()>& init);
// Returns the global object as it is after the define, which may have moved
// it (a slot block that grows).
using LazyGlobalAccessorHook = Value (*)(Value globalObject, const std::string& name);
void rtSetLazyGlobalAccessorHook(LazyGlobalAccessorHook hook);
LazyGlobalAccessorHook rtLazyGlobalAccessorHook();

// ---- named globals ------------------------------------------------------------
//
// Names nobody registered that the host can still answer: a page's elements by
// their id (HTML's named access on the Window object). Asked last, when neither
// the registry nor the global object nor its prototypes hold the name, so an
// ordinary global never pays for it. `settled` on a miss says the name stays
// absent until rtBumpGlobalReadEpoch, so the read may be cached as absent; a
// name found is never cached.
struct NamedGlobalAnswer {
    Value value;
    bool found = false;
    bool settled = true;
};
using NamedGlobalHook = NamedGlobalAnswer (*)(std::string_view name);
void rtSetNamedGlobalHook(NamedGlobalHook hook);
// The hook's answer for the current realm; not found with no hook.
NamedGlobalAnswer rtNamedGlobalLookup(std::string_view name);

// The builtins a host's registration REPLACES rather than loses to: namespaces
// compiled code calls into but is never optimized against, where a host may
// carry the fuller implementation. `performance` (a browser host's clock: bro's
// follows virtual time in headless) and `Intl` (bronze's own is a minimal
// subset; bro registers the complete one: NumberFormat grouping, formatToParts,
// PluralRules, RelativeTimeFormat, ...). `bronze_global_get` and the embed
// API's `globalValue` both ask this first, so they cannot answer differently.
inline bool rtHostShadowsBuiltin(const std::string& name) {
    return name == "performance" || name == "Intl" || name == "console" || name == "Blob" ||
           name == "File" || name == "FormData" || name == "Request" || name == "Response" ||
           name == "TextEncoder" || name == "TextDecoder" || name == "TextEncoderStream" ||
           name == "TextDecoderStream" || name == "btoa" || name == "atob" ||
           name == "queueMicrotask" || name == "setTimeout" || name == "clearTimeout" ||
           name == "setInterval" || name == "clearInterval" || name == "DOMException" ||
           name == "AbortController" || name == "AbortSignal" || name == "structuredClone" ||
           name == "ReadableStream" || name == "ReadableStreamDefaultReader" ||
           name == "ReadableStreamDefaultController" || name == "WritableStream" ||
           name == "WritableStreamDefaultWriter" || name == "WritableStreamDefaultController" ||
           name == "TransformStream" || name == "TransformStreamDefaultController" ||
           name == "CompressionStream" || name == "DecompressionStream" || name == "URL" ||
           name == "URLSearchParams" || name == "URLPattern" || name == "Event" ||
           name == "CustomEvent" || name == "EventTarget" || name == "MessageEvent" ||
           name == "MessagePort" || name == "MessageChannel" || name == "BroadcastChannel" ||
           name == "Headers" || name == "Crypto" || name == "CryptoKey" ||
           name == "SubtleCrypto" || name == "crypto" || name == "Navigator" ||
           name == "navigator" || name == "CountQueuingStrategy" ||
           name == "ByteLengthQueuingStrategy";
}

// ---- CreateDynamicFunction, delegated ---------------------------------------
//
// `new Function(src)` is out of scope for an AOT compiler and the four dynamic
// constructors refuse it by name (builtin_function.cpp, builtin_function_kinds
// .cpp). That refusal is right for bronze ALONE and wrong for bronze inside a
// host that already runs an interpreter: bro embeds one, and a page it loads
// may hand a compiled program a function it built from a string — three.js's
// editor compiles every user script that way. Such a host can answer 27.3.1.1
// itself, so it is given the chance to.
//
// The hook is NOT a way to make bronze evaluate anything. It hands the host the
// arguments and takes back whatever callable the host produced; the runtime
// neither parses the source nor learns what the result is made of. With no hook
// installed the refusal stands exactly as before, which is what keeps a
// standalone bronze program honest about the feature it does not have.
//
// `kind` says WHICH constructor was called, because the four are distinct
// intrinsics and a host that answers `Function` must not silently answer
// `AsyncFunction` too.
enum class DynamicFunctionKind : uint32_t {
    Ordinary = 0,
    Generator = 1,
    Async = 2,
    AsyncGenerator = 3,
};

// The arguments are 27.3.1.1's: zero or more parameter lists followed by a
// body, all unconverted — ToString is the host's to perform, because a host
// that refuses a non-string argument wants to say so in its own words. `args`
// points at ROOTED slots (rt_roots.h RootedArgs::data), so the span stays
// current across anything the host allocates.
using DynamicFunctionHost =
    std::function<Value(DynamicFunctionKind kind, std::span<const Value> args)>;

// Install (or clear, with an empty function) the host's answer. Process-wide
// and set once at startup, like the host globals beside it.
void rtSetDynamicFunctionHost(DynamicFunctionHost host);
void rtSetDefaultDynamicFunctionHost(DynamicFunctionHost host);

// The installed answer, or an empty std::function when there is none — which
// is the signal to refuse.
const DynamicFunctionHost& rtDynamicFunctionHost();

// What `new Function(...)` and its three siblings are once a host is
// installed: its answer, inheriting from the new.target's `prototype`
// (builtin_function.cpp).
Value rtDynamicFunction(DynamicFunctionKind kind, uint32_t argc, const uint64_t* argv);

// ---- eval, delegated --------------------------------------------------------
//
// `eval` is `Function`'s sibling (19.2.1): a global function whose argument is
// SOURCE TEXT compiled at run time. bronze provides it as a real global — so
// `typeof eval` answers, `const e = eval` is a value, and the indirect
// spelling calls the same object — whose body delegates to this hook exactly
// as the four dynamic-function constructors delegate to theirs, and refuses
// with a catchable TypeError when no host installed one.
//
// What a host CANNOT be handed is the caller's scope: an AOT-compiled frame
// has no environment record to reify. Both spellings therefore get the
// INDIRECT semantics — the source evaluates against the global environment —
// which is 19.2.1's own behavior for every call that is not syntactically
// direct, and the only honest contract a compiled program can offer. The
// lowering warns at a syntactically direct call site, since source that reads
// the caller's locals would diverge silently.
//
// The runtime performs 19.2.1 step 2 itself (a non-string argument comes
// straight back, never reaching the hook), so the hook only ever sees source
// text. The argument is a ROOTED slot, current across anything the hook
// allocates.
using DynamicEvalHost = std::function<Value(Value source)>;

// Install (or clear, with an empty function) the host's answer. Process-wide
// and set once at startup, like the host globals beside it.
void rtSetDynamicEvalHost(DynamicEvalHost host);
void rtSetDefaultDynamicEvalHost(DynamicEvalHost host);

// The installed answer, or an empty std::function when there is none — which
// is the signal to refuse.
const DynamicEvalHost& rtDynamicEvalHost();

// ---- import(), delegated ----------------------------------------------------
//
// The module graph answers every `import()` whose specifier it could read at
// compile time — a string literal, or a template literal it could glob — and
// those calls never reach the runtime. What does reach it is the rest: a
// specifier that was a variable, or a template bounded by nothing. A
// standalone program has no answer for those and the call rejects; a host that
// can load a module at run time may install one here and is handed the
// specifier (a ROOTED slot, current across anything the host allocates,
// unconverted — ToString is the host's) and the importing module's URL, the
// same text its `import.meta.url` reads, which is what a relative specifier is
// resolved against. What the host returns is the call's value, uninspected;
// the program is awaiting it, so a promise is the honest shape.
using DynamicImportHost = std::function<Value(Value specifier, const std::string& referrerUrl)>;

// Install (or clear, with an empty function) the host's answer. Process-wide
// and set once at startup, like the host globals beside it.
void rtSetDynamicImportHost(DynamicImportHost host);

// The installed answer, or an empty std::function when there is none — which
// is the signal to reject.
const DynamicImportHost& rtDynamicImportHost();

// `import.meta.resolve` of a package's name: the path of the file it names for
// a module at `referrerPath`, or "" with `error` saying why there is none. Per
// thread; the evaluator sets it for the program it runs. A built program has
// none, and the call throws.
using ModuleResolveHost = std::function<std::string(
    const std::string& specifier, const std::string& referrerPath, std::string& error)>;
void rtSetModuleResolveHost(ModuleResolveHost host);
const ModuleResolveHost& rtModuleResolveHost();

}  // namespace bronze::runtime

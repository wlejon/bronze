// The raise helpers and the `Error` family (exception.h says how a throw
// travels).

#include "runtime/iterator.h"
#include "runtime/exception.h"
#include "runtime/ic_harvest.h"
#include "runtime/stack_trace.h"
#include "runtime/tls_block.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include "abi/bronze_abi.h"
#include "runtime/builtin_object.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/map.h"
#include "runtime/object.h"
#include "runtime/host_globals.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_replaceable_builtins.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/script_scope.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

struct ErrorClass {
    const char* name;
    ErrorKind kind;
    // Each class needs its OWN code pointer, because function objects for
    // native code are interned by code pointer (`bronze_function_singleton`).
    // Sharing one made `Error`, `TypeError` and `RangeError` the same object,
    // so the last class built won every `.prototype` and `new Error("x").name`
    // answered "RangeError".
    bronze_fn_code code;
    Value constructor = Value::fromUndefined();
    Value prototype = Value::fromUndefined();
};

// The two keys `rtErrorText` reads, as the ARENA-INTERNED headers the shapes
// hold. Taken off Error.prototype's shape once, which is the only way to get
// them without calling rtMakeString — and rtErrorText must not allocate:
// console.log's walk holds raw `ArrayHeader*`/`ObjectHeader*` across every
// element it formats, so one allocation inside it moves the container out
// from under the loop (it crashed under BRONZE_GC_STRESS=1 printing an array
// of two errors).
thread_local StringHeader* g_nameKey = nullptr;
thread_local StringHeader* g_messageKey = nullptr;

uint64_t errorCtorError(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t errorCtorTypeError(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t errorCtorRangeError(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t errorCtorSyntaxError(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t errorCtorReferenceError(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t errorCtorURIError(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t errorCtorEvalError(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t errorCtorAggregateError(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t errorCtorSuppressedError(uint64_t, uint64_t, uint32_t, const uint64_t*);

// Order matters only in that `Error` is first: the other two chain their
// prototypes to its, so it has to exist before they are built.
thread_local ErrorClass g_errorClasses[] = {
    {"Error", ErrorKind::Error, errorCtorError},
    {"TypeError", ErrorKind::TypeError, errorCtorTypeError},
    {"RangeError", ErrorKind::RangeError, errorCtorRangeError},
    {"SyntaxError", ErrorKind::SyntaxError, errorCtorSyntaxError},
    {"ReferenceError", ErrorKind::ReferenceError, errorCtorReferenceError},
    {"URIError", ErrorKind::URIError, errorCtorURIError},
    {"EvalError", ErrorKind::EvalError, errorCtorEvalError},
    {"AggregateError", ErrorKind::AggregateError, errorCtorAggregateError},
    {"SuppressedError", ErrorKind::SuppressedError, errorCtorSuppressedError},
};

ErrorClass& classFor(ErrorKind kind) {
    for (ErrorClass& cls : g_errorClasses) {
        if (cls.kind == kind) return cls;
    }
    return g_errorClasses[0];
}

// A fresh instance of one class, with no `message` of its own — which is what
// `new Error()` builds, and why the prototype carries the empty string.
Value newErrorInstance(ErrorClass& cls) {
    ObjectHeader* instance = ObjectHeader::create(
        rtHeap(), rtArena(), cls.constructor.asObject<FunctionHeader>()->instance_shape);
    instance->header.flags = HeapKind::Plain;
    Rooted<Value> out{Value::fromObject(instance)};
    rtMarkErrorData(out);
    return out.get();
}

// 20.5.1.1 step 4 is CreateNonEnumerableDataPropertyOrThrow: `message` must
// not be enumerable, or `Object.keys(err)` would report it and a `for-in`
// over an error would visit it.
void setMessage(Rooted<Value>& self, Rooted<Value>& message) {
    Rooted<Value> key{rtMakeString("message")};
    self.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, message,
                                                 /*ic=*/nullptr, /*enumerable=*/false,
                                                 /*defineOwn=*/true);
}

// 20.5.8.1 InstallErrorCause(O, options). The property is installed ONLY when
// `options` is an object that HAS a `cause` — an options object without one, or
// a non-object second argument, leaves the instance without the property at
// all, so `'cause' in new Error("m", {})` is false while
// `'cause' in new Error("m", {cause: undefined})` is true. That distinction is
// the whole reason this is HasProperty and not "is the read undefined".
//
// The presence test walks the prototype chain (step 1.a is HasProperty, not
// HasOwnProperty), so an options object inheriting `cause` installs it.
//
// Non-enumerable, like `message`: step 1.b is
// CreateNonEnumerableDataPropertyOrThrow, so `Object.keys(err)` stays empty.
void installErrorCause(Rooted<Value>& self, Rooted<Value>& options) {
    if (!options.get().isObject()) return;
    Rooted<Value> key{rtMakeString("cause")};
    // `in`'s operand order: the KEY first, the object second.
    if (!bronze_has_property(key.get().rawBits(), options.get().rawBits())) return;
    // The read can run a getter, so the result is rooted before `setProp`
    // allocates a slot for it — and the key is re-derived from its own root
    // rather than held as raw bits across that call.
    Rooted<Value> cause{Value(bronze_elem_get(options.get().rawBits(), key.get().rawBits()))};
    self.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, cause,
                                                 /*ic=*/nullptr, /*enumerable=*/false,
                                                 /*defineOwn=*/true);
}

// Registered on first use, NOT at static initialization: `rtHeap()` returns a
// namespace-scope object in another translation unit, and registering into it
// from this one's static initializer is the initialization-order fiasco —
// which showed up as the roots being silently dropped when the heap's own
// constructor ran afterwards, and then as a crash under BRONZE_GC_STRESS=1
// with the error prototypes collected out from under the classes.
void ensureErrorRoots() {
    Heap& heap = rtHeap();
    static thread_local bool registered = false;
    if (!registered) {
        registered = true;
        heap.add_root_source([](const Heap::RootVisitor& visit) {
            for (ErrorClass& c : g_errorClasses) {
                visit(c.constructor);
                visit(c.prototype);
            }
        });
    }
}

// The constructor body: `this.message = argv[0]` when an argument was passed,
// and nothing otherwise — 20.5.1.1 leaves `message` off the instance entirely
// for `new Error()`, so the prototype's empty string shows through and
// `Object.keys(new Error())` is `[]`.
//
// 20.5.1.1 opens with "if NewTarget is undefined, let newTarget be the active
// function object", which is the spec saying `Error("x")` and `new Error("x")`
// build the same thing. Reached as a plain call, `this` is not an ordinary
// object, so the instance is made here rather than borrowed.
uint64_t errorCtorImpl(ErrorKind kind, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        self.set(newErrorInstance(classFor(kind)));
    } else {
        rtMarkErrorData(self);
    }
    RootedArgs args{argc, argv};
    // Step 3: an absent or `undefined` message leaves `message` off the
    // instance — but step 4's options are read either way, so
    // `new Error(undefined, {cause: x})` still carries the cause.
    if (!args[0].isUndefined()) {
        Rooted<Value> message{rtValueToString(args[0])};
        setMessage(self, message);
    }
    bronze_install_stack(self.get());
    Rooted<Value> options{args[1]};
    installErrorCause(self, options);
    return self.get().rawBits();
}

uint64_t errorCtorError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return errorCtorImpl(ErrorKind::Error, thisBits, argc, argv);
}
uint64_t errorCtorTypeError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return errorCtorImpl(ErrorKind::TypeError, thisBits, argc, argv);
}
uint64_t errorCtorRangeError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return errorCtorImpl(ErrorKind::RangeError, thisBits, argc, argv);
}
uint64_t errorCtorSyntaxError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return errorCtorImpl(ErrorKind::SyntaxError, thisBits, argc, argv);
}
uint64_t errorCtorReferenceError(uint64_t, uint64_t thisBits, uint32_t argc,
                                 const uint64_t* argv) {
    return errorCtorImpl(ErrorKind::ReferenceError, thisBits, argc, argv);
}
uint64_t errorCtorURIError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return errorCtorImpl(ErrorKind::URIError, thisBits, argc, argv);
}
uint64_t errorCtorEvalError(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return errorCtorImpl(ErrorKind::EvalError, thisBits, argc, argv);
}

// 20.5.7.1.1 AggregateError(errors, message): the family constructor with one
// leading argument more. `message` is argv[1] where the others read argv[0],
// and `errors` — the iterable, materialized to an array — becomes a
// non-enumerable own property (step 5 is CreateNonEnumerableDataProperty), so
// `Object.keys` of one is as empty as any other error's.
uint64_t errorCtorAggregateError(uint64_t, uint64_t thisBits, uint32_t argc,
                                 const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        self.set(newErrorInstance(classFor(ErrorKind::AggregateError)));
    } else {
        rtMarkErrorData(self);
    }
    RootedArgs args{argc, argv};
    if (!args[1].isUndefined()) {
        Rooted<Value> message{rtValueToString(args[1])};
        setMessage(self, message);
    }
    bronze_install_stack(self.get());
    // 20.5.7.1.1 step 4: the options are the THIRD argument here, one along
    // from every other error class, because `errors` comes first.
    Rooted<Value> options{args[2]};
    installErrorCause(self, options);
    // Step 4: CreateListFromIterable over `errors`. A non-iterable argument
    // is the TypeError rtOpenIterator raises.
    Rooted<Value> source{args[0]};
    Rooted<Value> list{Value(bronze_create_array(0))};
    Rooted<Value> rec{rtOpenIterator(source.get())};
    rtCloseIteratorOnThrow(rec, [&] {
        while (bronze_iter_step(rec.get().rawBits())) {
            Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
            bronze_array_append(list.get().rawBits(), item.get().rawBits());
        }
    });
    Rooted<Value> errorsKey{rtMakeString("errors")};
    self.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), errorsKey, list,
                                                 /*ic=*/nullptr, /*enumerable=*/false,
                                                 /*defineOwn=*/true);
    return self.get().rawBits();
}

// Explicit Resource Management: SuppressedError(error, suppressed, message).
// Defines non-enumerable `error` and `suppressed` data properties and optional
// `message` (no `cause` options object).
uint64_t errorCtorSuppressedError(uint64_t, uint64_t thisBits, uint32_t argc,
                                  const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        self.set(newErrorInstance(classFor(ErrorKind::SuppressedError)));
    } else {
        rtMarkErrorData(self);
    }
    RootedArgs args{argc, argv};
    if (argc >= 3 && !args[2].isUndefined()) {
        Rooted<Value> message{rtValueToString(args[2])};
        setMessage(self, message);
    }
    Rooted<Value> errVal{argc >= 1 ? args[0] : Value::fromUndefined()};
    Rooted<Value> supVal{argc >= 2 ? args[1] : Value::fromUndefined()};
    Rooted<Value> errKey{rtMakeString("error")};
    self.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), errKey, errVal,
                                                 /*ic=*/nullptr, /*enumerable=*/false,
                                                 /*defineOwn=*/true);
    Rooted<Value> supKey{rtMakeString("suppressed")};
    self.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), supKey, supVal,
                                                 /*ic=*/nullptr, /*enumerable=*/false,
                                                 /*defineOwn=*/true);
    bronze_install_stack(self.get());
    return self.get().rawBits();
}

// 20.5.3.4 Error.prototype.toString. It exists here because linking
// `Error.prototype` to `Object.prototype` above would otherwise hand every
// error `Object.prototype.toString`, and `String(new TypeError("boom"))` would
// quietly become "[object Object]" where the language says "TypeError: boom" —
// a wrong answer arriving as a side effect of fixing the chain.
//
// `name` and `message` are read through the ordinary walk (steps 3 and 5 are
// Get, not own-property reads), so a subclass that sets `this.name` in its
// constructor is answered by its own value, and an error given neither is
// answered from this prototype's pair.
uint64_t errorProtoToString(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject()) {
        return rtThrowTypeError("Error.prototype.toString called on a value that is not an object")
            .rawBits();
    }
    Rooted<Value> nameKey{rtMakeString("name")};
    Rooted<Value> name{self.get().asObject<ObjectHeader>()->getProp(rtHeap(), nameKey)};
    // Each Get can run a getter, so each result is rooted before the next one
    // allocates, and ToString of it is a second collection point again.
    name.set(name.get().isUndefined() ? rtMakeString("Error") : rtValueToString(name.get()));
    Rooted<Value> msgKey{rtMakeString("message")};
    Rooted<Value> msg{self.get().asObject<ObjectHeader>()->getProp(rtHeap(), msgKey)};
    msg.set(msg.get().isUndefined() ? rtMakeString("") : rtValueToString(msg.get()));

    const std::string nameText = rtUtf8Chars(name.get().asString<StringHeader>());
    const std::string msgText = rtUtf8Chars(msg.get().asString<StringHeader>());
    if (nameText.empty()) return msg.get().rawBits();
    if (msgText.empty()) return name.get().rawBits();
    return rtMakeString(nameText + ": " + msgText).rawBits();
}

uint64_t errorCaptureStackTrace(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (!args[0].isObject()) {
        return rtThrowTypeError("Error.captureStackTrace: first argument must be an object")
            .rawBits();
    }
    Value skipFn = argc >= 2 ? args[1] : Value::fromUndefined();
    bronze_install_stack(args[0], skipFn);
    return Value::fromUndefined().rawBits();
}

uint64_t errorIsError(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc == 0) return Value::fromBool(false).rawBits();
    return Value::fromBool(rtHasErrorData(Value(argv[0]))).rawBits();
}

void ensureErrorClasses() {
    (void)rtHeap();
    if (g_errorClasses[0].constructor.isObject()) return;
    ensureErrorRoots();

    for (ErrorClass& cls : g_errorClasses) {
        // 20.5.1 gives `Error` and each NativeError length 1; 20.5.7.1
        // gives `AggregateError` 2 (errors, message); SuppressedError has 3.
        const uint32_t length = cls.kind == ErrorKind::SuppressedError
                                    ? 3
                                    : (cls.kind == ErrorKind::AggregateError ? 2 : 1);
        Rooted<Value> ctor{rtNativeFunction(cls.code, 1, cls.name, length)};
        // `Error.prototype` and `TypeError.prototype` must be distinct objects
        // with the second's prototype pointing at the first, which is exactly
        // what `class TypeError extends Error` would build — so it is built the
        // same way, with a root shape naming the parent.
        //
        // `Error.prototype`'s own parent is `Object.prototype` (20.5.3), and it
        // is named here rather than left to the chain-end fallback: that
        // fallback is a step the property path takes for receivers with a
        // members TABLE (an array, a Map), and an error instance is an ordinary
        // object whose walk simply ends. Without the link, `e.hasOwnProperty`
        // was `undefined` and `String(e)` was "Cannot convert object to
        // primitive value" — an object that is on the chain in the language but
        // was not on one here.
        Rooted<Value> objectProto{rtObjectPrototype()};
        Value parentProto =
            (&cls == &g_errorClasses[0]) ? objectProto.get() : g_errorClasses[0].prototype;
        Rooted<Value> parent{parentProto};
        ObjectHeader* protoObj =
            ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(parent.get()));
        protoObj->header.flags = HeapKind::Plain;
        Rooted<Value> proto{Value::fromObject(protoObj)};

        // 20.5.3.2 and 20.5.3.3: both are data properties ON THE PROTOTYPE,
        // so an instance that was given neither still answers them, and
        // neither appears in `Object.keys` of an instance.
        Rooted<Value> nameKey{rtMakeString("name")};
        Rooted<Value> nameVal{rtMakeString(cls.name)};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), nameKey, nameVal,
                                                     /*ic=*/nullptr, /*enumerable=*/false);
        Rooted<Value> msgVal{rtMakeString("")};
        setMessage(proto, msgVal);

        // 10.2.5 step 6 again, for a class the runtime provides rather than
        // one the program wrote: `e.constructor` is how idiomatic code asks
        // what kind of error it caught, and without the back-pointer
        // `e.constructor.name` threw on undefined. A DEFINITION, because
        // `TypeError.prototype` inherits from `Error.prototype` and must get
        // its own rather than write through to the parent's.
        Rooted<Value> ctorKey{rtMakeString("constructor")};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), ctorKey, ctor,
                                                     /*ic=*/nullptr, /*enumerable=*/false,
                                                     /*defineOwn=*/true);

        FunctionHeader* fn = ctor.get().asObject<FunctionHeader>();
        fn->prototype = proto.get();
        fn->instance_shape = rtNewRootShape(proto.get());
        cls.constructor = ctor.get();
        cls.prototype = proto.get();
    }

    // 20.5.3.4, on `Error.prototype` ALONE: 20.5.6.3 gives a NativeError
    // prototype `constructor`, `message` and `name` and nothing else, so
    // `TypeError.prototype.toString` is this same function reached by the walk
    // — which is what makes `String(new TypeError("boom"))` read "TypeError:
    // boom" off the nearer `name`.
    {
        Rooted<Value> proto{g_errorClasses[0].prototype};
        Rooted<Value> key{rtMakeString("toString")};
        Rooted<Value> fn{rtNativeFunction(errorProtoToString, 0, "toString", 0)};
        proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fn,
                                                      /*ic=*/nullptr, /*enumerable=*/false,
                                                      /*defineOwn=*/true);
        g_errorClasses[0].prototype = proto.get();
    }

    {
        Rooted<Value> ctorRoot{g_errorClasses[0].constructor};
        rtEnsureFunctionProperties(ctorRoot);
        Rooted<Value> props{ctorRoot.get()};

        Rooted<Value> limitKey{rtMakeString("stackTraceLimit")};
        Rooted<Value> limitVal{Value::fromDouble(10.0)};
        props.get().asObject<ObjectHeader>()->setProp(
            rtHeap(), rtArena(), limitKey, limitVal,
            /*ic=*/nullptr, /*enumerable=*/true, /*defineOwn=*/true,
            /*receiver=*/nullptr, /*refused=*/nullptr,
            /*writable=*/true, /*configurable=*/true);
        rtRegisterReplaceableBuiltin(props.get(), "stackTraceLimit", ReplaceableBuiltin::ErrorStackTraceLimit,
                                     limitVal.get());

        Rooted<Value> capKey{rtMakeString("captureStackTrace")};
        Rooted<Value> capFn{rtNativeSingleton(errorCaptureStackTrace, 0, "captureStackTrace", 2)};
        props.get().asObject<ObjectHeader>()->setProp(
            rtHeap(), rtArena(), capKey, capFn,
            /*ic=*/nullptr, /*enumerable=*/false, /*defineOwn=*/true,
            /*receiver=*/nullptr, /*refused=*/nullptr,
            /*writable=*/true, /*configurable=*/true);

        Rooted<Value> isErrKey{rtMakeString("isError")};
        Rooted<Value> isErrFn{rtNativeSingleton(errorIsError, 1, "isError", 1)};
        props.get().asObject<ObjectHeader>()->setProp(
            rtHeap(), rtArena(), isErrKey, isErrFn,
            /*ic=*/nullptr, /*enumerable=*/false, /*defineOwn=*/true,
            /*receiver=*/nullptr, /*refused=*/nullptr,
            /*writable=*/true, /*configurable=*/true);
    }

    // 20.5.6.2 (and 20.5.7.2 for AggregateError): the [[Prototype]] of every
    // other class's constructor is %Error%. Last, once each class has its
    // constructor, so a re-entry from here finds them all built.
    for (size_t i = 1; i < std::size(g_errorClasses); ++i) {
        Rooted<Value> ctor{g_errorClasses[i].constructor};
        Rooted<Value> base{g_errorClasses[0].constructor};
        rtObjectSetPrototypeOfOrdinary(ctor, base);
        g_errorClasses[i].constructor = ctor.get();
    }

    // The two keys the error prototype was just given, recovered as the
    // arena-interned headers the walk above already holds. Both are string
    // keys by construction; the filter says so rather than assuming it, since
    // a shape's own keys are no longer strings by definition.
    for (PropertyKey key :
         g_errorClasses[0].prototype.asObject<ObjectHeader>()->shape->ownKeysInInsertionOrder()) {
        StringHeader* name = key.string();
        if (!name) continue;
        const std::string text = rtUtf8Chars(name);
        if (text == "name") g_nameKey = name;
        if (text == "message") g_messageKey = name;
    }
}

// One data property of an object or of anything on its prototype chain,
// without the accessor path and without allocating. Answers false for an
// accessor, for a dictionary-mode object and for a missing key: every one of
// those is a reason for the caller to print the value some other way rather
// than to invent a rendering.
bool lookupDataProperty(ObjectHeader* obj, StringHeader* key, Value& out) {
    for (uint32_t depth = 0; depth <= ObjectHeader::kMaxPrototypeDepth; ++depth) {
        ObjectHeader* cur = depth == 0 ? obj : obj->protoAncestor(depth);
        if (cur == nullptr) return false;
        PropertyInfo info;
        if (cur->shape != nullptr && cur->shape->lookupProperty(key, info)) {
            if (info.accessor) return false;
            out = cur->getSlot(info.slot);
            return true;
        }
    }
    return false;
}

}  // namespace

// The value travels unrooted inside the exception: nothing between the throw
// and the catch that takes it allocates (unwinding runs destructors, and no
// runtime destructor allocates), so nothing can move it on the way.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4646)  // exception.h: noreturn with a non-void type
#endif
Value rtThrow(Value thrown) {
    throw brass::runtime::BrassException(brass::HostValue::from_raw(thrown.rawBits()));
}

Value rtThrowError(ErrorKind kind, const std::string& message) {
    ensureErrorClasses();
    ErrorClass& cls = classFor(kind);
    Rooted<Value> msg{rtMakeString(message)};
    Rooted<Value> self{newErrorInstance(cls)};
    setMessage(self, msg);
    bronze_install_stack(self.get());
    rtThrow(self.get());
}

Value rtThrowTypeError(const std::string& message) {
    rtThrowError(ErrorKind::TypeError, message);
}

Value rtThrowRangeError(const std::string& message) {
    rtThrowError(ErrorKind::RangeError, message);
}

Value rtThrowOutOfMemory() {
    // Building the error allocates; when THAT allocation fails too, this is
    // re-entered and throws a value that needs no memory.
    static thread_local bool building = false;
    if (building) rtThrow(Value::fromUndefined());
    building = true;
    struct Reset {
        ~Reset() { building = false; }
    } reset;
    rtThrowError(ErrorKind::RangeError, "out of memory");
}

Value rtThrowSyntaxError(const std::string& message) {
    rtThrowError(ErrorKind::SyntaxError, message);
}

Value rtThrowReferenceError(const std::string& message) {
    rtThrowError(ErrorKind::ReferenceError, message);
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

Value rtErrorConstructor(const std::string& name) {
    for (const ErrorClass& cls : g_errorClasses) {
        if (name == cls.name) {
            ensureErrorClasses();
            return cls.constructor;
        }
    }
    return Value::fromUndefined();
}

Value rtNewErrorValue(ErrorKind kind, const std::string& message) {
    ensureErrorClasses();
    Rooted<Value> self{newErrorInstance(classFor(kind))};
    if (!message.empty()) {
        Rooted<Value> msg{rtMakeString(message)};
        setMessage(self, msg);
    }
    bronze_install_stack(self.get());
    return self.get();
}

Value rtNewSuppressedError(Rooted<Value>& error, Rooted<Value>& suppressed,
                           const std::string& message) {
    ensureErrorClasses();
    Rooted<Value> self{newErrorInstance(classFor(ErrorKind::SuppressedError))};
    if (!message.empty()) {
        Rooted<Value> msg{rtMakeString(message)};
        setMessage(self, msg);
    }
    bronze_install_stack(self.get());
    Rooted<Value> errKey{rtMakeString("error")};
    self.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), errKey, error,
                                                 /*ic=*/nullptr, /*enumerable=*/false,
                                                 /*defineOwn=*/true);
    Rooted<Value> supKey{rtMakeString("suppressed")};
    self.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), supKey, suppressed,
                                                 /*ic=*/nullptr, /*enumerable=*/false,
                                                 /*defineOwn=*/true);
    return self.get();
}

namespace {

thread_local Value g_errorDataSet = Value::fromUndefined();

Value ensureErrorDataSet() {
    if (!g_errorDataSet.isObject()) {
        g_errorDataSet = rtNewWeakSet();
        rtHeap().add_permanent_root(&g_errorDataSet);
    }
    return g_errorDataSet;
}

}  // namespace

void rtMarkErrorData(Rooted<Value>& obj) {
    if (!obj.get().isObject()) return;
    Rooted<Value> set{ensureErrorDataSet()};
    MapHeader::set(rtHeap(), set, obj, obj);
}

bool rtHasErrorData(Value v) {
    if (!v.isObject() || !g_errorDataSet.isObject()) return false;
    Rooted<Value> set{g_errorDataSet};
    Rooted<Value> key{v};
    return MapHeader::find(rtHeap(), set, key) != UINT32_MAX;
}

bool rtIsErrorInstance(Value v) {
    if (!g_errorClasses[0].prototype.isObject()) return false;
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    ObjectHeader* obj = v.asObject<ObjectHeader>();
    const uint64_t errorProtoBits = g_errorClasses[0].prototype.rawBits();
    // `TypeError.prototype` and its like have no [[ErrorData]].
    for (const auto& kind : g_errorClasses) {
        if (kind.prototype.rawBits() == v.rawBits()) return false;
    }
    for (uint32_t depth = 1; depth <= ObjectHeader::kMaxPrototypeDepth; ++depth) {
        ObjectHeader* ancestor = obj->protoAncestor(depth);
        if (!ancestor) return false;
        if (Value::fromObject(ancestor).rawBits() == errorProtoBits) return true;
    }
    return false;
}

bool rtErrorText(Value v, std::string& out) {
    if (g_nameKey == nullptr || g_messageKey == nullptr) return false;
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    ObjectHeader* obj = v.asObject<ObjectHeader>();
    Value nameValue;
    Value messageValue;
    if (!lookupDataProperty(obj, g_nameKey, nameValue)) return false;
    if (!lookupDataProperty(obj, g_messageKey, messageValue)) return false;
    // ToString of either would allocate, and 20.5.3.4's ToString is a
    // question for `Error.prototype.toString`, which bronze does not provide.
    // An error whose `name` or `message` was overwritten with a non-string
    // therefore prints as the object it is.
    if (!nameValue.isString() || !messageValue.isString()) return false;
    const std::string name = rtUtf8Chars(nameValue.asObject<StringHeader>());
    const std::string message = rtUtf8Chars(messageValue.asObject<StringHeader>());
    out = message.empty() ? name : name + ": " + message;
    return true;
}

std::string rtUncaughtText(Value thrown) {
    if (std::string text; rtIsErrorInstance(thrown) && rtErrorText(thrown, text)) {
        return "Uncaught " + text;
    }
    // A non-Error is legal and common (`throw "negative"` is what the oracle
    // case does), so it is reported the way console.log would show it rather
    // than being coerced to a string — `Uncaught 7` and `Uncaught '7'` are
    // different programs.
    return "Uncaught " + rtInspect(thrown);
}

std::string rtUncaughtReport(Value thrown) {
    return rtIsErrorInstance(thrown) ? rtInspectErrorWithStack(thrown) : rtUncaughtText(thrown);
}

extern "C" {

// A name lowering's closed ladder could not resolve, RESOLVED AT RUN TIME.
//
// 9.1.1.4 makes the global environment's object record `globalThis`, so a
// property of that object IS a global binding: `globalThis.navigator = {}`
// creates the binding a later free `navigator` reads, and nothing at compile
// time can know whether the program did it. Only when the object has no such
// property is this 6.2.5.5 GetValue step 2's ReferenceError — at the moment of
// use, which is why lowering emits an instruction rather than refusing the
// program.
//
// `soft` is 13.5.3 step 1: bare `typeof x` on a name that resolves nowhere is
// the string "undefined" and never a throw, and it still has to ASK, because
// the answer is "number" once `globalThis.x = 1` has run.
//
// The lookup order is `bronze_global_get`'s, and deliberately the same one:
// what the realm's scripts declared with `let`, `const` and `class`
// (script_scope.h), then the host registry — a host may register after the global object
// was snapshotted — then the object's own properties. Neither is cached: both
// can change under a running program, which is the whole reason the question
// survives to run time.
uint64_t bronze_resolve_name(uint32_t keyIndex, bool soft) {
    if (uint64_t cached = 0; rtCachedGlobalRead(keyIndex, cached)) {
        if (!Value(cached).isHole()) return cached;
        if (soft) return Value::fromUndefined().rawBits();
        return rtThrowReferenceError(rtKeyString(keyIndex) + " is not defined").rawBits();
    }
    const std::string& name = rtKeyString(keyIndex);
    Value scoped = Value::fromUndefined();
    if (bool constant = false; rtScriptScopeRead(name, scoped, constant)) {
        if (constant) rtRememberGlobalValue(keyIndex, scoped);
        return scoped.rawBits();
    }
    if (Value host = Value::fromUndefined(); rtHostGlobalLookup(name, host)) {
        rtRememberGlobalValue(keyIndex, host);
        return host.rawBits();
    }
    if (Value fromGlobalObject = Value::fromUndefined();
        rtGlobalThisOwnLookup(name, fromGlobalObject)) {
        rtRememberGlobalSlot(keyIndex);
        return fromGlobalObject.rawBits();
    }
    const NamedGlobalAnswer named = rtNamedGlobalLookup(name);
    if (named.found) return named.value.rawBits();
    // A miss answers the next read from the cache too: a feature test
    // (`typeof VideoFrame`) runs per call.
    if (named.settled) rtRememberGlobalAbsent(keyIndex);
    if (soft) return Value::fromUndefined().rawBits();
    return rtThrowReferenceError(name + " is not defined").rawBits();
}

// An assignment to an immutable binding from STRICT code. 9.1.1.1.5
// SetMutableBinding step 4: when the binding is immutable and S is true, throw
// a TypeError. Sloppy code reaches no helper at all — the same step returns
// without storing — so this exists only for the mode that observes it.
//
// The message is the one every engine gives for the same step, because a
// program that prints `e.message` is pinning what the language says happened
// and not which engine said it.
uint64_t bronze_immutable_assign(void) {
    return rtThrowTypeError("Assignment to constant variable.").rawBits();
}

// A function prologue found the stack pointer below the thread's
// `stack_limit` (bronze_abi_tls.h). Raises the RangeError; the reserve below
// the limit is what the Error's construction — message, stack trace, the
// property store — and the unwinder's search run on. The message is the one
// every engine gives.
//
// The limit may instead be an ARMED interrupt (tls_block.h): then the real
// limit goes back, the interrupt is serviced (the scheduler may suspend this
// stack or terminate it), and the prologue's check is made again against the
// real limit, whose overflow is still the RangeError. Returning lets the
// prologue run its function.
void bronze_stack_overflow(void) {
#if defined(_MSC_VER)
    // The caller's stack pointer: just above our return address's slot.
    const uintptr_t callerSp = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress()) + sizeof(void*);
#else
    const uintptr_t callerSp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) + 2 * sizeof(void*);
#endif
    if (std::atomic_ref<uint64_t>(rtTls()->stack_limit).load(std::memory_order_acquire) == kInterruptArmed) {
        rtDisarmInterrupt();
        rtServiceInterrupt();
    }
    const uintptr_t limit = rtStackLimit();
    if (limit != 0 && callerSp < limit) rtThrowRangeError("Maximum call stack size exceeded");
}

}  // extern "C"

void rtCheckNativeStack(size_t reserve) {
    const char here = 0;
    const uintptr_t limit = rtStackLimit();
    if (limit != 0 && reinterpret_cast<uintptr_t>(&here) < limit + reserve) {
        rtThrowRangeError("Maximum call stack size exceeded");
    }
}

// A program whose top level threw. Reported on STDERR, which is what node
// does and what keeps an uncaught-throw oracle case pinnable: stdout holds
// exactly what the program printed before it died.
void rtRunModuleEntry(void (*entry)()) {
    Value caught;
    const bool threw = rtTryCatch([&] { rtCallModuleEntry(entry); }, caught);
    if (!threw) return;
    Rooted<Value> thrown{caught};
    const std::string text = rtUncaughtReport(thrown.get());
    std::fflush(stdout);
    std::fprintf(stderr, "%s\n", text.c_str());
    std::fflush(stderr);
    // The run is over as surely as at a normal end: `--harvest-out` writes
    // what it observed, read while the heap its shapes name is still live
    // (ic_harvest.h; the atexit writer reads no heap, so it folds nothing).
    rtIcHarvestWriteAll();
    disableCrashDialogs();
    std::exit(1);
}

}  // namespace bronze::runtime

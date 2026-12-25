#include "wasm/api/internal.h"

#include "runtime/builtin_object.h"
#include "runtime/rt_convert.h"

// WebAssembly.Tag and WebAssembly.Exception.

namespace bronze::wasm::api {

using runtime::rtThrowTypeError;

namespace {

uint64_t constructTag(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Tag")};
    RootedArgs args{argc, argv};
    if (!args[0].isObject()) rtThrowTypeError("WebAssembly.Tag(): Argument 0 must be a tag type");
    Rooted<Value> descriptor{args[0]};
    Rooted<Value> parameters{get(descriptor, "parameters")};
    if (!parameters.get().isObject()) {
        rtThrowTypeError("WebAssembly.Tag(): Argument 0 must be a tag type with 'parameters'");
    }
    Rooted<Value> list{listOf(parameters)};
    const uint32_t count = listLength(list.get());
    if (count > kMaxParams) rtThrowTypeError("WebAssembly.Tag(): Argument 0 contains too many parameters");
    std::vector<ValType> types;
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> string{runtime::rtValueToString(listAt(list.get(), i))};
        ValType type = ValType::Bottom;
        if (!parseValType(utf8(string.get()), type)) {
            rtThrowTypeError("WebAssembly.Tag(): Argument 0 parameter type at index #" + std::to_string(i) +
                             " must be a value type");
        }
        types.push_back(type);
    }
    const Pinned<TagObject> tag = TagObject::create(internSignature(types, {}));
    return wrapNew(tag.get(), ClassId::Tag, prototype).rawBits();
}

TagObject* tagArgument(Value value, const char* where) {
    auto* tag = objectOf<TagObject>(value, ClassId::Tag);
    if (!tag) rtThrowTypeError(std::string(where) + ": Argument 0 must be a WebAssembly tag");
    return tag;
}

// The receiver's exception; TypeError for any other value.
const ExceptionData* exceptionReceiver(uint64_t self, const char* where) {
    const ExceptionData* exception = exceptionOf(Value(self));
    if (!exception) throwBadReceiver(ClassId::Exception, where);
    return exception;
}

uint64_t constructException(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Exception")};
    RootedArgs args{argc, argv};
    const char* where = "WebAssembly.Exception()";
    TagObject* tag = tagArgument(args[0], where);
    if (tag == jsTag()) rtThrowTypeError(std::string(where) + ": Argument 0 must not be WebAssembly.JSTag");
    if (!args[1].isObject()) rtThrowTypeError(std::string(where) + ": Argument 1 must be iterable");
    Rooted<Value> payload{args[1]};
    Rooted<Value> list{listOf(payload)};

    bool traceStack = false;
    if (args[2].isObject()) {
        Rooted<Value> options{args[2]};
        const Value wanted = get(options, "traceStack");
        traceStack = bronze_truthy(wanted.rawBits());
    } else if (!args[2].isUndefined() && !args[2].isNull()) {
        rtThrowTypeError(std::string(where) + ": Argument 2 is not an object");
    }

    const std::vector<ValType>& types = tag->signature().params;
    const auto count = static_cast<uint32_t>(types.size());
    if (listLength(list.get()) != count) {
        rtThrowTypeError(std::string(where) + ": Number of exception values does not match signature length");
    }
    std::vector<Slot> slots(count);
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> value{listAt(list.get(), i)};
        slots[i] = toSlot(value, types[i]);
    }
    // References are read last, since the conversions above run JS code that
    // may move them.
    for (uint32_t i = 0; i < count; ++i) {
        if (types[i] == ValType::ExternRef) slots[i] = Slot::fromBits(listAt(list.get(), i).rawBits());
    }
    Rooted<Value> exception{makeException(tag, slots)};
    if (prototype.get().rawBits() != classPrototype(ClassId::Exception).rawBits()) {
        runtime::rtObjectSetPrototypeOfOrdinary(exception, prototype);
    }
    if (traceStack) {
        Rooted<Value> error{runtime::rtNewErrorValue(runtime::ErrorKind::Error, "")};
        Rooted<Value> stack{get(error, "stack")};
        weakSet(threadState().stackOf, exception, stack);
    }
    return exception.get().rawBits();
}

uint64_t exceptionIs(uint64_t, uint64_t self, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    const ExceptionData* exception = exceptionReceiver(self, "Exception.is()");
    return Value::fromBool(tagArgument(args[0], "WebAssembly.Exception.is()") == exception->tag).rawBits();
}

uint64_t exceptionGetArg(uint64_t, uint64_t self, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> object{Value(self)};
    RootedArgs args{argc, argv};
    exceptionReceiver(self, "Exception.getArg()");
    const char* where = "WebAssembly.Exception.getArg()";
    const TagObject* tag = tagArgument(args[0], where);
    const uint64_t index = toAddress(args[1], false, std::string(where) + ": Index");
    // Read here, since converting the index may have moved the object.
    const ExceptionData* exception = exceptionReceiver(object.get().rawBits(), "Exception.getArg()");
    if (tag != exception->tag) {
        rtThrowTypeError(std::string(where) + ": First argument does not match the exception tag");
    }
    if (index >= exception->payload.size()) {
        runtime::rtThrowRangeError(std::string(where) + ": Index must be convertible to a valid number");
    }
    const auto at = static_cast<size_t>(index);
    return fromSlot(exception->payload[at], tag->signature().params[at]).rawBits();
}

uint64_t exceptionStack(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    exceptionReceiver(self, "Exception.stack");
    return weakGet(threadState().stackOf, Value(self)).rawBits();
}

constexpr Method kExceptionMethods[] = {
    {"is", &exceptionIs, 1},
    {"getArg", &exceptionGetArg, 2},
};
constexpr Attribute kExceptionAttributes[] = {{"stack", &exceptionStack, nullptr}};

}  // namespace

const ClassSpec& tagClass() {
    static constexpr ClassSpec kSpec{"Tag", &constructTag, 1, {}, {}, {}};
    return kSpec;
}

const ClassSpec& exceptionClass() {
    static constexpr ClassSpec kSpec{
        "Exception", &constructException, 1, kExceptionMethods, kExceptionAttributes, {}};
    return kSpec;
}

}  // namespace bronze::wasm::api

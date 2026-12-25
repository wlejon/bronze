#include "wasm/api/internal.h"

#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "wasm/rt/store.h"

#include <algorithm>
#include <iterator>

// The "wasm:js-string" builtins a module compiled with `builtins:
// ["js-string"]` imports, and the check of imported string constants. The two
// that copy to and from a WebAssembly array are not here, since the compiler
// has no array types; a module naming them gets them from its import object.

namespace bronze::wasm::api {

using runtime::rtArena;
using runtime::rtHeap;

namespace {

[[noreturn]] void trap(const char* message) {
    const Value error = makeError(ErrorClass::RuntimeError, message);
    Store::current().noteTrap(error);
    runtime::rtThrow(error);
}

// Argument `i`, a string; a trap when it is not.
const StringHeader* stringArg(const HostCall& call, uint32_t i) {
    const Value value = call.argRef(i);
    if (!value.isString()) trap("illegal cast");
    return value.asString<StringHeader>();
}

uint32_t unsignedArg(const HostCall& call, uint32_t i) { return static_cast<uint32_t>(call.arg(i).i32()); }

void setInt(HostCall& call, int32_t value) { call.setResult(0, Slot::fromI32(value)); }

constexpr bool isLead(uint32_t unit) { return (unit & 0xFC00u) == 0xD800u; }
constexpr bool isTrail(uint32_t unit) { return (unit & 0xFC00u) == 0xDC00u; }

void cast(HostCall& call) {
    stringArg(call, 0);
    call.setResultRef(0, call.argRef(0));
}

void test(HostCall& call) { setInt(call, call.argRef(0).isString() ? 1 : 0); }

void fromCharCode(HostCall& call) {
    const auto unit = static_cast<uint16_t>(unsignedArg(call, 0));
    call.setResultRef(0, runtime::rtStringFromUnits(&unit, 1));
}

void fromCodePoint(HostCall& call) {
    const uint32_t point = unsignedArg(call, 0);
    if (point > 0x10FFFF) trap("Invalid code point");
    uint16_t units[2] = {static_cast<uint16_t>(point), 0};
    size_t count = 1;
    if (point > 0xFFFF) {
        units[0] = static_cast<uint16_t>(0xD800u + ((point - 0x10000u) >> 10));
        units[1] = static_cast<uint16_t>(0xDC00u + ((point - 0x10000u) & 0x3FFu));
        count = 2;
    }
    call.setResultRef(0, runtime::rtStringFromUnits(units, count));
}

void charCodeAt(HostCall& call) {
    const StringHeader* string = stringArg(call, 0);
    const uint32_t index = unsignedArg(call, 1);
    if (index >= string->getLength()) trap("string offset out of bounds");
    setInt(call, string->charCodeAt(index));
}

void codePointAt(HostCall& call) {
    const StringHeader* string = stringArg(call, 0);
    const uint32_t index = unsignedArg(call, 1);
    const uint32_t length = string->getLength();
    if (index >= length) trap("string offset out of bounds");
    uint32_t point = string->charCodeAt(index);
    if (isLead(point) && index + 1 < length) {
        const uint32_t next = string->charCodeAt(index + 1);
        if (isTrail(next)) point = 0x10000u + ((point - 0xD800u) << 10) + (next - 0xDC00u);
    }
    setInt(call, static_cast<int32_t>(point));
}

void stringLength(HostCall& call) { setInt(call, static_cast<int32_t>(stringArg(call, 0)->getLength())); }

void concat(HostCall& call) {
    stringArg(call, 0);
    stringArg(call, 1);
    Rooted<Value> first{call.argRef(0)};
    Rooted<Value> second{call.argRef(1)};
    call.setResultRef(0, StringHeader::concat(rtHeap(), first, second));
}

void substring(HostCall& call) {
    const uint32_t length = stringArg(call, 0)->getLength();
    const uint32_t start = unsignedArg(call, 1);
    const uint32_t end = std::min(unsignedArg(call, 2), length);
    const bool empty = start >= length || start >= end;
    const Rooted<Value> string{call.argRef(0)};
    call.setResultRef(0, Value::fromString(StringHeader::slice(rtHeap(), rtArena(), string, empty ? 0 : start,
                                                               empty ? 0 : end)));
}

void equals(HostCall& call) {
    const Value first = call.argRef(0);
    const Value second = call.argRef(1);
    if (!first.isNull()) stringArg(call, 0);
    if (!second.isNull()) stringArg(call, 1);
    const bool same = first.isNull() || second.isNull()
                          ? first.isNull() && second.isNull()
                          : first.asString<StringHeader>()->equals(*second.asString<StringHeader>());
    setInt(call, same ? 1 : 0);
}

void compare(HostCall& call) {
    const StringHeader* first = stringArg(call, 0);
    const StringHeader* second = stringArg(call, 1);
    setInt(call, first->lessThan(*second) ? -1 : second->lessThan(*first) ? 1 : 0);
}

struct Builtin {
    std::string_view name;
    HostCallback callback;
    // Parameters, then the result: 'r' an externref, 'i' an i32.
    std::string_view params;
    char result;
};
constexpr Builtin kBuiltins[] = {
    {"cast", &cast, "r", 'r'},
    {"test", &test, "r", 'i'},
    {"fromCharCode", &fromCharCode, "i", 'r'},
    {"fromCodePoint", &fromCodePoint, "i", 'r'},
    {"charCodeAt", &charCodeAt, "ri", 'i'},
    {"codePointAt", &codePointAt, "ri", 'i'},
    {"length", &stringLength, "r", 'i'},
    {"concat", &concat, "rr", 'r'},
    {"substring", &substring, "rii", 'r'},
    {"equals", &equals, "rr", 'i'},
    {"compare", &compare, "rr", 'i'},
};

const Builtin* find(std::string_view name) {
    const auto* found =
        std::find_if(std::begin(kBuiltins), std::end(kBuiltins), [&](const Builtin& b) { return b.name == name; });
    return found == std::end(kBuiltins) ? nullptr : found;
}

constexpr ValType typeOf(char letter) { return letter == 'r' ? ValType::ExternRef : ValType::I32; }

const Signature* signatureOfBuiltin(const Builtin& builtin) {
    std::vector<ValType> params;
    for (const char letter : builtin.params) params.push_back(typeOf(letter));
    const ValType result = typeOf(builtin.result);
    return internSignature(params, {&result, 1});
}

}  // namespace

bool isJsStringBuiltin(std::string_view name) { return find(name) != nullptr; }

bool builtinImportFits(const wasm::Module& module, const Import& import) {
    if (import.kind == ExternKind::Global) {
        const wasm::Global& global = module.globals[import.index];
        return global.type == ValType::ExternRef && !global.isMutable;
    }
    const Builtin* builtin = find(module.text(import.name));
    return builtin && signatureOf(module, module.functions[import.index].type) == signatureOfBuiltin(*builtin);
}

Pinned<HostFunction> jsStringBuiltin(std::string_view name) {
    const Builtin* builtin = find(name);
    return HostFunction::create(signatureOfBuiltin(*builtin), builtin->callback, Value::fromUndefined());
}

}  // namespace bronze::wasm::api

#include "wasm/api/internal.h"

#include "runtime/array.h"
#include "runtime/bigint.h"
#include "runtime/rt_convert.h"
#include "runtime/string.h"
#include "wasm/rt/cells.h"

#include <cmath>

// Conversions between JS and WebAssembly values, and of the numbers and lists
// the API's arguments are made of.

namespace bronze::wasm::api {

using runtime::rtThrowRangeError;
using runtime::rtThrowTypeError;
using runtime::rtToNumber;

namespace {

int32_t toInt32(double number) {
    if (number >= -2147483648.0 && number <= 2147483647.0) return static_cast<int32_t>(number);
    if (!std::isfinite(number)) return 0;
    double wrapped = std::fmod(std::trunc(number), 4294967296.0);
    if (wrapped < 0) wrapped += 4294967296.0;
    return static_cast<int32_t>(static_cast<uint32_t>(wrapped));
}

}  // namespace

bool toReference(Value value, ValType type, Slot& out) {
    switch (familyOf(type)) {
        case RefFamily::Func: {
            const Func* func = functionOf(value);
            if (!func && !value.isNull()) return false;
            out = Slot::fromBits(reinterpret_cast<uintptr_t>(func));
            return funcTest(func, typeBits(type)) != 0;
        }
        case RefFamily::Extern: out = Slot::fromBits(value.rawBits()); break;
        case RefFamily::Any: out = Slot::fromBits(internalize(value.rawBits())); break;
        default: return false;
    }
    return refTest(out.lo, typeBits(type)) != 0;
}

Slot toSlot(Rooted<Value>& value, ValType type) {
    switch (type) {
        case ValType::I32: return Slot::fromI32(toInt32(rtToNumber(value.get())));
        case ValType::I64: {
            uint64_t bits = 0;
            runtime::rtBigIntToRawBits64(value.get(), bits);
            return Slot::fromI64(static_cast<int64_t>(bits));
        }
        case ValType::F32: return Slot::fromF32(static_cast<float>(rtToNumber(value.get())));
        case ValType::F64: return Slot::fromF64(rtToNumber(value.get()));
        case ValType::ExternRef: return Slot::fromBits(value.get().rawBits());
        default: break;
    }
    Slot slot;
    if (toReference(value.get(), type, slot)) return slot;
    if (type == ValType::FuncRef) {
        rtThrowTypeError("WebAssembly objects are opaque: a funcref is null or an exported function");
    }
    rtThrowTypeError("type incompatibility when transforming from/to JS");
}

Value fromSlot(const Slot& slot, ValType type) {
    switch (type) {
        case ValType::I32: return Value::fromDouble(slot.i32());
        case ValType::I64: return runtime::rtMakeBigIntFromInt64(slot.i64());
        case ValType::F32: return Value::fromDouble(static_cast<double>(slot.f32()));
        case ValType::F64: return Value::fromDouble(slot.f64());
        default: break;
    }
    switch (familyOf(type)) {
        case RefFamily::Func: {
            const auto* func = reinterpret_cast<const Func*>(static_cast<uintptr_t>(slot.lo));
            return func ? functionObject(func) : Value::fromNull();
        }
        case RefFamily::Extern: return Value(slot.lo);
        case RefFamily::Any: return Value(externalize(slot.lo));
        default: break;
    }
    rtThrowTypeError("type incompatibility when transforming from/to JS");
}

Slot defaultSlot(ValType type) {
    if (type == ValType::ExternRef) return Slot::fromBits(Value::fromUndefined().rawBits());
    return isRefType(type) ? Slot::fromBits(nullRefBits(type)) : Slot{};
}

bool parseValType(std::string_view text, ValType& type) {
    static constexpr struct {
        std::string_view text;
        ValType type;
    } kNames[] = {
        {"i32", ValType::I32},   {"i64", ValType::I64},         {"f32", ValType::F32},
        {"f64", ValType::F64},   {"v128", ValType::V128},       {"externref", ValType::ExternRef},
        {"anyfunc", ValType::FuncRef}, {"funcref", ValType::FuncRef}, {"exnref", ValType::ExnRef},
        {"anyref", ValType::AnyRef},   {"eqref", ValType::EqRef},     {"i31ref", ValType::I31Ref},
        {"structref", ValType::StructRef}, {"arrayref", ValType::ArrayRef},
    };
    for (const auto& name : kNames) {
        if (name.text == text) {
            type = name.type;
            return true;
        }
    }
    return false;
}

uint64_t toAddress(Value value, bool is64, const std::string& what) {
    if (is64) {
        runtime::BigNum number;
        runtime::rtToBigInt(value, number);
        uint64_t magnitude = 0;
        if (number.isNegative() || !number.magnitudeToUint64(magnitude)) {
            rtThrowTypeError(what + " must be in the range of an unsigned 64-bit integer");
        }
        return magnitude;
    }
    const double number = rtToNumber(value);
    if (!std::isfinite(number)) rtThrowTypeError(what + " must be convertible to a valid number");
    const double whole = std::trunc(number);
    if (whole < 0) rtThrowTypeError(what + " must be non-negative");
    if (whole > 4294967295.0) rtThrowTypeError(what + " must be in the unsigned long range");
    return static_cast<uint64_t>(whole);
}

Value fromAddress(uint64_t value, bool is64) {
    if (is64) return runtime::rtBigIntFromRawBits64(value, /*isSigned=*/false);
    return Value::fromDouble(static_cast<double>(value));
}

Limits readLimits(Rooted<Value>& descriptor, const std::string& where) {
    Limits limits;
    // In the order of their names, as WebIDL reads a dictionary.
    Rooted<Value> address{get(descriptor, "address")};
    if (!address.get().isUndefined()) {
        Rooted<Value> string{runtime::rtValueToString(address.get())};
        const std::string text = utf8(string.get());
        if (text != "i32" && text != "i64") {
            rtThrowTypeError(where + ": Property 'address' must be 'i32' or 'i64'");
        }
        limits.is64 = text == "i64";
    }
    Rooted<Value> initial{get(descriptor, "initial")};
    Rooted<Value> maximum{get(descriptor, "maximum")};
    // What type() calls it.
    if (initial.get().isUndefined()) initial.set(get(descriptor, "minimum"));
    if (initial.get().isUndefined()) rtThrowTypeError(where + ": Property 'initial' is required");
    limits.min = toAddress(initial.get(), limits.is64, where + ": Property 'initial': value");
    if (!maximum.get().isUndefined()) {
        limits.hasMax = true;
        limits.max = toAddress(maximum.get(), limits.is64, where + ": Property 'maximum': value");
        if (limits.max < limits.min) {
            rtThrowRangeError(where + ": Property 'maximum': value " + std::to_string(limits.max) +
                              " is below the lower bound " + std::to_string(limits.min));
        }
    }
    return limits;
}

std::string utf8(Value string) { return runtime::rtUtf8Chars(string.asString<StringHeader>()); }

Value listOf(Rooted<Value>& iterable) {
    Rooted<Value> list{Value(bronze_create_array(0))};
    Rooted<Value> record{Value(bronze_iter_open(iterable.get().rawBits()))};
    runtime::rtCloseIteratorOnThrow(record, [&] {
        while (bronze_iter_step(record.get().rawBits())) {
            Rooted<Value> item{Value(bronze_iter_value(record.get().rawBits()))};
            bronze_array_append(list.get().rawBits(), item.get().rawBits());
        }
    });
    return list.get();
}

uint32_t listLength(Value list) { return list.asObject<ArrayHeader>()->length; }

Value listAt(Value list, uint32_t index) { return list.asObject<ArrayHeader>()->getElem(index); }

}  // namespace bronze::wasm::api

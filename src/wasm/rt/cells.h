#pragma once

#include "runtime/value.h"
#include "wasm/rt/abi.h"
#include "wasm/type_registry.h"

#include <cstdint>

// Structs and arrays in the JS heap, laid out as type_registry.h says, and what
// compiled code calls for them. A reference is the raw bits of its value, which
// go stale at the next allocation. Array indices and lengths are unsigned.
//
// The names in quotes are those of runtimeHelpers() (helpers.h).

namespace bronze::wasm {

// "newStruct", "newArray": numbers zero and references null. A length no array
// can have traps.
uint64_t newStruct(uint32_t typeId);
uint64_t newArray(uint32_t typeId, uint32_t length);
// "newArrayData", "newArrayElem": from a segment of the instance.
uint64_t newArrayData(InstanceData* instance, uint32_t typeId, uint32_t segment, uint32_t from, uint32_t count);
uint64_t newArrayElem(InstanceData* instance, uint32_t typeId, uint32_t segment, uint32_t from, uint32_t count);

// "storeRef", "storeFunc": a reference into the cell at a byte offset.
void storeRef(uint64_t cell, uint64_t offset, uint64_t value);
void storeFunc(uint64_t cell, uint64_t offset, const Func* func);

// "arrayFill", "arrayCopy", "arrayInitData", "arrayInitElem". They trap on a
// null array and on a range out of bounds before writing anything. arrayFill's
// value is a number's bits, a v128's halves or a reference's bits.
void arrayFill(uint64_t array, uint32_t at, uint64_t low, uint64_t high, uint32_t count);
void arrayCopy(uint64_t target, uint32_t to, uint64_t source, uint32_t from, uint32_t count);
void arrayInitData(InstanceData* instance, uint64_t array, uint32_t at, uint32_t segment, uint32_t from,
                   uint32_t count);
void arrayInitElem(InstanceData* instance, uint64_t array, uint32_t at, uint32_t segment, uint32_t from,
                   uint32_t count);

// "refTest", "funcTest": whether a reference is of the type, whose ValType is
// `target`. "typeTest": whether one declared type is a subtype of another.
uint32_t refTest(uint64_t reference, uint32_t target);
uint32_t funcTest(const Func* func, uint32_t target);
uint32_t typeTest(uint32_t sub, uint32_t super);

// "externalize": an any reference as the JS value for it. That is the value
// itself, except for a struct or array, which gets an opaque frozen object, the
// same one as long as JS code can tell. "internalize" is the way back.
uint64_t externalize(uint64_t reference);
uint64_t internalize(uint64_t value);

// Whether the value is a struct or array.
bool isCell(Value value);
uint32_t cellType(Value cell);
// The value of an i31, as every reference to it has it.
Value i31Value(int32_t number);
// Whether the value is an i31, and which.
bool isI31(Value value, int32_t& number);

// Writes `value`, as compiled code holds one of the field's type, into a struct
// allocated by newStruct.
void setField(Value cell, uint32_t field, const Slot& value);

}  // namespace bronze::wasm

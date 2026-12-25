#pragma once

#include "wasm/types.h"

#include <cstdint>
#include <span>
#include <vector>

// The process's declared types: functions, structs and arrays.
//
// Types are equal by the structure of the recursion group that declares them.
// A group is interned as a whole, its members get consecutive ids, and the same
// group in any module gets the same ids. A type lives as long as the process.
// Everything here may be called on any thread.

namespace bronze::wasm {

struct Module;

struct FieldType {
    // What reading the field gives: i32 for a packed one.
    ValType type = ValType::I32;
    // 1 or 2 for an i8 or i16 field, else 0.
    uint8_t packedBytes = 0;
    bool isMutable = false;

    friend bool operator==(const FieldType&, const FieldType&) = default;
};

// A type as a group declares it. A reference to another member of the group,
// `super` included, is a relativeRef; to any other declared type, a refTo.
struct TypeDefinition {
    TypeKind kind = TypeKind::Func;
    bool isFinal = true;
    ValType super = ValType::Bottom;  // Bottom for none
    std::vector<ValType> params;      // Func
    std::vector<ValType> results;
    std::vector<FieldType> fields;  // Struct; an Array has one
};

constexpr ValType relativeRef(uint32_t member, bool nullable) {
    return static_cast<ValType>(0x04u | (nullable ? 0 : kNonNullBit) | (member << kTypeIdShift));
}

// A struct or array is a cell of the JS heap. After its header come the type's
// id and, for an array, the length, each 32 bits, then the fields or elements.
//
// The collector reads every word of a `traced` cell as a JS value, so in one a
// field takes whole words: a reference its value's bits, a function reference
// the `const Func*` and then the JS value that keeps the function's owner
// alive, a number 32 bits to a word. A cell that is not traced holds its
// numbers in their natural size, 64-bit ones as they are.
inline constexpr uint32_t kCellTypeOffset = 8;
inline constexpr uint32_t kCellLengthOffset = 12;
inline constexpr uint32_t kCellDataOffset = 16;

struct TypeInfo {
    uint32_t id = 0;
    TypeKind kind = TypeKind::Func;
    bool isFinal = true;
    bool traced = false;
    uint32_t super = kNoIndex;
    // The types this one is a subtype of, outermost first, itself last.
    std::vector<uint32_t> ancestors;
    std::vector<ValType> params;
    std::vector<ValType> results;
    std::vector<FieldType> fields;
    // Struct: each field's byte offset from the cell's start, and the cell's
    // size without its header.
    std::vector<uint32_t> offsets;
    uint32_t cellBytes = 0;
    // Array: bytes from one element to the next.
    uint32_t stride = 0;
};

// How many bytes a field takes in a cell.
uint32_t storageBytes(const FieldType& field, bool traced);

// The id of the group's first member, or kNoIndex when the process has as many
// types as it can. A member's `super` is declared before it.
uint32_t internTypes(std::span<const TypeDefinition> group);
// The id of a function type alone in its group, final and without a supertype:
// what a signature written without a type index means.
uint32_t plainFunctionType(std::span<const ValType> params, std::span<const ValType> results);

const TypeInfo& typeInfo(uint32_t id);

bool isSubtypeId(uint32_t sub, uint32_t super);
// Bottom is a subtype of everything.
bool isSubtype(ValType sub, ValType super);

// While one lives, valTypeName on this thread names declared types by their
// index in the module.
class TypeNaming {
public:
    explicit TypeNaming(const Module& source);
    ~TypeNaming();
    TypeNaming(const TypeNaming&) = delete;
    TypeNaming& operator=(const TypeNaming&) = delete;

private:
    const Module* previous_;
};

}  // namespace bronze::wasm

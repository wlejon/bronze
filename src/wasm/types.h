#pragma once

#include <cstdint>

// The value, limit and range types a WebAssembly module is described with.

namespace bronze::wasm {

// The low byte is the kind: for a number, a vector or a nullable reference to
// an abstract heap type, the binary format's own type byte. Bit 8 marks a
// reference that is never null. A reference to a declared type has one of the
// three kinds below 0x04 and the type's id (type_registry.h) from bit 9 up, so
// two types of any modules are the same exactly when their ValTypes are equal.
// Such a type is not among the enumerators; make and take it apart with the
// functions below.
//
// `Bottom` is the type of an operand popped from the polymorphic stack of
// unreachable code; it never appears in a decoded module or function body.
enum class ValType : uint32_t {
    Bottom = 0x00,
    I32 = 0x7F,
    I64 = 0x7E,
    F32 = 0x7D,
    F64 = 0x7C,
    V128 = 0x7B,
    NoExnRef = 0x74,
    NoFuncRef = 0x73,
    NoExternRef = 0x72,
    NullRef = 0x71,
    FuncRef = 0x70,
    ExternRef = 0x6F,
    AnyRef = 0x6E,
    EqRef = 0x6D,
    I31Ref = 0x6C,
    StructRef = 0x6B,
    ArrayRef = 0x6A,
    ExnRef = 0x69,
};

inline constexpr uint32_t kNonNullBit = 0x100;
// What is known of a Bottom once an instruction has taken it as a reference: a
// subtype of every reference type and of nothing else. Like Bottom, it is only
// ever on the operand stack of unreachable code.
inline constexpr ValType kBottomRef = static_cast<ValType>(kNonNullBit);
inline constexpr uint32_t kTypeIdShift = 9;
inline constexpr uint32_t kMaxTypeIds = 1u << (32 - kTypeIdShift);

// What a declared type is, and the kind of a reference to it.
enum class TypeKind : uint8_t { Func = 0x01, Struct = 0x02, Array = 0x03 };

constexpr uint32_t typeBits(ValType t) { return static_cast<uint32_t>(t); }
constexpr uint32_t kindOf(ValType t) { return typeBits(t) & 0xFFu; }
constexpr bool isNonNull(ValType t) { return (typeBits(t) & kNonNullBit) != 0; }
constexpr ValType asNonNull(ValType t) {
    return t == ValType::Bottom ? t : static_cast<ValType>(typeBits(t) | kNonNullBit);
}
constexpr ValType asNullable(ValType t) { return static_cast<ValType>(typeBits(t) & ~kNonNullBit); }

constexpr bool isDeclaredRef(ValType t) { return kindOf(t) >= 0x01 && kindOf(t) <= 0x03; }
constexpr uint32_t typeIdOf(ValType t) { return typeBits(t) >> kTypeIdShift; }
constexpr ValType refTo(TypeKind kind, uint32_t id, bool nullable) {
    return static_cast<ValType>(static_cast<uint32_t>(kind) | (nullable ? 0 : kNonNullBit) | (id << kTypeIdShift));
}

// The four hierarchies of references. Every type of one has the same null and
// the same representation.
enum class RefFamily : uint8_t { None, Func, Extern, Any, Exn };

constexpr RefFamily familyOf(ValType t) {
    switch (kindOf(t)) {
        case 0x01:
        case 0x70:
        case 0x73: return RefFamily::Func;
        case 0x6F:
        case 0x72: return RefFamily::Extern;
        case 0x69:
        case 0x74: return RefFamily::Exn;
        case 0x02:
        case 0x03:
        case 0x6A:
        case 0x6B:
        case 0x6C:
        case 0x6D:
        case 0x6E:
        case 0x71: return RefFamily::Any;
        default: return RefFamily::None;
    }
}

constexpr bool isRefType(ValType t) { return familyOf(t) != RefFamily::None; }
constexpr bool isFuncFamily(ValType t) { return familyOf(t) == RefFamily::Func; }
constexpr bool isExternFamily(ValType t) { return familyOf(t) == RefFamily::Extern; }

// The text-format name: "i32", "funcref", "(ref null 3)"; "<bot>" for Bottom. A
// declared type is named by its index in the module that a TypeNaming
// (type_registry.h) of the thread gives, and by its id without one. The text of
// a reference that is not an enumerator lasts for the thread's next few calls.
const char* valTypeName(ValType t);

inline constexpr uint32_t kNoIndex = 0xFFFFFFFFu;

// Implementation limits. The first group is the WebAssembly JS API's own list;
// the second bounds what one function can make the validator hold.
inline constexpr uint32_t kMaxModuleSize = 1u << 30;
inline constexpr uint32_t kMaxTypes = 1'000'000;
inline constexpr uint32_t kMaxFunctions = 1'000'000;
inline constexpr uint32_t kMaxImports = 1'000'000;
inline constexpr uint32_t kMaxExports = 1'000'000;
inline constexpr uint32_t kMaxGlobals = 1'000'000;
inline constexpr uint32_t kMaxTags = 1'000'000;
inline constexpr uint32_t kMaxTables = 100'000;
inline constexpr uint32_t kMaxMemories = 100'000;
inline constexpr uint32_t kMaxDataSegments = 100'000;
inline constexpr uint32_t kMaxElementSegments = 10'000'000;
inline constexpr uint32_t kMaxElementEntries = 10'000'000;
inline constexpr uint32_t kMaxFunctionSize = 7'654'321;
inline constexpr uint32_t kMaxLocals = 50'000;
inline constexpr uint32_t kMaxParams = 1'000;
inline constexpr uint32_t kMaxResults = 1'000;
inline constexpr uint32_t kMaxFields = 10'000;
inline constexpr uint32_t kMaxFixedArray = 10'000;
inline constexpr uint32_t kMaxSubtypingDepth = 63;
inline constexpr uint64_t kMaxMemory32Pages = 65'536;
inline constexpr uint64_t kMaxMemory64Pages = uint64_t{1} << 48;

inline constexpr uint32_t kMaxControlDepth = 100'000;
inline constexpr uint32_t kMaxOperandStack = 1'000'000;

// Bytes of the module, by absolute offset.
struct ByteRange {
    uint32_t offset = 0;
    uint32_t size = 0;
};

// Of a memory (in 64 KiB pages) or a table (in elements).
struct Limits {
    uint64_t min = 0;
    uint64_t max = 0;  // meaningful only with hasMax
    bool hasMax = false;
    bool shared = false;
    // Whether addresses, sizes and deltas are i64 (memory64, table64).
    bool is64 = false;

    ValType addressType() const { return is64 ? ValType::I64 : ValType::I32; }
};

}  // namespace bronze::wasm

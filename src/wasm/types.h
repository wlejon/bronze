#pragma once

#include <cstdint>

// The value, limit and range types a WebAssembly module is described with.

namespace bronze::wasm {

// Enumerators are the binary format's own type bytes. `Bottom` is the type of
// an operand popped from the polymorphic stack of unreachable code; it never
// appears in a decoded module or function body.
enum class ValType : uint8_t {
    Bottom = 0x00,
    I32 = 0x7F,
    I64 = 0x7E,
    F32 = 0x7D,
    F64 = 0x7C,
    V128 = 0x7B,
    FuncRef = 0x70,
    ExternRef = 0x6F,
    ExnRef = 0x69,
};

constexpr bool isRefType(ValType t) {
    return t == ValType::FuncRef || t == ValType::ExternRef || t == ValType::ExnRef;
}

// The text-format name: "i32", "funcref"; "<bot>" for Bottom.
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

#pragma once

#include "wasm/types.h"

#include <array>
#include <cstdint>

namespace bronze::wasm {

// Every instruction, numbered as opcodes.inc describes. Op::SelectTyped is a
// binary encoding only: a decoded body has Op::Select for both.
enum class Op : uint16_t {
#define X(id, code, text, sig, imm, arg) id = code,
#include "wasm/opcodes.inc"
#undef X
};

inline constexpr uint32_t kOpTableSize = 0x600;

enum class Imm : uint8_t {
    None,
    Special,
    Memory,        // alignment and offset; `arg` is log2 of the access size
    AtomicMemory,  // the same, and the alignment is exactly natural
    MemoryLane,    // Memory's, then a lane index below 16 >> arg
    Lane,          // a lane index below `arg`
    Bytes16,       // v128.const's value or i8x16.shuffle's lanes
};

// Stands in OpInfo::params for the memory's address type (i32, or i64 for a
// 64-bit memory).
inline constexpr ValType kAddressOperand = static_cast<ValType>(0xFF);

// What an instruction's opcode alone says of it. For Imm::Special the operand
// and result fields are empty.
struct OpInfo {
    const char* name = nullptr;  // null for a code that is no instruction
    ValType params[3] = {ValType::Bottom, ValType::Bottom, ValType::Bottom};
    ValType result = ValType::Bottom;  // Bottom for none
    uint8_t paramCount = 0;
    Imm imm = Imm::None;
    uint8_t arg = 0;

    bool accessesMemory() const {
        return imm == Imm::Memory || imm == Imm::AtomicMemory || imm == Imm::MemoryLane;
    }
    // Of a memory access: how many bytes it reads or writes.
    uint32_t accessBytes() const { return 1u << arg; }
};

extern const std::array<OpInfo, kOpTableSize> kOpTable;

inline const OpInfo& opInfo(Op op) { return kOpTable[static_cast<uint16_t>(op)]; }
inline const char* opName(Op op) { return opInfo(op).name; }

}  // namespace bronze::wasm

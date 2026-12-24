#include "wasm/opcodes.h"

namespace bronze::wasm {

namespace {

constexpr ValType letterType(char c) {
    switch (c) {
        case 'i': return ValType::I32;
        case 'l': return ValType::I64;
        case 'f': return ValType::F32;
        case 'd': return ValType::F64;
        case 'v': return ValType::V128;
        case 'a': return kAddressOperand;
        default: return ValType::Bottom;
    }
}

constexpr OpInfo makeOpInfo(const char* name, const char* sig, Imm imm, uint8_t arg) {
    OpInfo info;
    info.name = name;
    info.imm = imm;
    info.arg = arg;
    const char* p = sig;
    while (*p != '\0' && *p != ':') {
        info.params[info.paramCount] = letterType(*p);
        ++info.paramCount;
        ++p;
    }
    if (*p == ':' && p[1] != '\0') info.result = letterType(p[1]);
    return info;
}

constexpr std::array<OpInfo, kOpTableSize> buildOpTable() {
    std::array<OpInfo, kOpTableSize> table{};
#define X(id, code, text, sig, imm, arg) table[code] = makeOpInfo(text, sig, Imm::imm, arg);
#include "wasm/opcodes.inc"
#undef X
    return table;
}

}  // namespace

constinit const std::array<OpInfo, kOpTableSize> kOpTable = buildOpTable();

const char* valTypeName(ValType t) {
    switch (t) {
        case ValType::I32: return "i32";
        case ValType::I64: return "i64";
        case ValType::F32: return "f32";
        case ValType::F64: return "f64";
        case ValType::V128: return "v128";
        case ValType::FuncRef: return "funcref";
        case ValType::ExternRef: return "externref";
        case ValType::ExnRef: return "exnref";
        case ValType::Bottom: break;
    }
    return "<bot>";
}

}  // namespace bronze::wasm

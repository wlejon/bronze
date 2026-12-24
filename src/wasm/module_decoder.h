#pragma once

#include "wasm/module.h"
#include "wasm/reader.h"

#include <cstdint>
#include <string>
#include <vector>

namespace bronze::wasm {

// Fills a Module from its bytes, checking everything outside the function
// bodies. Used once.
class ModuleDecoder {
public:
    // `out.bytes` is the module.
    ModuleDecoder(Module& out, CompileError& error);

    bool run();

private:
    bool checkHeader();
    bool checkOrder(uint8_t id, uint32_t at);
    void decodeSection(uint8_t id);
    // Fails for what a missing section leaves inconsistent.
    void finish();

    void customSection();
    void typeSection();
    void importSection();
    void functionSection();
    void tableSection();
    void memorySection();
    void tagSection();
    void exportSection();
    void startSection();
    void codeSection();
    void assignCanonicalTypes();

    // module_segments.cpp
    void globalSection();
    void elementSection();
    void dataCountSection();
    void dataSection();
    bool constExpr(ValType expected, ConstExpr& out);
    bool constInstr(Op op, Instr& in);
    void elementSegment();
    void dataSegment();

    // A vector's length, at most `limit`, and at most the bytes left, since
    // every element takes one: what the length reserves is bounded by the
    // input.
    uint32_t count(const char* what, uint32_t limit);
    // Fails when `size` with `added` more passes `limit`.
    bool room(size_t size, uint32_t limit, const char* what);
    // An index below `size`, naming what it indexes.
    bool index(uint32_t& out, size_t size, const char* what);
    bool funcTypeIndex(uint32_t& out);
    bool tagType(uint32_t& out);
    bool tableType(Table& out);
    bool memoryType(Memory& out);
    bool globalType(Global& out);
    bool limits(Limits& out, bool isMemory);

    Module& m_;
    Reader r_;
    uint32_t lastOrder_ = 0;
    bool sawCode_ = false;
    ByteRange nameSection_;
    std::vector<ValType> constStack_;
};

// Reads a name section's payload into `out.names`, as far as it is well formed.
void decodeNames(Module& out, ByteRange payload);

}  // namespace bronze::wasm

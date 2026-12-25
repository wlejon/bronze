#pragma once

#include "abi/bronze_abi.h"
#include "wasm/compile/compile.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// What a stack trace says of compiled WebAssembly: a module's functions among
// the runtime's code ranges for as long as this lives. A frame's file is
//   wasm://wasm/<hash of the module's bytes>:wasm-function[<index>]
// (with the module's name before the hash, if it has one), its line the byte
// offset in the module of the call or trap it is at, and its name the one the
// name section gives, after the module's: "module.function".

namespace bronze::wasm {

class CodeFrames {
public:
    CodeFrames(const CompiledModule& compiled,
               const std::vector<std::unique_ptr<brass::codegen::JitExecutionEngine>>& engines);
    ~CodeFrames();
    CodeFrames(const CodeFrames&) = delete;
    CodeFrames& operator=(const CodeFrames&) = delete;

private:
    // The strings and position tables, which the descriptors point into.
    std::string text_;
    std::vector<uint8_t> positions_;
    std::vector<bronze_fn_desc> descs_;
    std::vector<bronze_code_range> ranges_;
};

}  // namespace bronze::wasm

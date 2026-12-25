#pragma once

#include "wasm/text/sexpr.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The WebAssembly text format: `.wat` to the binary format and back.
//
// The writer covers the whole 3.0 grammar, with threads: what a text says is
// encoded whether or not the decoder (module.h) takes it, and only what makes a
// text malformed is an error here. A name section keeps the identifiers.

namespace bronze::wasm::wat {

// One module, `(module ...)` or its fields alone. Throws a TextError.
std::vector<uint8_t> assemble(std::string_view source);
// The same of a `(module $id? field...)` list, or of a source's root: the fields
// start at `first`.
std::vector<uint8_t> assembleModule(const Node& list, size_t first);

// The text of a binary module, one instruction a line. The module is decoded
// first, so an invalid one throws a std::runtime_error saying what is wrong.
std::string disassemble(std::vector<uint8_t> bytes);

}  // namespace bronze::wasm::wat

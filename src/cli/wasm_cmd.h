#pragma once

#include <optional>

namespace bronze::cli {

// The commands on WebAssembly files: `wat2wasm`, `wasm2wat`, `wast`, and `run`
// of a program built for WASI. The exit code, or nothing when the command line
// is none of these and runDriver should have it.
std::optional<int> runWasmCommand(int argc, char** argv);

}  // namespace bronze::cli

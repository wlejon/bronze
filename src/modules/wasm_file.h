#pragma once

#include <filesystem>
#include <string>

#include "support/diagnostics.h"
#include "support/source.h"

// `import { f } from "./file.wasm"`: a WebAssembly module as a module of the
// graph. The file becomes the JavaScript that instantiates it where the module
// is evaluated: its imports are imports of the modules they name, resolved from
// the file, and its exports are exports.
//
// An exported global is exported as the value it has once the module has been
// instantiated. The engine supplies `wasm:js-string` and the string constants
// of `wasm:js/string-constants`.
namespace bronze::modules {

bool isWasmFile(const std::filesystem::path& path);

// `bytes` becomes the JavaScript in `source`. False on a diagnosed error: the
// file is not a valid module. An export whose name is no identifier, which no
// import could name, is left out with a warning.
bool wasmFileSource(const std::string& bytes, const std::string& displayName, Span importSpan,
                    DiagnosticSink& diags, std::string& source);

}  // namespace bronze::modules

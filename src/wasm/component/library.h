#pragma once

#include <span>
#include <string_view>

// The JavaScript of the component model (index.js beside this) and of WASI
// preview 2 (wasi/), as text in the executable.

namespace bronze::wasm::component {

struct LibraryFile {
    std::string_view name;  // from the library's folder, with '/'
    std::string_view text;
};

std::span<const LibraryFile> libraryFiles();

}  // namespace bronze::wasm::component

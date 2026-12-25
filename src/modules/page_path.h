#pragma once

#include <filesystem>
#include <string>

namespace bronze::modules {

// What to say of an import of `/lib/x.js`, which a page means from the folder
// it is served from: the file, when a folder above the importer has it, with
// the two ways to name it here. A clause for the end of the error.
std::string servedPathHint(const std::string& specifier, const std::filesystem::path& importer);

}  // namespace bronze::modules

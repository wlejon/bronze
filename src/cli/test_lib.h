#pragma once

#include <string>
#include <vector>

#include "modules/modules.h"

// The JavaScript `bronze test` gives a test file for `node:test`, `node:assert`
// and `node:assert/strict`.
namespace bronze::cli {

// Both talk to the host object test_worker.cpp makes, `kTestHostGlobal`.
extern const char* const kTestHostGlobal;
std::string nodeTestSource();
std::string nodeAssertSource();
std::string nodeAssertStrictSource();

// Writes the sources to the system's temporary folder, in one named by their
// content, and maps the specifiers there. `folder` receives it.
bool installTestLibrary(std::vector<modules::ModuleRoot>& roots, std::string& folder, std::string& error);

}  // namespace bronze::cli

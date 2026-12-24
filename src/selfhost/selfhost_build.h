#pragma once

#include <string>
#include <vector>

namespace bronze::selfhost {

// Compiles the self-hosted builtins' library (src/selfhost, the text
// selfhost_library.h carries) into the object `outputPath`, entry
// `bronze_selfhost_main`. Diagnostics go to stderr; the answer is a process
// exit code.
int runSelfHostBuild(const std::string& outputPath);

// The same for a library the compiler does not carry, one of builtin objects
// (runtime/selfhost_objects.h): the files `sources`, in order, as one program
// whose entry is `entry`.
int runSelfHostBuild(const std::string& outputPath, const std::string& entry, const std::vector<std::string>& sources);

}  // namespace bronze::selfhost

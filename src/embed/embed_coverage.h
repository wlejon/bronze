#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "embed/embed.h"

// Which statements of a program ran, from the checks code compiled for
// debugging has before each (embed_debug.h). A statement calls in the first
// time it runs and not again.
namespace bronze::embed::debug {

struct CoveredLine {
    uint32_t line = 0;
    bool reached = false;  // every statement that starts on it ran
};

struct CoveredFunction {
    std::string name;  // "" for one without
    uint32_t line = 0;
    bool reached = false;
};

struct FileCoverage {
    std::string file;  // as written, when a source map names it
    std::vector<CoveredLine> lines;  // those a statement starts on, ascending
    std::vector<CoveredFunction> functions;
};

// A function of one script, in bytes of its scriptText.
struct FunctionRange {
    std::string name;  // "" for the file's top level and for one without
    uint32_t begin = 0;
    uint32_t end = 0;
    bool reached = false;
};

// All of these may be called from any thread. Whether something ran is known,
// not how often.

// Counts a script (ScriptInfo::id) from here on. For Delegate::scriptLoaded,
// which comes before the script runs; one already counted goes on as it was.
BRONZE_EMBED_API void coverScript(uint32_t script);
// Forgets what ran, and goes on counting the same scripts.
BRONZE_EMBED_API void resetCoverage();
// Counts nothing any more, and forgets.
BRONZE_EMBED_API void stopCoverage();

// What ran of every script counted, by file name.
BRONZE_EMBED_API std::vector<FileCoverage> coverage();
// The scripts counted, ascending.
BRONZE_EMBED_API std::vector<uint32_t> coveredScripts();
// The functions of a script as it was compiled, the top level first; empty for
// a script not counted.
BRONZE_EMBED_API std::vector<FunctionRange> functionCoverage(uint32_t script);

}  // namespace bronze::embed::debug

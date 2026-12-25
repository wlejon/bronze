#pragma once

#include <string>

#include "ast/ast.h"
#include "support/debug_script.h"
#include "support/source.h"

// Compiling a file for debugging: a pass over its tree, between the parser and
// the linker, that puts a check before every statement and a closure over the
// names of every scope. Only a program compiled while a debugger is attached
// goes through it.
//
// A function becomes
//
//     const %f3 = %debugger.enter(site, coroutine);
//     try {
//         const %s7 = (i, w, v) => { switch (i) { case 0: if (w) x = v; return x; … } };
//         %debugger.at(%f3, site, %s7);
//         …first statement…
//     } catch (%e3) { throw %debugger.threw(%f3, %e3); }
//     finally { %debugger.leave(%f3); }
//
// so every name stays the binding the program made, with its dead zone and its
// one-per-iteration copies, and the debugger reads and writes it through the
// closure. What suspends (`await`, `yield`) tells the debugger before and
// after.
namespace bronze::modules {

struct InstrumentOptions {
    // Another module may call this file's functions before its top level runs.
    bool isModule = false;
    // The file's own code is the function its CommonJS wrapper calls.
    bool commonJs = false;
    std::string classicScriptMarker;  // ModuleOptions::classicScriptMarker
};

void instrumentForDebugging(ast::Module& module, const SourceBuffer& source,
                            const std::string& file, const InstrumentOptions& options,
                            const DebugScriptSink& sink);

}  // namespace bronze::modules

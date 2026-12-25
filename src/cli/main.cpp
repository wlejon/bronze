#include "cli/debug_cmd.h"
#include "cli/driver.h"
#include "cli/heap_cmd.h"
#include "cli/run.h"
#include "cli/test_cmd.h"
#include "cli/tiers_cmd.h"
#include "cli/wasm_cmd.h"

int main(int argc, char** argv) {
    if (const std::optional<int> code = bronze::cli::runWasmCommand(argc, argv)) return *code;
    if (const std::optional<int> code = bronze::cli::runDebugCommand(argc, argv)) return *code;
    if (const std::optional<int> code = bronze::cli::runTestCommand(argc, argv)) return *code;
    if (const std::optional<int> code = bronze::cli::runHeapCommand(argc, argv)) return *code;
    if (const std::optional<int> code = bronze::cli::runTiersCommand(argc, argv)) return *code;
    bronze::cli::registerRunHooks(bronze::cli::runEvalReal, bronze::cli::runFileInJitReal);
    return bronze::cli::runDriver(argc, argv);
}

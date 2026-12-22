#pragma once

namespace bronze::cli {

/// CLI subcommand: `bronze verify-lowering <file.js> [options]`
/// Runs certified Bronze IL optimization TV and certified Bronze IL == Brass MIR
/// lowering TV with zero-SAT certificate recheck and optional LRAT proof bundle export.
int dispatchVerifyLoweringArgs(int argc, char** argv);

}  // namespace bronze::cli

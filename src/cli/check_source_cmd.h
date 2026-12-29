#pragma once

namespace bronze::cli {

/// `bronze check-source <file.js or folder>... [--all] [--fn <name>] [--at-least <n>]`:
/// every function of each program as it is lowered, against ECMA-262's steps for
/// its source (check/js_compare.h). Fails when one of them does something else, or fewer
/// than so many are shown to do the same.
/// With `--export <file>` it compares nothing, and writes the functions out for
/// the checker of formal/ (check/js_export.h).
int dispatchCheckSourceArgs(int argc, char** argv);

}  // namespace bronze::cli

// bronze_stage0: the compiler that builds the self-hosted builtins
// (README.md). It is bronze's own front end and backend, linked against a
// runtime WITHOUT the library it is about to produce — the one image that
// cannot have it — so the libraries' entries are defined here as refusals.
// Nothing in a compile reaches a builtin's function object.

#include <cstdio>
#include <string>
#include <vector>

#include "selfhost/selfhost_build.h"
#include "runtime/fatal.h"

extern "C" void bronze_selfhost_main() {
    bronze::fatal("bronze_stage0 has no self-hosted builtins (it is what builds them)");
}
extern "C" void bronze_temporal_main() { bronze_selfhost_main(); }
extern "C" void bronze_segmenter_main() { bronze_selfhost_main(); }

int main(int argc, char** argv) {
    if (argc != 2 && argc < 4) {
        std::fputs("usage: bronze_stage0 <output object> [<entry symbol> <source file>...]\n", stderr);
        return 2;
    }
    if (argc == 2) return bronze::selfhost::runSelfHostBuild(argv[1]);
    return bronze::selfhost::runSelfHostBuild(argv[1], argv[2], std::vector<std::string>(argv + 3, argv + argc));
}

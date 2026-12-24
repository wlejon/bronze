# bronze: Agent Instructions

`bronze` is a C++20 ahead-of-time JavaScript compiler and multi-tier in-memory JIT built on `brass` (`../brass`). It provides a harvest-guided speculative AOT path (`--harvest-out` / `--feedback-in`, generic `G` fallback + guarded `$spec`/`$opt`) and an Auto multi-tier Brass JIT path (`src/eval`), targeting unmodified real-world JS (`three.js` r160 and `pixi.js` v8). Read [README.md](README.md) for goals and scope.

## Build & Test (Ninja, Release)
The `dev` preset configures Ninja + `Release` into `build/dev` (always use `Release` for iteration; compiling hundreds of JS test programs in Debug is slow). Pass `-DBRONZE_BUILD_TESTS=ON` (requires `doctest` via vcpkg) to include the C++ doctest suites alongside the self-compiled oracle suites.

- **Linux / macOS:**
  ```bash
  cmake --preset dev -DBRONZE_BUILD_TESTS=ON
  cmake --build --preset dev --parallel 4
  ctest --preset dev -LE pixi          # fast iteration loop
  ctest --preset dev                   # full pre-commit suite (includes oracle_pixi)
  ```
- **Windows (`dev.cmd` wraps vcvars):**
  ```bash
  .\dev.cmd cmake --preset dev -DBRONZE_BUILD_TESTS=ON
  .\dev.cmd cmake --build --preset dev --parallel 4
  .\dev.cmd ctest --preset dev -LE pixi
  .\dev.cmd ctest --preset dev
  ```
- **CTest targets & labels:**
  - `oracle` (unlabeled; runs `run,aot,profile,switch,adversarial,threejs`)
  - `oracle_pixi` (label `pixi`; includes GC-stress re-runs of pixi.js v8)
  - `oracle_fast` (label `fast`; runs `tests/oracle/fast_manifest.txt`)
  - With `BRONZE_BUILD_TESTS=ON`: `check` (label `check`), `eval` (label `eval`), `shared_workstreams`, `bronze_il_mir_tv_tests`.
  - Keep both `oracle` and `oracle_pixi` in every pre-commit run.

## Formal Verification Gates (Agent Inner Loop)

Always run with `BRASS_VERIFY_SAT_PROOFS=1` so every `bronze_check` proof certificate (`solveJsFunction`, `solveJsFunctionExtended`, `proveJsFunction`, `proveSourceEquiv`, `package_audit`) is independently re-checked via LRAT/Farkas/concrete replay (requires configuring with `-DBRONZE_BUILD_TESTS=ON`; replace `build/dev` with `build` if using a non-preset build dir):

| If you touched... | Run immediately |
|---|---|
| `src/check/` (`solve_fn*`, `prove_fn*`, `prove_equiv*`, `prove_il_mir_equiv*`, `package_audit*`, `static_checker*`, `il_verifier_tests.cpp`) or `src/il/verifier*` | `cmake --build --preset dev --target bronze_check_tests bronze_il_mir_tv_tests --parallel 4 && BRASS_VERIFY_SAT_PROOFS=1 ./build/dev/src/check/bronze_check_tests && BRASS_VERIFY_SAT_PROOFS=1 ./build/dev/src/codegen-brass/bronze_il_mir_tv_tests` |
| `src/lower/`, `src/opt/`, `src/codegen-brass/` (IL pass TV & IL-to-Brass-MIR lowering soundness) | `../bro/scripts/verify-formal.sh --build --repo bronze` (or `--repo all`) |
| `../brass/src/verify/` (upstream solver/verifier changes) | `../bro/scripts/verify-formal.sh --build --repo all` |

## CMake Options, Dependencies & Layout
- **Options:** `BRONZE_BUILD_TESTS` (`OFF`), `BRONZE_BUILD_CLI` (`ON` top-level), `BRONZE_BUILD_SHARED_RUNTIME` (`ON` top-level), `BRONZE_INSTALL` (`ON` top-level), `BRONZE_SHARED_INITIAL_EXEC_TLS` (`ON`), `BRONZE_STAGE0_EXECUTABLE` (`""`).
- **Dependencies (`cmake/bro_deps.cmake`):** `brass` (`../brass` or `wlejon/brass` `main`; edit `brass` in `../brass`, never `_deps/`); `doctest` via vcpkg only when `BRONZE_BUILD_TESTS=ON`.
- **Key targets:** `bronze` (CLI), `bronze_host`, `bronze_stage0` / `bronze_selfhost`, `bronze_runtime_shared` (`bronze::runtime_shared`), `bronze_oracle`, and static module libraries `bronze::<module>`.
- **Layout:** `include/bronze/bronze_c_api.h` (pure C11 API), `src/<module>/` (`abi`, `support`, `lex`, `ast`, `parse`, `il`, `json`, `regex`, `wasm`, `modules`, `types`, `lower`, `opt/*`, `check`, `codegen`, `codegen-brass`, `rt`, `runtime`, `embed`, `eval`, `cli`, `host`, `selfhost`), `tests/oracle/`, `bench/`, `tools/`, `examples/`, `docs/`.

## Hard Rules
- **Brass is the sole native backend.** All machine code goes through Brass (`src/codegen-brass/`).
- **Hard errors over silent fallbacks.** Diagnose unimplemented constructs by name; no quiet skips or placeholder results.
- **Parsers consume all input or error.** No silent drops. Recursive descent for parsers, visitor for AST traversal.
- **Deterministic output only:** No locale functions, no hash-map iteration order in output paths; format floats via `std::to_chars`.
- **Ratchets only grow:** Never weaken or remove a pinned test or edit a committed `.expected` file to match broken output.
- **`node` is never a dependency.** Builds, tests, and automated benchmarks must never invoke `node`; expectations live in committed `.expected` files.
- **Module isolation:** Dependencies flow through `bronze::<module>` targets only; the CLI is the composition root.
- **File size limits:** Keep all source files strictly under 1,000 lines; split along semantic seams (grammar production, instruction family, receiver kind).
- **Comments explain why about the code in front of them**, never history or changelogs.
- **Generated-code ABI lives only in `src/abi/bronze_abi.h`** (with `bronze_abi_functions.h`, `bronze_abi_layout.h`, and `bronze_abi_tls.h`, fingerprinted by `cmake/bronze_abi_text.cmake`). Pure C, primitives only (`u64` in / `u64` out); every helper generated code calls is an `X(...)` entry in `bronze_abi_functions.h`. Never hand-declare a runtime symbol in the backend, and never pass/return C++ types across the generated-code ABI (MSVC returns classes via hidden sret, shifting argument registers).

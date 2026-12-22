# Embedding Bronze

Bronze can be embedded from **C11, Rust, Zig, Go, Python**, or **C++20** by linking `bronze_runtime_shared` (`libbronze_runtime_shared.so` / `.dylib` / `bronze_runtime_shared.dll`).

## 1. Pure-C11 Embedding API (`<bronze/bronze_c_api.h>`)

`<bronze/bronze_c_api.h>` has no C++ or Brass header dependencies and catches all JS and C++ exceptions at the FFI boundary.

- **Values (`bronze_value_t`)**: 64-bit NaN-boxed words. Locals on the C stack and in registers are conservatively pinned by Bronze's moving GC across allocating calls; values stored on the heap or across turns must be wrapped in `bronze_persistent_t*` (`bronze_c_persistent_new` / `get` / `set` / `free`).
- **Evaluation & AOT modules**: `bronze_c_eval_script`, `bronze_c_eval_file`, `bronze_c_build_module`, `bronze_c_load_and_run_module`.
- **Host callbacks & FFI-safe exceptions**: `bronze_c_make_function` + `bronze_c_register_global`. Foreign callbacks must not throw C++ exceptions across C frames; call `bronze_c_set_pending_error`, `bronze_c_set_pending_type_error`, `bronze_c_set_pending_range_error`, or `bronze_c_set_pending_exception` and return `bronze_c_undefined()`.
- **Objects, Arrays, Typed Arrays, Promises, Realms, Compartments**: full helpers exposed directly on `bronze_c_*`.

## 2. C++20 Embedding API (`"embed/embed.h"`)

C++20 embedders built with the same compiler and CRT as `bronze_runtime_shared` can also include `"embed/embed.h"` for zero-overhead lambdas (`embed::makeFunction`), `embed::Persistent`, `embed::HandleScope`, `embed::Local<T>`, `embed::ObjectBuilder`, and `embed::HostClass`.

A native function that takes an options object reads it through `embed::Options` (`"embed/embed_options.h"`), which declares the names once: a key the caller passes that is not among them throws a `TypeError` naming it and listing what the function takes, and a read of an undeclared name throws too. Functions that share their option readers check the names alone with `embed::requireKnownKeys`.

### Host-Driven AOT Modules & Object Emission

Embedders can either compile JS ahead of time at build time or compile scripts in process:

- **Linkable objects (`--emit-obj`):** `bronze build app.js -o app.o --emit-obj --host-globals <manifest>` emits an object file for your host build to link, with `<manifest>` listing globals supplied by the host (`document`, `requestAnimationFrame`, etc.).
- **Dynamic modules (`--emit-shared`):** emits a loadable module linked against the shared Bronze runtime so one host process can load multiple compiled modules.
- **In-process AOT (`eval::buildModule` / `eval::loadModule`):** compiles the same program the JIT would run into a loadable module tagged with a record of its inputs; `eval::loadModule` checks that record before running and falls back to the JIT if stale. Pair `EvalOptions::harvestOutPath` and `EvalOptions::feedbackInPath` to build profile-guided AOT modules from an app's first run (the pattern `bro` uses for installed apps).

## 3. Threading & Lifecycle Contract

- Each thread that touches Bronze lazily owns an independent per-thread runtime and heap (`Value`s are thread-bound).
- Per-thread runtimes remain alive until thread/process exit; pool and reuse JS worker threads rather than churning short-lived threads.
- Call `bronze_c_stop_background_compiles()` (or `eval::stopBackgroundCompiles()`) before process teardown if shutting down cleanly.

## 4. CMake & `pkg-config` Integration

```bash
cmake --preset dev
cmake --build --preset dev
cmake --install build/dev --prefix /usr/local
```

In a downstream CMake project:
```cmake
find_package(bronze CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE bronze::runtime_shared)
```

With `pkg-config`:
```bash
cc main.c $(PKG_CONFIG_PATH=/usr/local/lib/pkgconfig pkg-config --cflags --libs bronze) -o app
```

### Build Options for Embedders
- `BRONZE_BUILD_SHARED_RUNTIME=ON`: builds `bronze_runtime_shared`.
- `BRONZE_BUILD_CLI=OFF`: skips building the `bronze` CLI when embedding via `add_subdirectory`.
- `BRONZE_SHARED_INITIAL_EXEC_TLS=OFF` (Linux): switches from `-ftls-model=initial-exec` to standard PIC TLS so `libbronze_runtime_shared.so` can be loaded via `dlopen()` (e.g., from Python `ctypes` or Rust `libloading`).
- `BRONZE_STAGE0_EXECUTABLE=/path/to/host/bronze_stage0`: supplies a prebuilt host `bronze_stage0` binary when cross-compiling.

See [`examples/`](../examples) for complete standalone projects (`c_eval`, `c_host_functions`, `cpp_embed`).

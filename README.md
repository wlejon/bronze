# bronze

[![CI](https://github.com/wlejon/bronze/actions/workflows/ci.yml/badge.svg)](https://github.com/wlejon/bronze/actions/workflows/ci.yml)
[![Nightly](https://github.com/wlejon/bronze/actions/workflows/nightly.yml/badge.svg)](https://github.com/wlejon/bronze/releases/tag/nightly)
[![CodeQL](https://github.com/wlejon/bronze/actions/workflows/codeql.yml/badge.svg)](https://github.com/wlejon/bronze/actions/workflows/codeql.yml)

A JavaScript, TypeScript and WebAssembly engine that compiles ahead of time to native programs, or runs code at once in memory. It is written in C++20 on [brass](https://github.com/wlejon/brass), which makes its machine code and collects its garbage. It is the JavaScript of [bro](https://github.com/wlejon/bro), and part of the [bro ecosystem](https://github.com/wlejon/bro/blob/main/docs/ecosystem.md).

`bronze` follows `import`s from your entry file and needs no linker or other toolchain. The test suite compiles unmodified `three.js` r160 and `pixi.js` v8 from source.

What sets it apart is that it can check its own output: a function's intermediate code (IL) is compared with what ECMA-262 says of its source, by a checker proved correct in Lean. See [Verification](#verification).

## Quick start

```bash
bronze build app.js -o app   # native executable + module + shared runtime
./app

bronze run app.js            # compile and run directly in memory via JIT
bronze eval "2 + 2"          # evaluate an expression on the fly
```

## Capabilities

- **Standalone native programs:** `bronze build` writes `app`, its loadable module (`app.dll` / `.so` / `.dylib`), and Bronze's shared runtime into one directory, with no system linker needed.
- **Harvest-guided speculative AOT:** whole-program type/shape analysis (`bronze types`) pairs with runtime IC harvests (`--harvest-out` / `--feedback-in`) to emit unboxed loops, guarded slot accesses, and inlined calls (`$spec`/`$opt`) with clean resume-point fallback to a generic `G` twin.
- **Multi-tier in-memory JIT (`src/eval`):** `bronze run`, `bronze eval`, `eval()`, and `new Function` (including generators/async) run on Brass's Auto pipeline (fast Tier-0 interpreter, background Tier-1/Tier-2, and OSR) with compartment-isolated abort handling.
- **Host embedding:** embed via C11 (`<bronze/bronze_c_api.h>`) or C++20 (`src/embed`), link objects (`--emit-obj --host-globals`), load shared modules (`--emit-shared`), or build/load profile-guided modules in process (`eval::buildModule` / `eval::loadModule`).
- **Shared memory & TypeScript:** process-wide `SharedArrayBuffer` and `Atomics.wait`/`notify`/`waitAsync` across workers. `.ts`/`.mts`/`.cts` erase types and transform enums, namespaces, and parameter properties; `.js` keeps strict JS grammar while accepting plain type annotations as hints.
- **Sloppy code:** the `with` statement works outside strict code, `Symbol.unscopables` included; only names written inside one are looked up at run time. `eval::compileScopedFunction` compiles a function body with a list of objects as its scope chain, as a page's event handler attributes need. `eval(text)` runs in its caller's scope and any other call of `eval` in the global one; a function that calls it by name, and the functions inside that one, keep every name around them reachable, and sloppy ones look up the names they do not bind at run time.
- **JSX & decorators:** `.jsx` and `.tsx` compile with the automatic runtime (`<package>/jsx-runtime`) or the classic one (`React.createElement`), chosen by `tsconfig.json`, by `@jsx*` pragma comments, or by `--jsx`. Standard decorators and auto-accessors work in every file; `experimentalDecorators` and `emitDecoratorMetadata` select TypeScript's own.
- **Modules as npm ships them:** `node_modules` with `exports` and `imports` maps, conditions, patterns and self references; packages without `exports` by their `browser`, `module` (for an import) and `main` fields, a `browser` map's replacements and `false` entries included; CommonJS files beside ES modules, `require` of either included, with TypeScript's `import x = require("y")` and `export =`; `with { type: "json" | "text" | "bytes" }`, where one file may be imported in several ways; `import.meta.url`, `filename`, `dirname`, `main` and `resolve` (of a package's name too, in programs run in memory). The nearest `tsconfig.json` or `jsconfig.json` gives `paths`, `baseUrl`, `extends`, `resolveJsonModule`, `useDefineForClassFields` and the JSX settings. Node's built-in modules are not provided; an import map entry can stand for one.
- **`import()`:** `bronze run` resolves and evaluates the module when the call runs, so a path worked out by the program works, and an import that fails is a rejected promise. A module has one instance however it is imported, and what it threw is thrown to every importer. One waiting at a top-level `await` holds up the modules that import it and no others; where a CommonJS file with a `require` is among them, they run one after another. A built program holds what its `import()`s with a fixed path or pattern can name, and runs its modules one after another. A rejection that nothing handles is reported, and the program exits 1.
- **Source maps:** a script's `sourceMappingURL`, inline or beside the file, is read when an error's stack or a profile first names a position in it.
- **Debugger:** `bronze debug` serves the Debug Adapter Protocol for an editor (`editors/vscode-bronze` for VS Code), or prints what a program holds where it is told to stop. Breakpoints with conditions, logs and tables of what a line saw; stepping; stacks that go on through waiting `async` functions; variables read, set and evaluated in any frame; stops on exceptions and on writes to a property. Hosts use `src/embed/embed_debug.h`. Only code compiled while a debugger is attached has checks in it; everything else runs as it always does.
- **WebAssembly (`src/wasm`):** the `WebAssembly` namespace in every realm, compiled to native code by Brass, with shared memories, garbage-collected types, exceptions, tail calls, SIMD, memory64 and `wasm:js-string` builtins; `import { f } from "./file.wasm"` works as well. `bronze run` runs WASI programs, which reach only the folders given with `--dir`.

## Verification

Several independent checks look at different steps. [docs/verification.md](docs/verification.md) says what each covers and takes for granted.

| Command | What it shows |
|---|---|
| `bronze check-source` | each function's IL does what ECMA-262 has its source do, by a checker in C++ |
| [`formal/`](formal/README.md) | the same, by a checker proved correct in Lean 4 |
| `bronze verify-lowering` | the IL's optimizer passes and its lowering to Brass's MIR keep a function's meaning, with certificates |
| `bronze prove-equiv` | two versions of a function do the same |
| `bronze check` | finds `null` dereferences, division by zero, reads out of bounds and sources of nondeterminism |

`formal/` holds a definition of the core of JavaScript in Lean, written from ECMA-262, with objects, promises and generators. It can be run: of 35,538 runs of test262's language tests 32,215 pass, 1 fails, and the rest use something it does not cover, such as `eval` and `import()`.

On that definition stands a checker, with a proof that when it accepts every function of a program, the source and the IL come to the same results, whatever they are called with and whatever the objects they use do. Of the 17,750 functions of the test programs it accepts 17,068, and of the 1,370 programs 1,044 whole. It reads a function that is called by its name as if there were an object of it, which compiled code does not make; a second checker, proved too, accepts 1,042 of those programs without the objects: where their source comes to a result, so do they. Only a function that is used as a value besides is still read as having one, also where it is called by its name. A third one, proved as well, does the same for a few steps that are read at another place than compiled code has them, such as when the method of a call is looked up, and accepts 17,063 of the functions. `bronze build --proved <checker>` builds a program only if every function is accepted; what bronze lowered is tried first, and then a plain lowering written in Lean, which is accepted for 1,343 of those programs. The checker does not cover the step from IL to machine code, and it trusts the code that writes out the source and IL for it and the rules by which it reads them.

## Status & Testing

- **[tests/oracle](tests/oracle):** over 1,350 programs with their expected output, run in memory (`run`), built (`aot`), built with feedback from an earlier run (`profile`), and with feedback made wrong on purpose (`adversarial`), plus `three.js` and `pixi.js`. Its runner is itself compiled by `bronze build`.
- **[tests/test262](tests/test262/run.js):** runs ECMAScript's conformance suite through `bronze run`.
- **Performance:** the target is that a program built with feedback beats Node.js on the same program. A regression is treated as a bug.

Where it differs from other engines:

- The built-in objects are read-only. The compiler can then call them directly, and compartments can share them. A program can add properties to them, but not replace or delete what is there: in strict code that throws a TypeError, in sloppy code it does nothing.
- Of `Intl` there are `DateTimeFormat`, `NumberFormat`, `Collator`, `Segmenter` and `getCanonicalLocales`. There are no `Temporal`, no `ShadowRealm` and none of Node's own modules, but for `node:test` and `node:assert` in tests.
- A language feature that is not supported is an error when the program is compiled, which names it.

## CLI

```
bronze run   <entry.js>                   run JS directly in memory via JIT
bronze run   --explain <entry.js>         the same, slower: an uncaught error also says what its line's names held
bronze eval  <code> (or -e <code>)        evaluate JS code via JIT
bronze debug <flags> <entry.js> [args]    run it and print what it holds at a place
bronze debug                              debug adapter for editors, on stdin and stdout
bronze build <entry.js> -o <exe>          compile to a native program
bronze build <entry.js> -o <obj> --emit-obj --host-globals <manifest>
bronze build <entry.js> -o <lib> --emit-shared
bronze test  [files or folders]           run node:test files, each in its own process
bronze heap  <entry.js> [args]            run it and report what is left on its heap
bronze check <entry.js> [--deterministic] static & bitvector hazard checks
bronze check <entry.js> --fix             correct in the files what has one correction
bronze check --against-tiers <entry.js>   compare interpreted, optimized and built runs
bronze check-source <files or folders>    compare each function's IL with ECMA-262
bronze verify-lowering <entry.js>         check optimizer passes and the lowering to MIR
bronze prove-equiv <a.js> <b.js> --fn <f> prove equivalence of function pairs
bronze synth-tests <entry.js>             synthesize branch-covering test inputs
bronze optimize / bronze audit            bitvector rewrite & package/diff property audit
bronze inspect / bronze tfb-inspect       inspect compiled modules & feedback profiles
bronze merge-feedback <out.tfb> <in...>   merge .tfb harvest files
bronze types <entry.js>                   show inferred types
bronze il    <entry.js>                   dump typed IL
bronze run   [--dir <folder>] <file.wasm> run a WASI program
bronze wat2wasm / bronze wasm2wat         WebAssembly text to binary and back
bronze wast  <files or folders>           run WebAssembly specification scripts
bronze lex / bronze parse / bronze version
```

`run` (ahead of the file), `build`, `types` and `il` also take `--tsconfig <path>`, `--jsx automatic|classic`, `--jsx-import-source <package>`, `--jsx-factory <name>`, `--jsx-fragment <name>`, `--conditions <a,b>` and `--development`, which selects the `development` condition, `NODE_ENV` and JSX runtime in packages.

### Looking inside a running program

```bash
bronze debug --break "app.js:12?count > 3" app.js     # each stop: the stack and the variables
bronze debug --record app.js:12 app.js                # a table: what line 12 read and wrote, every time
bronze debug --record "app.js:12=x,y.length" app.js   # a table of these expressions
bronze debug --log "app.js:12=x is {x}" app.js        # a line of text each time
bronze debug --break parseHeader app.js               # on entry to a function
bronze debug --script steps.json                      # a list of steps
```

Exceptions nothing catches stop as well (`--exceptions none|uncaught|all`). A script of steps is JSON; the steps are taken in order, over as many stops as they last:

```json
{
  "program": "app.js",
  "breakpoints": [{ "file": "app.js", "line": 12, "condition": "count > 3" }],
  "steps": ["locals", "next", { "eval": "items.length" }, { "until": "total > 10" },
            { "set": "total", "to": "0" }, { "watch": "state.mode" }, "continue", "stack"]
}
```

A breakpoint has `file` and `line` or a `function`, and may have `column`, `condition`, `ignore`, `log`, `record` (`true` or a list of expressions) and `maxRows`. The other steps are `in`, `out` and `source`; the other members `args`, `stopOnEntry`, `maxStops` and `exceptions`.

### Tests, leaks and fixes

`bronze test` runs `*.test.*`, `*-test.*`, `*_test.*`, `test-*.*`, `test.*` and everything in a folder named `test`. Files use `node:test` and `node:assert`; tests in a file run one after another. A failure shows the line it was thrown at, what the names on it held, and where an `undefined` was written. `--coverage` says which lines and functions did not run, `--watch` runs again what reads a changed file, `--json` prints one object, and `--help` lists the rest.

`bronze heap app.js` runs a program and prints its objects by kind, each with the path of references that keeps one, and what would free the most. In a program run by bronze:

```js
const mark = Bronze.heap.mark();
work();
console.log(Bronze.heap.since(mark).text);              // what there is more of
console.log(Bronze.heap.leaks(work, { runs: 10 }).text); // what every run leaves behind
```

`bronze check --fix` corrects a loop bound of `<=` a length, a read of `a[a.length]`, an import without the extension of the only file it can mean, and slips in the names of built-in members (`lenght`). It leaves `node_modules` alone.

`bronze check --against-tiers app.js` looks for miscompilations. It runs the program interpreted, with every function optimized after a few calls, as `bronze run` does and built, and compares the output. Where one differs from the interpreter's it finds the function whose optimized code is to blame, by leaving functions unoptimized, and writes the fewest lines of the file that still show it to `app.tiers-smallest.js`. `Math.random` draws the same numbers in every run; `--seeds <n>` repeats it all with other ones. `bronze test --tiers` does the same with test files, without building them.

## Getting & Building

[Nightly builds](https://github.com/wlejon/bronze/releases/tag/nightly) ship ready-to-run zips for Windows x64, Linux x64, macOS x64, and macOS arm64 (`releases/latest/download/bronze-<platform>.zip`). Unzip and run `bronze build` with nothing else to install.

To build from source (CMake >= 3.24, Ninja, C++20 compiler; vcpkg is required only when `-DBRONZE_BUILD_TESTS=ON`; on Windows wrap with `.\dev.cmd cmake ...`):

```bash
cmake --preset dev            # pass -DBRONZE_BUILD_TESTS=ON for C++ doctest suites (OFF by default)
cmake --build --preset dev
ctest --preset dev
```

Code generation uses Brass (`src/codegen-brass`), resolved from a sibling `../brass` checkout or fetched from `main` at configure (`cmake/bro_deps.cmake`; release tags pin via `cmake/bro_lock.cmake`).

### Embedding

```bash
cmake --install build/dev --prefix /usr/local
```

```cmake
find_package(bronze CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE bronze::runtime_shared)
```

Or via `pkg-config`: `cc main.c $(PKG_CONFIG_PATH=/usr/local/lib/pkgconfig pkg-config --cflags --libs bronze) -o app`.

## Documentation

| Doc | Contents |
|---|---|
| [docs/verification.md](docs/verification.md) | What each check covers and takes for granted |
| [formal/README.md](formal/README.md) | JavaScript in Lean: the definition, the checker, what is proved and what is trusted |
| [docs/embedding.md](docs/embedding.md) | C11 / C++20 embedding API, host AOT modules, threading, CMake & `pkg-config` |
| [examples/](examples) | Runnable standalone examples (`c_eval`, `c_host_functions`, `cpp_embed`) |

## License

[MIT](LICENSE)

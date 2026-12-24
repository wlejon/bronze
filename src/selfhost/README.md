# Self-hosted builtins

Builtins written in JavaScript and compiled ahead of time by bronze itself, so
that every image that links the runtime calls the same machine code. There are
two kinds.

**Functions** (`builtins.js`): members of the intrinsic tables, such as
`Array.prototype.map`. `runtime/selfhost.h` lists them, and a program built
ahead of time gets their bodies inlined at its call sites
(`src/lower/selfhost_merge.cpp`). One is written here only when it is at least
as fast as C++ would be.

**Objects** (`temporal/`, `segmenter.js`): whole namespaces and classes,
`Temporal` and `Intl.Segmenter`. `runtime/selfhost_objects.h` lists them. A
thread enters a library the first time a program reads what it provides, so
neither start-up nor a thread that uses neither pays for them. An object is the
thread's, shared by its realms, and frozen as every intrinsic is
(`runtime/lockdown.h`).

## The dialect

Strict JavaScript with two rules, both checked by `src/lower/lower_selfhost.cpp`:

- **No global is read**, so nothing a program replaces can change a builtin.
- **`$Name(...)` is an intrinsic**: a helper in `runtime/selfhost.cpp` or
  `runtime/selfhost_objects.cpp`, called by symbol. `kHelpers` in
  `lower_selfhost.cpp` is the list. No other program can name one.

A library of objects should not use `try`, whose landing pads name a
personality routine that not every image that links bronze has; `$Try(f, x)`
calls `f` and answers undefined when it throws.

## The build

`bronze_stage0` is the compiler linked against a runtime without these
libraries. `CMakeLists.txt` runs it once for each library, and the objects go
into `bronze_selfhost` and the shared runtime. The files of `temporal/` are one
program, in the order `CMakeLists.txt` gives them: `iso.js` (arithmetic,
rounding, options, the ISO 8601 grammar), `duration.js`, `plain.js`, `zoned.js`.

## Temporal

A date is a day number, a time the nanoseconds of a day, and an exact time a
pair of the two, so that BigInt is only needed for spans of time. The calendar
is ISO 8601's; any other is a RangeError that says so. Time zones are the
system's (`runtime/time_zone.h`), and `Temporal.Now` reads the clock that `Date`
does, a host's when it has set one (`embed::setWallClock`).

## Adding one

- A function: its body and a `$Builtin` row in `builtins.js`, an id in
  `runtime/selfhost.h`, its key in `runtime/selfhost.cpp`, and the id in its
  table's row.
- An object: a `$Provide(name, value)` in its library, and its row in
  `runtime/selfhost_objects.{h,cpp}`.
- An intrinsic: a row of `kHelpers`, the `extern "C"` helper, and its line in
  `abi/bronze_abi_functions.h`.

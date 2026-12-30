# Static Verification & Equivalence Proving

`src/check` provides static hazard verification and bitvector equivalence proving over straight-line JavaScript functions, backed by Brass's `BVSolver`, and a proof that the equality, relational, arithmetic, bitwise and update operators are ECMA-262's.

## Static & Bitvector Hazard Checks (`bronze check`)

```bash
bronze check <entry.js> [--deterministic]
```

Runs abstract-interpretation and 32-bit bitvector (`int32`) hazard checks across the module graph:

- Null / `undefined` dereference
- Division by zero
- Typed-array out-of-bounds access
- **Determinism audit (`--deterministic`):** flags replay hazards including wall clock reads, unseeded randomness, `for..in` iteration order, and outer mutable state.

## Equivalence Proving (`bronze prove-equiv`)

```bash
bronze prove-equiv <a.js> <b.js> --fn <name> [--changed] [--json]
```

Performs a bitvector equivalence proof between each pair of same-named functions (with `int32` or float inputs and bounded loops), comparing return values, object mutations, module/closure writes, and observable host calls.

### Objects, Aliasing & Counterexamples

- Compares return values and what each version leaves in its object parameters and `this`, under every aliasing of its objects: the receiver, parameters used as objects or compared with one, and object fields such as `this.p` (`v` is `this`, `a` is `b`, `v` is `this.p`).
- Reports a counterexample confirmed by concrete replay that names the fewest objects that alias to one.

### Classes, Methods & Function Values

- A class's methods are inlined where `this.m()` calls one, with `this` taken as an instance of the class as declared (a subclass overriding `m` is not considered).
- A function using `this` outside a class is taken to be called on an instance of the module's one class only when the module defines a single class; a parameter is never assumed to be an instance of a class.
- A function value handed on by a function (returned, stored in a field, or passed to an external call) is compared as that function: the pair is proven only if that function is the same in both versions or its own pair is proven; otherwise the result is undecided (`"it hands on the function f"`).

### Calls Outside the Module & Builtins

- **External calls:** A call to a function outside the module (a host API, an unmodelled builtin, or a function value from an input) is assumed to behave identically in both versions given the same prior calls, the same arguments, and the same reachable heap (excluding objects the function allocated and kept to itself).
- **Callbacks:** An external call is assumed not to call back into the module except through a function passed to it (e.g. `r.map((v) => v * 2)`, or one stored in an object passed to it). That callback is compared as that function: its call key includes what each live variable holds at the call site, variables it may assign become unknown afterward, and objects held by its scopes belong to the call.
- **External results:** The result of an external call may be passed on (including to another external call), stored, returned, thrown, tested for truthiness or nullishness, compared (each operator is its own uninterpreted test: `==` is distinct from `===`), read for a field, converted to a number, `int32`, or string (`r + 1`, `r | 0`, `'id:' + r`), or passed to a read-only builtin (`Math.*` except `random`, `Number`, `parseInt`, `isNaN`, `JSON.stringify`, etc.).
  - A read depends on what prior external calls left behind (a `valueOf` or getter may observe them) and is assumed to mutate nothing.
  - Ordering, conversions, and builtins may throw (e.g. on a `Symbol` or `BigInt`).
  - `Math.*` and `Number` produce a number (any `double` when comparing over doubles).
  - Builtins that allocate a fresh object per call (`Array.from`, `JSON.parse`, `Object.keys`) are treated as external calls whose result is distinct.
  - Every field reachable by an external call becomes unknown after it.
  - `x instanceof C` on an object not created by the module is an uninterpreted test of `x`, `C`, and prior calls.
  - An operation on an external value of unknown type (`r[k]`, `r + 1`, `x instanceof R`) is treated as an external call taking its operands.
- **Divergent external calls:** If on some arguments the two versions make different external calls regardless of return values (one calls `f` while the other calls `g` or makes no further calls), with control flow decided by arguments alone and all prior calls identical, the pair gets an un-replayed counterexample naming those calls (`"old calls .h where new makes no more calls outside the module"`, reported as `callsDiffer` in JSON output): a host whose calls return and throw nothing distinguishes them.
- **Call naming & host globals:**
  - Calls are named by property path with `globalThis.` / `window.` stripped.
  - Dynamically named calls (`o["h"]()`, `f.call(o)`, operations on external values) or builtins that may call back while running (`Float64Array.from(v)`) leave the pair undecided.
  - Builtins that cannot call back (`new WeakRef(o)`, or ones given no arguments) are not counted among compared calls.
  - A proof relying on external calls names them; passing a function or a module-defined name to one leaves the pair undecided.
  - A method on a host global (`__bro_native.x.f()`) is treated as the host's, not the module's `f`, unless the module hands an object along that path to a call/field/return or assigns `f` on it (in which case it is undecided like any call matching a module-defined name).

### Numeric Precision & Exceptions

- **Double promotion:** Whenever an integer result could exceed `2^53`, the pair is compared over IEEE-754 `double`s as JS computes them (`int32` arguments, any `double` in a field). Expressions such as `x * x + y * y` are decided accurately, and a reassociated sum that rounds differently produces a counterexample.
- **Exceptions:** When both versions throw, what each wrote and the external calls made before throwing are compared (the thrown value itself is not). A throw from a callee is treated the same way: writes in the caller on non-throwing paths after the call do not affect the throwing state.

### Module Initialization, Globals & Persistent Objects

- **Module-init objects:** Objects created during module init (`const st = {}`) outlive individual calls; mutations to them are compared (not initial values), identified by the variable or field holding them. If the two versions' inits construct objects in a different order, functions writing them are undecided. Returning a module object compares what it and reachable module objects hold.
- **Following init:** Module init is followed through `forEach` on known arrays given a module function, and through external calls (a function's first external call happens after init's; functions making none are not compared in init's calls).
- **Special init objects & descriptors:**
  - RegExp literals and empty `Map` / `Set` / `WeakMap` / `WeakSet` created in init are tracked as external objects (the n-th of their kind); passing one to a builtin is undecided.
  - `Object.defineProperty` of a plain data property (`value` with all three attribute flags true) acts as a field set; accessors or prototype changes are recorded on the object for external calls reaching it, and functions reading/setting that key (or enumerating keys) are undecided.
  - `Object.freeze` / `seal` / `preventExtensions` return the object with unchanged reads; sets, deletes, or builtins on it are undecided.
- **Host global writes:** Setting a field on a non-language global (`bro.mesh.Mesh = Mesh`, `globalThis.X = x`, including via a variable holding it) acts as an external call given that value, and subsequent reads of that global reflect the outside world; a field the module set on a global it holds reads as set.
- **Caller fields before external calls:** A parameter's (or `this`'s) fields before the function's first external call belong to the caller regardless of init's external calls.
- **Unresolved init values:** Any value init cannot determine (a fractional constant in integer mode, an untracked field, an unmodelled call) is distinct per version and never equal across versions. Past such a call/set (or if init stops due to a limit, refusal, unknown branch, or undecided loop), every resulting variable and field is distinct per version, except a variable assigned once by its function (and nowhere else) before that point; variables init never reached are undecided.

### Function Pairing & Closures

- **Pairing:** Functions are paired by location: top-level functions by name, inner functions within their paired enclosing functions. Same-named siblings (such as anonymous callbacks) are aligned in source order on unchanged entries; an insertion or deletion leaves its run and nested functions unpaired (listed, not compared) unless a unique name in each version still identifies one.
- **Shared variables:** Module variables and enclosing-function variables captured by closures are compared on what each version leaves in them (a variable written by only one version is undecided rather than a counterexample), and a closure's write is visible to its caller.
- **Nested closures compared standalone:** A function created by another function reads its maker's variables as inputs (like parameters), matched by name and lexical scope depth, so the pair is compared for all shared values (mutating one is undecided). Fields of objects held by those variables are read like parameter fields (mutating one, or reading after mutating another object, is undecided). A function stored once in a maker variable before the closure is created (`const f = () => ...`) resolves to that function.
- **Escaping closures:** When a closure escapes its maker (returned, stored, or passed to a call), the maker is also compared on what its captured variables and reachable objects hold.

### Value Typing, Strings & Nullish Checks

- **Runtime tags:** Values preserve their JS type wherever raw bits do not distinguish them (including in fields, elements, variables, and call arguments: `g(true)` is not `g(1)`). `null` is distinct from `undefined` (though `null == undefined`), `true` is distinct from `1` under `===` and in stored fields, and `typeof` / `Array.isArray` answer from the tracked type.
- **Parameters & strings:** A parameter or parameter field is a number or an object (an object if used as one), the same kind in both versions, so `switch (typeof a)` and `typeof a === 'number'` are decided consistently without assuming `typeof a === 'number'`. A value compared with a string (`o.type === 'mesh'`) may be that string (at most one string, consistent across reads), so `t === 'a' || t === 'b'` is not falsely equated to `t === 'a'` (left undecided); `==` with a string (`x == '5'`) is an uninterpreted test.
- **Nullish fields:** A field key compared against `undefined` or `null` in either version (`opts.depth !== undefined`) may be missing or `null` when read from an input object (re-evaluated after external calls), and dereferencing a field of it throws.
- **Nullish parameters:** Any parameter tested against `undefined` or `null` (`== null`, `=== undefined`, `??`, `typeof`) is additionally checked with those values, and the pair is proven only if it holds for them too. A replay-confirmed mismatch reports a counterexample (e.g. `dt = undefined`); otherwise (if external calls intervene or the parameter is used numerically when `undefined`, where `x + 1` is `NaN` in JS vs. an integer in the proof) the result is undecided (`"proven for numbers"`). `undefined` and `null` are falsy (`x || 5`), `typeof x` compared with a string inspects `x`'s type, and code after a throw on `undefined` does not observe it.

### Incremental Comparison (`--changed`)

Passing `--changed` compares only functions whose IL (or the IL of a module function they call) differs between `<a.js>` and `<b.js>`, and marks functions whose own IL is unchanged.

## Each Function Against Its Source (`bronze check-source`)

```bash
bronze check-source <file.js or folder>... [--all] [--fn <name>] [--at-least <n>] [--host-globals <file>] [--module-root <prefix>=<path>] [--plant <n>]
```

Compares every function of a program, and its top level, as it was lowered to IL, with what ECMA-262 has its source do: scopes, closures, the temporal dead zone, the order of evaluation and all ways through `if`, loops, `switch`, labels and `try`. The programs of `tests/oracle/cases` take about a second.

- **The standard's side** (`src/check/js_steps.h`) is a second translation of the syntax tree, written to be literal and sharing nothing with `src/lower`: every binding is in an environment record, a record is made for each scope and each pass of a loop, every read asks whether the binding has a value, and a `finally` is written out for each way into it.
- **The comparison** (`js_compare.h`) walks those steps and the IL side by side over values nothing is known of (`js_terms.h`). Between two operations that may run code of the program's, each side goes on alone. At one, both must do the same operation on the same operands, and go on alike whether it gives a value or throws. What is returned or thrown must be the same.
- **Loops and joins** go on as one state that stands for every state met there (`js_state.h`), so what is shown holds for any number of passes.
- **Iterators** (`js_steps_iterating.h`). A `for`-`of` and an array pattern open, step, read and close an iterator where the standard does, on every way out: `break`, `return`, an outer `continue`, and a throw. A step that throws leaves the iterator done, and closing one that is done does nothing.
- **Closures.** Each time code runs that could call a function made here, the bindings that function reaches must hold the same in the standard's records and the compiled ones, and what it may write is unknown on both sides after. What a compiled function takes for granted of a scope around it (a binding has its value, is never written while it runs, is a `const`, is this number or this function) is asked of the function that makes it, up to the top level.
- **Classes** (`js_steps_class.h`). Making one is ClassDefinitionEvaluation (15.7.14): the scope of its name, what it extends, private names, each method, accessor and computed key in order, then static fields and blocks. A constructor starts with the instance's private methods and fields, or has them once `super()` returns, which binds `this`; an arrow made before then may be called too early. What a derived constructor returns is held to 10.2.2. Until a class is given to other code nothing can call its methods, so defining them runs no code but that of a computed key.

- **Generators and async functions** (`js_steps_suspending.h`). Such a function is compiled as two: one its callers know, which must do nothing but start the other with everything it was given (and give a generator the function it is of, for its prototype), and the body. In the body `await`, `yield`, the step of a `yield*` and the stop before a generator's first `next` are operations both sides must do alike, of the same kind and value. While it is stopped any code may run. Then it is resumed in each way there is: with a value, with a throw at that point, or, in a generator, with a return, which goes through every `finally` and closes every iterator around, and is awaited first in an async generator. `yield*` hands each on to the iterator within, and `for await` waits for each step and for the closing.

`bronze check-source <files> --export <file>` compares nothing, and writes the functions out for the checker of [`formal/`](../formal/README.md), which is proved in Lean and covers less. With `--scripts` each file is a classic script, only parsed, and is written out whole, for the definition there to run. `bronze build --proved <checker>` compiles a program only if that checker accepts every function of it, as bronze lowered it or else as `formal/` does.

A function is `same`, `DIFFERENT` (there is a way through it on which the two part), `not shown` (they part in a state that may stand for no run) or `not covered`, with the reason. A function that makes one that is not covered is not covered either.

What a `same` function takes for granted of the scopes around it, and its name, are asked of the function that makes it. Where that one is not covered nobody is asked, and the last line says of how many functions that is so.

- **The function's object.** Its `length`, whether it is strict, a constructor, a class, a generator or async, and whether it has a `prototype`, are compared with the source too.

### Changes planted in the lowering (`--plant`, `--run-planted`)

```bash
bronze check-source <files> --plant <n> [--seed <n>] > planted.txt           # by this comparison
bronze check-source <files> --plant <n> [--seed <n>] --export <file>         # written out for formal/'s checker
bronze check-source --run-planted planted.txt <folder>                       # do those accepted show in what the program prints?
bronze build <file.js> --planted <function>:<seed> -o <out>                  # one of them, compiled
```

This measures what the comparison would miss. `--plant` makes up to `<n>` changes to each program after it was lowered, one at a time (`src/check/plant.h`): operands swapped, an instruction left out, done twice or in another order, another operation, constant, name, binding, function, handler, way or value handed on, or another fact of a function's object. Only functions that are `same` and whose makers are too are changed, and the IL verifier passes the result. The same seed gives the same changes.

Many changes make no difference to any run, so one that is accepted is no fault by itself. `--run-planted` builds and runs each program with the change and without, and says `MISSED` where the output differs. A program whose output is not the same each time is `unsteady`, and says nothing. `unseen` is not a proof either: only that this program does not print the difference.

- **`arguments`.** Where a function only reads them it is compiled to be given how many there are, in place of the list, when they are no more than its parameters. Both ways of being called are walked. Given the number, the list it makes at a use must be of each parameter as it came and as long as that number, and once such a list was given to other code no use after that is covered. In `f.apply(t, arguments)`, `apply` is read before `t` is evaluated.
- **Definitions** (`js_steps_descriptors.h`). `Object.defineProperty` and `Object.defineProperties` with descriptors written out are compiled in place, as one definition for each key: after the object and every value, in order, with the fields the text has and the attributes it says.

- **Loops compiled apart** (`js_loops_back.h`). A loop of an async function or a generator that never suspends is compiled as a function of its own. It is put back in the place of its one call before the two are compared, so what is shown is of both together.
- **Functions called by themselves.** A call of a function that a scope around declares may go straight to its code, with that scope's record. Whoever makes the caller is asked whether the binding holds that function, made over that record.
- **Names nothing declares** are written as properties of the global object, both sides alike and in the same kind of code, strict or not.
- **Tagged templates.** Each place in the source has one template object. The compiled code must ask for one that nothing else asks for, and make it, where it is not there yet, of the strings the source has. The tag is found before a substitution is evaluated.

Not covered: `with`, `using`, direct `eval`, `super()` in an arrow, and class fields that are compiled as a function of their own.

The source here is the syntax tree the compiler is given, in which the parser has already written out two things: that a sloppy function's parameters and its `arguments` are the same variables (10.4.4, `parse/mapped_arguments.cpp`), and that a function declared in a block of sloppy code is a `var` too (B.3.2, `parse/block_functions.cpp`).

Taken as given: that an IL instruction does the operation it is compared as, which the sections below prove of the compiled code; that `Math`, `Number`, `Object.defineProperty` and `Object.defineProperties` are the ones the program starts with, as lockdown sees to; that the `apply` a function's `arguments` are handed on with only reads the list; that a strict write of a name nothing declares may look for it when it writes, and not before its value is evaluated; that `Math.min` of many arguments is that of two at a time; that going through a plain array or an unchanged typed array by index, and reading the first elements of a dense one at once, is what its iterator gives; that a `for`-`in` visits the keys the runtime lists for it, less those removed before their turn; that a step of a `yield*` (`iter.delegate`) calls the method of the iterator that the resumption names, or says there is none; that the runtime resumes a function only in the ways named above, makes its result the promise or the generator, and gives nothing that fails to wait for where it closes an async iterator after a throw; and that `console.log` prints, where nothing in the program can replace `console` (`ast::mayReplaceConsole`).

`js_compare_tests.cpp` changes each instruction of five programs that are shown (ordinary code, classes, generators and async functions, `arguments` and definitions, and what is compiled apart), one at a time and in several ways (another operator, slot, scope, key, function, target or kind of stop, a write, a method or a handler left out, operands turned, the way of a resumption not asked): all 2547 are found out. Changes that make no difference are left out of the count: two equal values turned, a missing handler where only an iterator's own step can throw, and 60 that the test lists with the reason for each.

## The Operators Are the Standard's

`operator_world.h` holds ECMA-262's IsLooselyEqual, IsStrictlyEqual, IsLessThan, the evaluation of the relational operators, ApplyStringOrNumericBinaryOperator, ToNumeric, and unary `-`, `~`, `++` and `--`, written out a line for each step, and `prove_operators.h` proves two things equal to them for every pair of values. The operators are `==`, `===`, `<`, `>`, `<=`, `>=`, `+`, `-`, `*`, `/`, `%`, `**`, `&`, `|`, `^`, `<<`, `>>`, `>>>` and the unary four.

- **The runtime's operators.** `runtime/loose_eq.h`, `runtime/relational.h` and `runtime/arithmetic.h` are templates over the world they run in. The runtime instantiates them over `Value`; the proof instantiates the same source over symbolic values, beside the standard's steps. On every path the two give one answer, or both raise the same kind of error, and convert the same objects in the same order with the same hint. A conversion may throw: then the operator ends there, and converts nothing more. No heap value is used after a conversion or an allocation, where the garbage collector may have moved it, unless a root held it.
- **The compiler's.** The machine IR of a set of small functions (`a == b`, `a == null`, `a === b`, `a < b`, `!(a <= b)`, `a < a`, `a >= 1`, `a + b`, `a++`, `a % 10`, `"<" + a + b + ">"`, ...), with the inline tests and the stubs it calls, returns what the standard says, raises and converts exactly when the standard does, writes no memory, and reaches no call but the operators' helpers. A call of a helper stands for the standard's answer. Both the unoptimized and the optimized IR are proven. The stub that orders two BigInts is proven apart, for every two of up to 4 limbs (256 bits).

A chain `a + b + c` with a string in it is compiled to one accumulator (`bronze_concat_begin`, `bronze_concat_append`, `bronze_concat_end`), and is proven to answer what its `+`s do one after the other, each operand converted at its own. Functions where the operands of one operator are the results of others (`a + b + a * b`, `a + b + a`, and two chains with an operator inside) are proven like the rest. Where Objects are converted, each way a conversion can end is a case of its own: a Number, one of `true`, `false`, `null` and `undefined`, a String, a Symbol, a BigInt, or a throw.

A throw is followed to the program's `catch`. In the machine IR a call that a `try` covers is an `invoke`, which goes on where the call returns and to a landing pad, with the value, where it throws. Functions with `catch`, `finally`, one `try` in another, a `throw` in a `catch` and a `throw` of their own are proven: whatever raises (a conversion, a TypeError or a RangeError of the operator, the `throw`), the handler the standard names gets that value, sees the variables as they were then, and what it returns or throws again is the function's. A throw that no handler covers leaves the function with its value.

ToPrimitive, by which every operator converts an object, is proven apart (`prove_to_primitive.h`): `runtime/to_primitive.h`, the source the runtime converts with, against 7.1.1 ToPrimitive and 7.1.1.1 OrdinaryToPrimitive, for each hint. What the object's properties hold and what its methods answer is the program's, so every read and every call answers any value there is, or throws. On every path the two read `Symbol.toPrimitive`, `valueOf` and `toString` and call them in the same order, with the same `this` and arguments, and end in the same answer, a TypeError, or what the same step threw.

`PathExplorer` (`path_explorer.h`) runs the C++: where the code branches on a symbolic truth value, it takes each way the solver cannot rule out. A way is left out only on an UNSAT with a checked proof, so an undecided query costs an extra path, not a missed one. Each pair of value shapes (a Number, `false`, `true`, `null`, `undefined`, a String, a Symbol, a BigInt, an Object) is taken in turn.

Taken as given:

- What a conversion, a comparison of contents or an operation on BigInts answers. These proofs treat each as a function of its operands, the same one on both sides, so they show that the right one is asked at the right time. That its answer is right is the next section's.
- `+ - * /` of two Numbers neither of which is a constant, which are the processor's; the text that two joined make; `**` of Numbers where the exact answer is no Number, which the standard leaves to the implementation. A processor makes no NaN but the canonical one, of either sign, and hands on those it is given.
- That an exception raised in a call comes out at the landing pad its `invoke` names. The machine code's unwind tables say so; brass tests them, through compiled frames, the runtime's and a host's, in both directions (`test_exception_dispatch`, `test_exception_native_boundary`, `test_jit_unwind`).
- Two strings of one text are one string if both are interned; the first units of two strings order them where they differ, and their lengths where one string is a single unit; the sign and the limb count of a BigInt say how it stands to 0; BigInts longer than 4 limbs are ordered by the loop that orders the shorter ones; heap addresses are multiples of 8; no hole reaches an operator; the garbage collector moves nothing the roots do not follow.
- The transcription of the standard, the C++ compiler, and the machine code brass makes of the IR (which has proofs of its own).

## The Arithmetic of BigInts, and the Conversions

**Proven.** `support/limbs.h` and `runtime/signed_limbs.h` hold the algorithms by which BigInts are added, subtracted, multiplied, divided, shifted and combined bit by bit, as templates over the world that supplies the limbs. The runtime runs them over machine words. `prove_limbs.h` runs the same source over integers known only by what each operation promises (`limb_world.h`: `addCarry(a, b, carry)` is a limb and a carry whose sum is `a + b + carry`), and shows for every value of every limb that what comes out, read as one number, is the sum, the difference, the product, the quotient and a remainder less than the divisor, `floor(a / 2^s)`, or the number whose two's complement the operator's bits make. Every way through an algorithm is taken: a question that what is known does not settle is answered each way, one run for each.

- An equality holds where two polynomials in the limbs and B = 2^64 are the same. An inequality holds where its opposite cannot be true together with what is known (`integer_facts.h`): a sum of those facts, each times a whole number that is not negative, comes to a negative constant. The factors are searched for in floating point, and the sum is then worked out in integers, so a wrong guess proves nothing.
- The sizes are up to 17 limbs (1,088 bits) for the magnitudes, and up to 5 for sums with a sign and shifts, 4 for the bitwise operators. A loop does the same for each limb, and longer numbers run the same loops.
- Division is Knuth's, one digit proven apart from the loop that uses it. The remainders with ways of their own are proven too: by one limb, by Barrett's inverse for divisors of 2 to 4 limbs, and by 2^256 - c and 2^255 - c.
- `limb_proof_tests.cpp` also gives the proofs wrong algorithms, which they refuse, and compares each operation of a machine word with digits of 16 bits worked out by hand.

The conversions are proven in the same ways, each template run by the runtime and by a proof, with wrong versions of each refuted (`conversion_proof_tests.cpp`):

- **Numbers by their bits** (`support/number_bits.h`, `prove_numbers.h`), by the solver, for any mantissa and the exponents case by case. Proven are: the integer a Number is, or that it is none; ToInt32 of 2^52 and more; the Number nearest to an integer times a power of two, ties to even, down to the subnormal ones and up to Infinity; the digits of text in a radix that is a power of two; how a BigInt stands to a Number; `%`; and the cases of `**` that the standard names, with the sign of every other power.
- **Powers, digits and wrapping of BigInts** (`runtime/bigint_steps.h`, `prove_bigint_steps.h`), by polynomials: `**` for exponents up to 40, text read in any radix up to 14 digits, text written in any radix up to 3 limbs of digits, `BigInt.asIntN` and `BigInt.asUintN`. That products, quotients and differences are right is what the proofs above show.
- **Decimal digits** (`support/decimal_steps.h`, `prove_decimal.h`), also by polynomials. A decimal text and a Number's shortest digits are worked out from the first 128 bits of a power of ten. Proven is that the bounds this gives do enclose the exact value, that a comparison which the missing bits could turn is reported as undecided, and that the integer chosen to be printed reads back as the Number, that no integer with fewer digits does, and that none is closer. Where the bounds do not settle it, the same is worked out in whole numbers.
- **Texts** (`runtime/text_units.h`, `prove_text.h`): whether two strings are equal, which is first by its units, and that equal ones have one hash, whichever of the two ways (bytes or 16-bit units) each is held in, for every two texts of up to 5 units each, and up to 17 for the hash. A longer text runs the same loops.

Taken as given here: that the processor converts between integers and doubles, and multiplies and divides two doubles, as IEEE 754 says; and what surrounds the templates, which the checks below cover.

**Checked.** Against the definition, worked out exactly in integers by the arithmetic above, over every exponent and the patterns of bits where rounding, carrying and signs change (`runtime/conversion_tests.cpp`, `runtime/numeric_text_tests.cpp`, `runtime/decimal_tests.cpp`):

- every one of the 667 powers of ten the decimal conversions hold, to its last bit, and the unit that the Numbers of every exponent are printed in;
- that the bounds and the whole numbers give the same digits and the same Number;
- the conversions as a program sees them, from end to end;
- the signs of `*`, `/` and `%` of BigInts;
- `**` of Numbers where the power is a Number.

A BigInt has at most 2^24 bits; what would be longer is a RangeError.

## Reading a Property Is the Standard's

`prove_property_read.h` proves reading a named property (`o.x`, 10.1.8.1 OrdinaryGet up a prototype chain) in two steps, the caches included.

- **The runtime's walk, and what it caches.** `runtime/property_read.h` holds the walk up the chain, the choice of what may be cached, and the read through a cache entry, as templates over the world they run in; the runtime instantiates them over its heap, the proof over a symbolic one, beside the standard's steps. The walk gives the standard's answer: the same value, or the same getter called on the receiver, or `undefined`, or the exotic object (a Proxy, a typed array, a String wrapper) that answers for itself. Then the heap changes in any way it may, and the entry the walk left is read through for any receiver: it gives what the standard's read gives then, or declines.
- **The compiled read.** The machine IR of `o.x` and `o.length`, unoptimized and optimized, is run with the stub it calls, once for each thing the caches can say: the packed copy of a site's first way, each of its four ways, or the thread's table by shape and key; a value or a getter, 0 to 8 links up, or a name found nowhere; the epoch current or older; anything else. For every value read from, it returns what the entry was proven to say, enters the getter with the receiver as `this`, or asks the runtime for that object, key and site. It writes no memory. `length` of an Array, a String, and a typed array with untouched prototypes comes from their headers.

Taken as given, beyond what the operators' proofs are:

- The upkeep of the caches, which has a section of its own below; and that a typed array or String wrapper made a prototype sets the flag that stops caching. Random programs that change chains between reads test both (`tests/oracle/cases/property_random_chains.js` is one of them).
- Chains of two links stand for longer ones in the first step: each link is the same code. A chain ends.
- An Array's and a String's `length` is in its header, and is never an entry's; the typed arrays' latch says their prototypes are untouched.
- What a getter entered directly does is what the runtime's call of it does.

## Writing a Property Is the Standard's

`prove_property_write.h` proves writing a named property (`o.x = v`, 10.1.9.1 OrdinarySet up a prototype chain) the same two ways.

- **The runtime's walk, and what it caches.** `runtime/property_write.h` holds the walk that finds what a write does, the choice of what may be cached, and the write through a cache entry. The object's `setProp` and the runtime's entry for compiled code run it over the heap; the proof runs it over symbolic objects beside the standard's steps. A write ends as the standard's does: a store to the object's own property, a new plain property, the same setter called on the object, a refusal, or the exotic object on the chain deciding for itself. Then the heap changes in any way it may, and the entry the walk left, written through for any object, does what the standard's write does then, or declines. An entry that adds a property speaks for an object one property short of the shape it names, and only while no prototype has changed.
- **The compiled write.** The machine IR of `o.x = v`, sloppy and strict, unoptimized and optimized, is run with the stub it calls, once for each thing the caches can say, for a value that is a Number and one that is not. Every word it writes is one the write calls for, and every such word is written: the slot, and for a new property the object's shape and, where it needs one, a new block of slots with its header, its empty slots and the end of the thread's memory. A slot kept for Numbers or for plain objects takes nothing else. A setter is entered with the object as `this` and the value. The collector is told of every stored value that may be young. Otherwise the runtime is asked, once, to do that write.

What the reads take as given is taken here too, and:

- A shape made by adding a property says the same of the others as the one it was made from, so an object at it never has the property already.
- What the runtime does at each end (growing an object, moving one to a hash table, a representation given up, a built-in's own rules) does what the end's name says. Random programs compared by result test this.

## Reading and Writing by a Computed Key

`o[k]` and `o[k] = v` find what they do by what the object and the key are.

- **The tables.** Entries for a named property found by a computed key are kept by shape and key, one table for reads and one for writes, and a read's site keeps a few of its own. `runtime/elem_table.h` holds how a row is found, filled, given up and swept after a collection. `prove_element_table.h` proves, by induction over what is done to a table, that a row never speaks of another property than the one the key names: a Number by its bits, `true` and `false`, a string by its characters, also after the collector has moved strings and used their addresses again. Six operations are run on any two rows that are as they should be, and twelve wrong versions are refuted. A row for a string is found by its characters, so equal hashes do not matter.
- **What an entry then does** is what the entries of `o.x` do, by the same source (`property_read.h`, `property_write.h`), which the two sections above prove.
- **The compiled read.** `prove_element_mir.h` runs the machine IR of `o[k]` and `o[2]`, unoptimized and optimized, with the stubs it calls, for each kind of object and key: an element of an Array with nothing but elements, where no hole is asked of a prototype unseen; an element of a typed array of each kind, with its bytes made a Number; a character of a string; what an entry of the site or of the table says, a value or a getter; and otherwise the runtime, asked once for that object and key.
- **The compiled write**, sloppy and strict. Every word it writes is one the standard's write calls for, and each of those is written: an Array's element, in place or at the end, with the length then, and with the Array and its block no longer marked as holding only Numbers when the value is not one; a typed array's element, with the bytes its kind makes of the Number (truncated modulo a power of two, clamped and rounded to even, or rounded to a float). Otherwise the runtime is asked, once, to do that write, or to append the value.

Taken as given, beyond what named properties take:

- An object of a kind with elements or keys of its own (an Array, a typed array, a String wrapper) never has the shape of a plain object, so no entry for a plain object is found for it (`tests/oracle/cases/exotic_shares_no_shape.js`).
- The thread's mask that lets an Array be read and written directly is clear as soon as a prototype may hold an index. No Array has 2^31 elements all present.
- A Number minus its floor is exact from 0 to 255, by which the clamped rounding is stated.

What the runtime does before it asks a table (the kinds of object and key it sorts, the conversion of the key) and the walk that fills a read's entry are tested against the standard's order and answers, not proven (`tests/oracle/cases/computed_write_kinds.js` among them).

## `super`

`super.x`, `super.x = v`, `super[k]` and `super[k] = v` (13.3.7) begin at the prototype the home object has, and keep the method's `this`.

- **The runtime's read** is the walk and the entries of `o.x` (`property_read.h`), of which the object a getter is called on is no part.
- **The runtime's write** (`writeUpChainOnto` in `property_write.h`, which `Reflect.set` runs too) is proven like the walk of `o.x = v`, with a receiver that may be any other object: what the chain above the home object has decides whether there is a store at all, and then only what the receiver has itself. Seven wrong versions are refuted.
- **The compiled code** (`prove_super_mir.h`), unoptimized and optimized: the home object's prototype is asked for once, first. A read is answered by an entry for that prototype's shape and the name, of the read's own cell or of the thread's table, as such an entry was proven to answer, or by the runtime, asked once. It writes only its cell, and there a whole entry of the table or none. The other three ask the runtime once, with the prototype, the key, `this` and the value.

A prototype or a receiver with properties beside its shape (a function, an Array, a typed array, a String wrapper, a Proxy) takes another road, which is tested (`tests/oracle/cases/super_property_kinds.js`, `super_write_receivers.js`).

## Method Calls

`o.m(a, b)` (13.3.6.1) reads `o.m`, then evaluates the arguments, then calls what was read with `o` as `this`.

- **The order.** `lower/lower_call.cpp` emits the read, the arguments and the call of what was read. Where nothing the arguments emit can be seen by the read, or see it, it emits one `method.call` instead, which finds the function after the arguments. The functions of `Math` cannot be replaced, so their reads are never seen. `lower/builtin_calls.cpp` gives a call of a built-in's name with other arguments the built-in's own way in, for a receiver that can only have the built-in: a string, an Array, a Map, a Set, a WeakMap, a WeakSet, a RegExp or a DataView with nothing of its own.
- **The compiled call.** `prove_method_mir.h` runs the machine IR of `o.m()`, `o.m(a)` and `o.m(a, b, c)`, unoptimized and optimized, with the stub it calls, for each kind of object, each kind of primitive, and each thing the thread's table can say. The function the caches say the object has for that name is entered once, with `o` as `this` and the arguments in order, and its answer is the call's; otherwise the runtime is asked once, with the object, the key and the arguments.

Taken as given, beyond what property reads take:

- What the words of a call's site say, form by form (`abi/bronze_abi_layout.h`). The runtime that fills them (`runtime/rt_method_call.cpp`) is tested, not proven.

Tested and not proven: the order itself and the split on a built-in's name (`tests/oracle/cases/method_call_order.js`, `builtin_call_order.js`), the ways of `push`, `pop`, `call`, `apply` and `charCodeAt` that are compiled in place, and calls with a spread. `f.apply(x, arguments)`, where it passes the arguments on without an Array, evaluates `x` before it reads `apply`.

## Definitions

`Object.defineProperty`, a class field and a property of an object literal or a spread define (10.1.6.3): no prototype is asked, and no setter runs.

- **The runtime's definition, and what it caches.** `runtime/property_define.h` decides what an object may refuse and what the property is afterwards. The runtime runs it for every object whose properties are in its shape or table: ordinary objects, functions, the named properties of Arrays. `prove_property_define.h` runs it for each of the 81 descriptors there may be, over any object, beside the standard's steps: a definition is refused exactly when the standard refuses it, and otherwise the property has the same value or functions and the same attributes. Then the heap changes in any way it may, and the entry that the site of a literal or a field left gives any object at its shape what the standard's definition gives it, or declines. Fifteen wrong versions are refuted.
- **The compiled definition.** `proveCompiledWrite` runs the machine IR of a definition by name, unoptimized and optimized, with the stub it calls, as it runs an assignment's. It stores what its site's one entry says, or adds the property that entry was made for, or asks the runtime once to define it. It enters no setter.
- **The compiled object literal.** `prove_literal_mir.h` runs the machine IR of `{x: a, y: b}`, with keys a profile saw only Numbers under and without. The runtime defines the properties one by one the first time, and remembers the object's shape if each key is a plain property at the slot of its position and there is no other. The code then makes the whole object at that shape, in the thread's own memory: every word of it is as it should be, each value is in its slot, and where a slot takes only Numbers the value is one. Otherwise the runtime is asked once, with the values and the keys in order.

Taken as given, beyond what writes take:

- The site of a definition has one entry, which only the runtime's definition fills.
- What the runtime does at each end (a new property, a table made for an object whose property has other attributes than its shape says) does what the end's name says.

Tested and not proven: the reading of a descriptor object, and the kinds with rules of their own (an Array's `length` and elements, a typed array's elements, a RegExp's `lastIndex`, a String wrapper, a Proxy, a module namespace). `tests/oracle/cases/define_every_descriptor.js` defines every descriptor over every property, open and closed, on objects of each kind.

## The Upkeep of the Caches

An entry of a cache names a shape and trusts what it says. `runtime/shape_upkeep.h` lists what is trusted and holds what an object goes through before it changes: before a name is added, removed, made an accessor or a value, or made read-only, before the object is sealed or frozen, gets another prototype or becomes one, and before a slot is overwritten. The runtime runs these templates over its heap (`upkeep_world.h`).

`prove_shape_upkeep.h` proves by induction that what is trusted stays true. The objects and shapes are any for which it holds; one of them changes, through the same templates; then it holds again for any object, any shape and any name:

- a node of the transition tree, and a sealed or frozen table, says the same for good;
- a table named by a read's entry says the same to every object still at it;
- while the epoch stands, a prototype says the same, and the functions in its slots are the same;
- an entry for a store never names a prototype's shape;
- while a table's generation stands, the names in it are where they were;
- a table that is not shared has one object, and the shape of a prototype is marked.

Sixteen wrong versions are refuted, each by the change it gets wrong.

Taken as given: that each step does to the heap what its name says (copying a table, taking a fresh shape, marking), and that every place in the runtime that changes an object goes through these functions. `tests/oracle/cases/cache_upkeep.js` and `cache_upkeep_orders.js` change objects of every kind in many orders between reads, writes and calls whose caches are warm.

The proofs run in `bronze_il_mir_tv_tests` (`-tc="operator proof*"`), with wrong versions of the operators and altered machine IR that must be refuted.

## Text Read as a Number

ToNumber of a string, StringToBigInt and `parseFloat` read text through one finite state machine (`runtime/numeric_text.h`). `numeric_text_tests.cpp` writes out the standard's productions (StringNumericLiteral, StringIntegerLiteral, StrDecimalLiteral) and walks them beside the machine, over every pair of states the two reach and every UTF-16 unit. The three languages are therefore the standard's for text of every length, with no solver involved.

What number a text is, is the subject of "The Arithmetic of BigInts, and the Conversions" above, and is checked from end to end as well: each answer is, in exact integer arithmetic, the nearest Number, ties to even, over random texts, texts exactly between two Numbers and beside one, and the ends of the range. That covers decimals (one operation on two exact doubles where the digits are at most 2^53 and the power of ten at most 22, `support/decimal.h`'s bounds or whole numbers past them), `0x`, `0o` and `0b` text, and `parseInt` in every radix. `parseInt` is exact in the radices where the standard allows an approximation too.

The other way, the digits `String(x)` prints are checked the same way: they read back as `x`, no shorter ones do, and none of the same length are closer.

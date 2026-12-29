# JavaScript in Lean

A definition of the core of JavaScript in Lean 4, written from ECMA-262 and not from bronze's sources, and what is proved about it.

```bash
cd formal && lake build        # checks every proof; needs elan (https://github.com/leanprover/elan)
```

| File | What it holds |
|---|---|
| `Js/Number.lean` | Numbers, their operators, and the conversions between Numbers and text |
| `Js/Value.lean` | the language's values, ToBoolean, `typeof`, IsStrictlyEqual, BigInts' bits |
| `Js/Operation.lean` | the operators and conversions, step for step, and `Host`: what objects do |
| `Js/Syntax.lean` | expressions, statements and functions |
| `Js/Eval.lean` | the definition: evaluation of a function's body, with environment records and the temporal dead zone |
| `Js/Machine.lean` | the same as a machine that takes one step at a time, for any kind of value |
| `Js/Runs.lean`, `Js/JsMachine.lean` | the proof that the machine does what the definition says |
| `Js/Il.lean` | compiled functions (bronze's IL), and the machine that runs them |
| `Js/Term.lean`, `Js/Sym.lean` | terms that stand for values: which operations run no code, what is known of a term's type, and conditions |
| `Js/Carry.lean`, `Js/Same.lean` | the machines do with terms what they do with the values they stand for; equality of syntax and states |
| `Js/Side.lean`, `Js/Lifted.lean`, `Js/Meets.lean` | a step over terms is a step of every run; two machines that keep meeting end alike |
| `Js/Check.lean`, `Js/Accept.lean` | the checker, and what it means that it accepts a function |
| `Js/Search.lean` | finds the table the checker is given; nothing in it needs to be right |
| `Js/Source.lean` | reads source that bronze wrote out, and writes patterns, spread, `for`-`of` and `for`-`in`, default parameters, `super`, classes and `yield*` as the steps the standard has them do |
| `Js/Text.lean`, `Js/Read.lean` | reads the compiled functions bronze writes out, and says what each instruction of its IL is |
| `Js/Objects.lean` | objects as the standard has them, and the `Host` they make |
| `Js/Builtins.lean` | a realm, with the built-ins test262's harness and its tests of the language use |
| `Js/Waiting.lean`, `Js/Coroutine.lean` | promises and their jobs, generators, async functions, async generators and async iteration |
| `Js/Program.lean` | functions with their scopes, and scripts that run one after the other |
| `Main.lean` | the program `check` |
| `Test262.lean` | the program `test262` |

```bash
bronze check-source <file.js or folder> --export functions.txt
formal/.lake/build/bin/check functions.txt [--all] [--fn <name>] [--at-least <n>] [--spoil <n>]
```

`check` runs the proved checker on every function that was written out. It says of each that it is the same as its source, that something in it is not covered, or that it could not be shown to be the same. `--spoil <n>` changes the compiled code of every n-th function in one place at a time, and shows which changes are accepted: those that make no difference to any call.

Covered: literals, those of objects and arrays too, names, `this`, all operators, assignments, calls and property accesses, optional chains, `delete` of properties, `let`, `const`, `var`, blocks, `if`, the `while`, `do` and `for` loops, `break`, `continue`, labels, `switch`, `return`, `throw`, `try`. A function's parameters are names. A function may use names of the scopes around it. Not covered: functions inside functions, destructuring, spread arguments, `for`-`of` and `for`-`in`, classes, generators and async functions.

## test262 against the definition

```bash
bronze check-source --scripts ../test262/harness ../test262/test/language --export scripts.txt
formal/.lake/build/bin/test262 scripts.txt [--all] [--only <part of a path>] [--at-least <n>]
```

`test262` runs the tests by the definition itself: `Js/Eval.lean` evaluates each function, in the realm of `Js/Builtins.lean`, and no code of bronze's but its parser has a part in it. A test runs strict and not, as its flags say. A body that can stop, of a generator or an async function, is run by the machine of `Js/Machine.lean` up to where it stops: that machine is proved to do what `Js/Eval.lean` says, and what a stop is and how the body goes on is said in `Js/Coroutine.lean`. A test that ends later than its script is judged once no job is left. Tests of modules and of what is no program are left out. A test with syntax that is not written out, or that needs a built-in there is none of, is counted as not covered and never as passed.

Of 35,538 runs of the tests of the language, 31,782 pass, 1 fails, and 3,755 are not covered: 1,573 for `eval`, 849 for an expression of another kind, nearly all `import()`, 269 for `with`, 218 for `using`, and the rest mostly for built-ins there are none of here, such as `Function`, `Proxy` and regular expressions. Functions, methods, accessors, closures, `arguments`, parameters with patterns and defaults, destructuring, spread, `for`-`of`, `for`-`in` and `for await`, tagged templates, classes with their fields and private names, generators, async functions and async generators are covered here, beyond what `check` covers. The one that fails is `identifier-resolution/assign-to-global-undefined.js`: whether a name that no scope binds is there is asked when it is assigned to, where the standard asks before the value is evaluated. bronze does as the definition does.

## What is proved

- `J.machine_eval`: for every function of this syntax, host, arguments and state of the world, the machine ends with a result exactly when the definition does, and with the same one, in the same state. So where the definition goes on for ever, so does the machine.
- `accepted`: if the checker (`accept`) accepts a source function and a compiled one, then for every host, `this`, arguments and state of the world, the call as ECMA-262 has it evaluated comes to a result and a state of the world exactly when the compiled function comes to them. The checker is given a table of pairs of states and advice on what to look at next; the theorem holds whatever those are. The function in it is one that no scope of the program is around: one that has some is read (`Js/Read.lean`) as one that has not, whose host has those names.

No proof uses `sorry` or an axiom of its own; `#print axioms` names Lean's three (`propext`, `Classical.choice`, `Quot.sound`).

## What is trusted

- That `Js/Number.lean`, `Js/Value.lean`, `Js/Operation.lean`, `Js/Syntax.lean` and `Js/Eval.lean` say what ECMA-262 does, `Js/Source.lean` where it writes a form of the language as others, and `Js/Objects.lean`, `Js/Builtins.lean` and `Js/Coroutine.lean` of whole programs, which no proof here is about. test262, above, is the evidence for it.
- Objects, properties and calls are a `Host`: any functions of the world there may be. What is proved holds for all of them, and says nothing of what a property read or a call does.
- That `Js/Il.lean` says what the IL's instructions do, and that a value the IL keeps unboxed is of the type its instruction asks for.
- `+ - * /` and `**` of Numbers are Lean's `Float`, the processor's and the C library's.
- bronze's parser, that a function is written out as it was parsed and lowered (`src/check/js_export.cpp`), and that `Js/Source.lean` and `Js/Read.lean` read it for what it is. A call of `console.log` where nothing can replace `console` is written out as one of printing.
- What a function takes for granted of the scopes around it, which bronze's own comparison (`src/check/js_compare.cpp`) finds and writes out with it, and nothing in Lean checks: which name's binding each slot around it holds, that a name read without asking has a value by then, that one read once is not written while the function runs, and the number that one is always taken for. A name around the function is otherwise the host's, read and written by operations of its own.
- That a function of the module that is called by its name, and has no `arguments`, is called as it would be through its binding.
- That no code of the program's can tell an object or array made with what is in it from one made empty and then given each, once their values are there; nor, in a function that has no `this` in it, whether that was made an object. `Js/Source.lean` reads literals and `this` so.
- Lean's kernel, and its compiler, since `check` is a compiled program.

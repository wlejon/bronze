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
| `Js/Whole.lean`, `Js/Simulate.lean` | what a program with functions does on any platform; two programs that keep asking a platform for the same do the same |
| `Js/Shared.lean`, `Js/Held.lean`, `Js/Reach.lean` | bindings that functions share: what holds of them whenever the platform is asked for something, and what a function that is made reaches |
| `Js/Side.lean`, `Js/Asked.lean`, `Js/Cover.lean` | a step over terms is a step of every run; when two operations ask for the same; when a pair of states is a case of another |
| `Js/Check.lean`, `Js/Accept.lean` | the checker, what it means that it accepts a function, and the theorem of whole programs |
| `Js/Renamed.lean` | values that are the same but for which object is which, and the proof that every operation does the same with those |
| `Js/Real.lean` | what compiled code does that calls a function by its name, with a scope and without its object, and what is asked of a platform for no one to tell (`Uniform`) |
| `Js/Uniform.lean`, `Js/Alike.lean` | a small platform that has all that is asked; two programs whose functions do alike are alike in all the platform does |
| `Js/Erase.lean` | the second checker, `erases`: that a function whose calls by a name find an object does the same without those objects |
| `Js/Layout.lean` | finds what that is given to go by; nothing in it needs to be right |
| `Js/Between.lean`, `Js/Changes.lean`, `Js/Registers.lean`, `Js/Follow.lean`, `Js/Groups.lean`, `Js/Erased.lean` | the proof that it is right: what holds between the two programs, that every step keeps it, and whole programs |
| `Js/Literal.lean` | the theorem from the source to the compiled code as it runs |
| `Js/Moves.lean` | the third checker, `follows`: that a function read with a few steps moved does the same with each step where the code has it |
| `Js/Settled.lean`, `Js/SettledSmall.lean` | what is asked of a platform for no one to tell (`Settled`), and what holds between the two programs; the small platform has that too |
| `Js/Paired.lean`, `Js/Follows.lean`, `Js/InOrder.lean` | the proof that it is right: steps, functions, and whole programs from their source |
| `Js/Search.lean`, `Js/Scopes.lean` | find the table the checker is given, and what is said of the scopes around each function; nothing in them needs to be right |
| `Js/Simple.lean` | a lowering of the source that does nothing clever, for the checker to accept; nothing in it needs to be right |
| `Js/Write.lean` | writes what that lowered as bronze's IL, for bronze to compile; nothing in it needs to be right |
| `Js/Source.lean`, `Js/Forms.lean`, `Js/Functions.lean` | read source that bronze wrote out, and write patterns, spread, `for`-`of` and `for`-`in`, default parameters, `super`, classes and `yield*` as the steps the standard has them do |
| `Js/Text.lean`, `Js/Raw.lean`, `Js/Read.lean` | reads the compiled functions bronze writes out, and says what each instruction of its IL is |
| `Js/Rearranged.lean` | which functions `Js/Read.lean` reads otherwise than one instruction after the other, and by which rules |
| `Js/Objects.lean` | objects as the standard has them, and the `Host` they make |
| `Js/Builtins.lean` | a realm, with the built-ins test262's harness and its tests of the language use |
| `Js/Waiting.lean`, `Js/Coroutine.lean` | promises and their jobs, generators, async functions, async generators and async iteration |
| `Js/Program.lean` | functions with their scopes, and scripts that run one after the other |
| `Main.lean` | the program `check` |
| `Test262.lean` | the program `test262` |

```bash
bronze check-source <file.js or folder> --export functions.txt
formal/.lake/build/bin/check functions.txt [--all] [--fn <name>] [--at-least <n>] [--spoil <n>] [--simple] [--write <to>] [--compiled] [--whole] [--programs] [--literal] [--at-least-literal <n>] [--at-least-in-order <n>]
```

`check` runs the proved checker on every function that was written out. It says of each that it is the same as its source, that something in it is not covered, or that it could not be shown to be the same, and how many programs have every function the same, their top level among them. `--spoil <n>` changes the compiled code of every n-th function in one place at a time, and shows which changes are accepted: those that make no difference to any call. `--whole` fails unless every function is the same. `--programs` says only which functions of each program are the same, by their numbers, for changes that `bronze check-source --plant` made before the program was written out ([docs/verification.md](../docs/verification.md)). The last lines say how many of the functions the second and the third checker accept too, and `--literal` where they stop in the others.

Covered: literals, those of objects and arrays too, names, `this`, all operators, assignments, calls and property accesses, optional chains, `delete` of properties, `let`, `const`, `var`, blocks, `if`, the `while`, `do` and `for` loops, `break`, `continue`, labels, `switch`, `return`, `throw`, `try`. Functions may make functions, which use names of the scopes around them, and arrows the `this` around them. Patterns, defaults, rest parameters and spread, `for`-`of` and `for`-`in`, and classes, with fields, private names, accessors and `super`. A function's `arguments`. Generators, async functions and async generators, with `yield*` and `for await`: each is two functions, one that a call runs, which starts the other, its body. Tagged templates, `with`, and `using` and `await using`, of a list of statements and of the head of a loop. A top level that awaits is two functions like those. Not covered: `eval`, `import()`, a `yield*` that something is evaluated before in the same expression, a function that is not strict and writes the name it has in itself, a program of more than one module where one is compiled in more than one place, a class with a field whose value has a name in it that the constructor binds too, a class with something static that is named by a computed key, and calls of the parts of the library that bronze has written in JavaScript.

Of the 17,750 functions of `tests/oracle/cases`, 17,068 are proved the same as their source, 255 have something in them that is not covered, and 427 are not shown to be the same, for many small reasons. Of 1,370 programs 1,044 are the same as a whole.

The second checker accepts 17,017 of the 17,068 as they run, without an object for a function that is called by its name, and each function of 1,042 of the 1,044 programs. A function that a program uses as a value besides does have an object, one that bronze's runtime makes. That one is in both readings, and a call by the function's name is read as a call of it (163 functions have such a call): so of those calls it is trusted, and not proved, that they need no object.

The third checker accepts 17,063 of the 17,068 with each step where the code has it. In those it was looked into for, it refuses that a new function is kept in a scope before something else is evaluated.

Of the 17,068, 16,199 are read one instruction after the other, each for what it does itself, or otherwise only by what the second checker proves of their whole program and the third of them. The other 869 are read by a rule that says more than that, and which is trusted: `check` prints how many are read by each rule, and how many by that one alone. The most used are that a generator is given its prototype as it starts (266), and that the one object of a function that is used as a value is there from where the function is declared (224). Of the 1,044 whole programs, 784 have no function that is read by such a rule.

## A lowering that does nothing clever

`check --simple functions.txt` leaves out what bronze compiled, and lowers each function from its source by `Js/Simple.lean`. That runs the source's machine ahead of time, with registers for its values, and writes down what the machine asks for: so it has no rule for any one form of the language. Each binding has a slot in a record that is made where the source makes its own, and each call looks its function up. The checker is then given what was lowered as it is given bronze's, and `accepted` is what is proved of it: the lowering itself is neither proved nor trusted, and a function it lowers wrongly is not accepted.

Of the 17,750 functions, 17,395 are lowered and proved the same, 4 are lowered and not shown to be the same, and 351 are not lowered: they have something in them that is not covered, or are in a function that has. Of the 1,370 programs 1,343 are the same as a whole. The lowering also says where the source is when each block begins, which only helps to find the table.

bronze can compile a program so that the checker has accepted every function of it:

```bash
bronze build app.js --proved formal/.lake/build/bin/check -o app
```

This gives `check` what bronze lowered. If a function of it is not accepted, or a minute was not enough, the whole program is compiled from what `Js/Simple.lean` lowers, once `check` has accepted that as bronze then has it: the two have a scope's names in different places, so one program is of one of them. If that is not accepted either there is no program, and the build says why. It leaves out the parts of the library that bronze has written in JavaScript, whose calls are not of the source's, and takes no program with a host's globals. Step by step it is:

```bash
bronze check-source app.js --export app.txt
formal/.lake/build/bin/check app.txt --write app.low                       # each function, lowered from its source
bronze check-source app.js --lowered app.low --export app.again.txt        # read into bronze, and written out from there
formal/.lake/build/bin/check app.again.txt --compiled                      # the proved checker, on what bronze then has
bronze build app.js --lowered app.low -o app
```

`Js/Write.lean` writes the lowered functions in the form that bronze writes its own in, and `src/check/js_import.cpp` puts each in the place of the one that bronze compiled, for bronze's IL verifier to pass. Neither is trusted: the last check is of the IL that bronze has after that, and `bronze build --lowered` compiles the same. It says that a program is not lowered if one of its functions is not. What is trusted is what is trusted of bronze's own code: how `Js/Read.lean` reads IL, and what bronze and brass make of IL after it was checked.

To run the programs compiled so is a test of that trust, as they use IL in ways that bronze's own lowering never does. Of 1,368 programs, 1,324 are accepted as bronze has them after it read the simple lowering, with a minute or less for each, and 1,269 of those have an output they should give: 1,251 give it. Of the other 18, 13 differ in the wording of an error or in where it says that it was thrown, since the instructions of the simple lowering have the place of their function. 3 use `arguments.callee`, which bronze's runtime refuses in a function that is given a scope, as here each is. 2 use `eval`, which a program that is built does not have.

## test262 against the definition

```bash
bronze check-source --scripts ../test262/harness ../test262/test/language --export scripts.txt
formal/.lake/build/bin/test262 scripts.txt [--all] [--only <part of a path>] [--at-least <n>]
```

`test262` runs the tests by the definition itself: `Js/Eval.lean` evaluates each function, in the realm of `Js/Builtins.lean`, and no code of bronze's but its parser has a part in it. A test runs strict and not, as its flags say. A body that can stop, of a generator or an async function, is run by the machine of `Js/Machine.lean` up to where it stops: that machine is proved to do what `Js/Eval.lean` says, and what a stop is and how the body goes on is said in `Js/Coroutine.lean`. A test that ends later than its script is judged once no job is left. Tests of modules and of what is no program are left out. A test with syntax that is not written out, or that needs a built-in there is none of, is counted as not covered and never as passed.

Of 35,538 runs of the tests of the language, 32,215 pass, 1 fails, and 3,322 are not covered: 1,577 for `eval`, 859 for an expression of another kind, nearly all `import()`, and the rest mostly for built-ins there are none of here, such as `Function`, `Proxy` and regular expressions. Functions, methods, accessors, closures, `arguments`, parameters with patterns and defaults, destructuring, spread, `for`-`of`, `for`-`in` and `for await`, tagged templates, classes with their fields and private names, generators, async functions and async generators are covered here, beyond what `check` covers. The one that fails is `identifier-resolution/assign-to-global-undefined.js`: whether a name that no scope binds is there is asked when it is assigned to, where the standard asks before the value is evaluated. bronze does as the definition does.

## What is proved

- `J.machine_eval`: for every function of this syntax, host, arguments and state of the world, the machine ends with a result exactly when the definition does, and with the same one, in the same state. So where the definition goes on for ever, so does the machine.
- `accepted`: if the checker (`accept`) accepts a source function and a compiled one, the two agree wherever they are made and whatever they are called with, on every platform, if the scopes around them are what is said of them (`Around`): where compiled code has each binding, and which have a value by then, are never written again, or are always one number. The checker is given a table of pairs of states and advice on what to look at next; the theorem holds whatever those are.
- `program_same`: if every function of a program is accepted, then on every platform a call of any of its functions comes to a result and a state of the platform exactly when the compiled one does. What is said of the scopes around a function is not taken for granted here: the checker accepts a function only if those that it makes are made in such scopes. A platform is any functions there may be for objects, properties and what is built in, and it may call the program's functions as often as it likes with whatever it likes. Two things it does at once, without a throw or a call: it makes the object of a function, and it does what `Js/Operation.lean` calls `plain`, which is making an object or array of values, a private name, a class of its constructor, giving a class a method by a key that is known, finding what a class extends, and naming a function.

- `source_literal`: bronze's compiled code runs the code of a function that it calls by its name, with a scope, and has no object of it. `accept` is given another reading of that code, in which each such function has an object where the source has one. The second checker (`erases`) is given both readings of a function. If each function of a program is accepted by both, then where a call of a function of the source comes to a result, so does the compiled code as it runs, and to the same result and state of the platform but for which object is which. It is said one way only: not that the source comes to a result wherever the compiled code does. More is asked of the platform here than above (`Uniform` in `Js/Real.lean`): that it does the same whichever number an object has, that nothing in it can tell that an object was made which nothing has, and that a call of a function's object is a call of the function. `Js/Uniform.lean` is a platform that has all of it, so it is not asked for in vain; that bronze's runtime has it is trusted.

- `source_in_order` and `called_in_order`: `Js/Read.lean` reads a few steps at another place than compiled code has them, where the source has its own: something new that is given only to the call of a method is made after the method is looked up, a method of one of the language's own objects is looked up when the object is, what a class extends is looked at before its function is made, the `prototype` of a class is read once, and the key of a method is made one before its function. It also leaves out `undefined` at the end of what a function called by its name is given, which is what a parameter without a value has: that is proved of the programs that the second checker accepts. The third checker (`follows`) is given that reading of a function and one with each step where the code has it. If it accepts each function of a program, then where a call of a function of the source comes to a result, so does the code with each step in its place, and to the same but for which object is which; `source_in_order` says so of a program that the second checker accepts too, and `called_in_order` of any other, with an object for each function called by its name. A function that it does not accept can stay as it is read, and the theorem then says that much less of it. More is asked of the platform here (`Settled` in `Js/Settled.lean`): that nothing can tell when something was made that nothing has yet, and that the methods of the language's own objects and the `prototype` of a class are there from the start, never change, and are looked up without anything else happening. The small platform has all of that as well (`Js/SettledSmall.lean`); that bronze's runtime has it is trusted.

No proof uses `sorry` or an axiom of its own; `#print axioms` names Lean's three (`propext`, `Classical.choice`, `Quot.sound`).

## What is trusted

- That `Js/Number.lean`, `Js/Value.lean`, `Js/Operation.lean`, `Js/Syntax.lean` and `Js/Eval.lean` say what ECMA-262 does, `Js/Source.lean` where it writes a form of the language as others, and `Js/Objects.lean`, `Js/Builtins.lean` and `Js/Coroutine.lean` of whole programs, which no proof here is about. test262, above, is the evidence for it.
- Objects, properties and calls are a `Host`: any functions of the world there may be. What is proved holds for all of them, and says nothing of what a property read or a call does.
- That `Js/Il.lean` says what the IL's instructions do, and that a value the IL keeps unboxed is of the type its instruction asks for.
- `+ - * /` and `**` of Numbers are Lean's `Float`, the processor's and the C library's.
- bronze's parser, that a function is written out as it was parsed and lowered (`src/check/js_export.cpp`), and that `Js/Source.lean` and `Js/Read.lean` read it for what it is. A call of `console.log` where nothing can replace `console` is written out as one of printing.
- What bronze's parser writes as other source. A `with` is a block with its object in a constant, and each name in it that may be that object's is a call that asks (`src/parse/with_scope.h`); `for (using x of e)` is a loop whose body declares `x`. Both `check` and test262 are given it after that, so test262 is evidence for it.
- The form in which `check` is given the source, where that is not the one test262 is run on: of classes and their fields, of tagged templates, `Object.defineProperty`, `delete` of a name that nothing binds, and printing. No test of test262 is about that. What is evidence for it is that programs compiled from it, by the simple lowering, give what they should.
- Of a function that is accepted in a program that is not the same as a whole: that the scopes around it are what is said of them. bronze's own comparison (`src/check/js_compare.cpp`) finds that, and the checker sees it only where the function that makes this one is accepted too.
- In a program with a function that the second checker does not accept, how `Js/Read.lean` reads calls by a function's name: as calls of one object that is made where the source makes it, in a slot of a record that only the reading has. So it is trusted there that no code can tell how often such an object was made. That a call gives the function the scope it was made in is compared as it is read (`With.rightScope`), and a function with a call of which that is not seen is not covered.
- That a function declared by a module, which compiled code asks for the one object of (`func.ref`), has that object from where it is declared, and that a call by its name does what a call of that object does. bronze's runtime makes it when it is first asked for, and keeps it. `Js/Read.lean` has it in a slot of the module's record, after those that the code has.
- That a function may be made later than the source makes it, where nothing can have it before. A function that is declared is made as soon as the scope around it is there; one that uses a `let`, a `const` or a class of the same list of statements is made just before the first statement that has its name in it, or that of a function which leads to it, in the source as it is written out and in compiled code as it is read (`src/check/js_later.h`). Nothing can have it, or tell that it was not made, before that. A parameter that the call has nothing for is not passed.
- That a name of the global object and one of the compiler's own functions, which compiled code looks up by two instructions, are read as one operation; `Js/Write.lean` writes the one that finds it.
- That the object of a tagged template is there before its tag is looked at, and is the same each time its place is come to (13.2.8.4). Compiled code asks for it and makes it of two arrays if it is not there yet; that is read as one operation, which knows its texts, where the blocks are seen to do just that (`Code.makesTemplate`).
- That the `prototype` of a class is what it was at first (15.7.14 makes it neither writable nor configurable). In the function that declares a class, whose name is bound to nothing else, `Js/Source.lean` reads it once, as compiled code does.
- That two ways to read a function say the same, where `check` tries one after the other: whether an array pattern says that it closes an iterator that threw, which does nothing, and, in a program that the second checker does not accept, whether an `undefined` that ends a call by a name is one the call was written with.
- Of a function that the third checker does not accept, two orders that `Js/Read.lean` changes, since nothing can tell: a new function, object or array that is given only to the call of a method is made after the method is looked up, and a method of one of the language's own objects, such as `Math`, is looked up when the object is, as bronze has those read-only.
- That going through an array by its index is what its iterator does, where nothing has changed how arrays are gone through, and for a typed array too. The loops and the patterns of compiled functions are written by `Js/Source.lean` as going by index where the platform says that something is such an array, and by the iterator otherwise. test262 is run on loops and patterns that always go by the iterator.
- What of a class `Js/Source.lean` writes otherwise for `check` than for test262: the constructor gives an object its fields and private names itself, a private accessor is two private names whose values are its functions, and an iterator knows whether it is done. Where a `super()` may run after another, or is in an arrow, the first gives the base the object that `new` made and any other makes a new one; and where one is in an arrow, `this` is a variable with a flag that says whether it has its value. `Js/Read.lean` has what a class extends looked at before its constructor is made, as the standard has it; bronze does that just after, which is trusted only of a function that the third checker does not accept.
- That a function which stops goes on where it stopped. `await` and `yield` are operations of the platform here, which give what the function goes on with and how, and until then the platform may do anything. So it is proved of the body of a generator or an async function that it asks for the same, in the same order, as its source whatever it is given; that it is kept in between, and that a call, `next` or a settled promise runs it, is bronze's runtime and brass's coroutines, which no proof here is about. The steps that `Js/Forms.lean` writes for `await`, `yield` and `yield*` are not those that test262 is run on.
- That a function which uses `arguments` is given them before its parameters: an array or the object of them, or, where bronze says that it may be (`argumentsIsCount`), how many there are, if there are no more than it has parameters.
- That an assignment in a class to a name that nothing binds is written out as strict where the function around the class is not. Of a script for test262 it is not, and is as strict as the function.
- That `bronze_raise`, which only functions lowered by `Js/Simple.lean` call, throws an error of the kind and with the message it is given, and that what compiled code compares the removals of a `for`-`in` with (`forin.guard`) is a Number.
- A function's name, length and kind, which are not compared here. bronze's own comparison does that.
- That starting a generator gives it the prototype of its function. `check` sees that compiled code hands on the function's own object, but the step itself is left out of what is compared.
- That no code of the program's can tell an object or array made with what is in it from one made empty and then given each, once their values are there; nor, in a function that has no `this` in it, whether that was made an object. `Js/Source.lean` reads literals and `this` so.
- Lean's kernel, and its compiler, since `check` is a compiled program.

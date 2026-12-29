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

Covered: literals, names, all operators, assignments, calls and property accesses, `let`, `const`, `var`, blocks, `if`, the `while`, `do` and `for` loops, `break`, `continue`, labels, `switch`, `return`, `throw`, `try`. A function's parameters are names. Not covered: functions inside functions, literals of objects and arrays, destructuring, spread, `for`-`of` and `for`-`in`, classes, generators and async functions.

## What is proved

- `J.machine_eval`: for every function of this syntax, host, arguments and state of the world, the machine ends with a result exactly when the definition does, and with the same one, in the same state. So where the definition goes on for ever, so does the machine.

No proof uses `sorry` or an axiom of its own; `#print axioms` names Lean's three (`propext`, `Classical.choice`, `Quot.sound`).

## What is trusted

- That `Js/Number.lean`, `Js/Value.lean`, `Js/Operation.lean`, `Js/Syntax.lean` and `Js/Eval.lean` say what ECMA-262 does.
- Objects, properties and calls are a `Host`: any functions of the world there may be. What is proved holds for all of them, and says nothing of what a property read or a call does.
- `+ - * /` and `**` of Numbers are Lean's `Float`, the processor's and the C library's.
- Lean's kernel.

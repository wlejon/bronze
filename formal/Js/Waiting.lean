/-
What waits in a world: the reactions of promises (27.2.1), the jobs there are to
run, and the bodies of generators and async functions that have stopped.

A body that has stopped is a state of the machine `J`, which `J.machine_eval`
shows does what the definition does.
-/
import Js.Machine
namespace Js

/-- 27.2.1.1 A PromiseCapability Record -/
structure Capability where
  promise : Value
  resolve : Value
  reject : Value
  deriving Repr, Inhabited

inductive Handler where
  | pass                       -- on to the promise that `then` gave
  | call (f : Value)
  | wake (coroutine : Nat)     -- the body that awaits it
  | closed (coroutine : Nat)   -- the async generator that was asked to return (27.6.3.10)
  deriving Repr, Inhabited

/-- 27.2.1.2 PromiseReaction Records, the two of a `then` -/
structure Reaction where
  to : Option Capability
  fulfilled : Handler
  rejected : Handler
  deriving Repr, Inhabited

/-- 27.2.6, a promise's [[PromiseState]] and [[PromiseResult]] -/
inductive PromiseState where
  | pending
  | fulfilled (v : Value)
  | rejected (v : Value)
  deriving Repr, Inhabited

inductive Job where
  | react (r : Reaction) (rejected : Bool) (v : Value)     -- 27.2.2.1
  | adopt (promise thenable next : Value)                  -- 27.2.2.2

inductive CoKind where
  | generator | async | asyncGenerator
  deriving DecidableEq, Repr, Inhabited

inductive CoState where
  | start | yielded | running | done
  deriving DecidableEq, Repr, Inhabited

/-- What a body that has stopped goes on with -/
inductive Sent where
  | begin
  | next (v : Value)
  | throw (v : Value)
  | ret (v : Value)
  deriving Inhabited

/-- The body of a generator or an async function -/
structure Coroutine where
  kind : CoKind
  state : CoState := .start
  at_ : List (Bool × J Value) := []             -- where it is, the innermost first, and whether that is strict: a `yield*` is a body of its own
  result : Capability := default                -- of an async function
  queue : List (Sent × Capability) := []        -- 27.6.3.1, of an async generator
  deriving Inhabited

end Js

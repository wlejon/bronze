/-
What a program with functions does, for any platform: whatever gives objects,
built-ins, input and output, and calls the program's functions as often as it
likes, with whatever it likes.

`defined` is the program as ECMA-262 has it, each call evaluated as Eval.lean
says. `callOf` is one whose functions are run by machines, the compiled ones
among them. A platform sees no difference between the two but in what they do:
it is asked for things, and it calls functions by their numbers.
-/
import Js.JsMachine
import Js.Il
namespace Js

/-- What a platform is asked for -/
inductive Asks where
  | toPrimitive (v : Value) (hint : Hint)
  | instanceOf (a b : Value)
  | has (a b : Value)
  | perform (op : HostOp) (args : List Value)

/-- A step of what a platform does -/
inductive Move (W Q : Type) where
  | done (r : Res Value) (w : W)
  | on (q : Q) (w : W)
  | call (i : Nat) (this : Value) (args : List Value) (w : W) (k : Res Value → Q)   -- the `i`th function that was made is called

structure Platform (W : Type) where
  Q : Type                                          -- where it is in what it does
  ask : Asks → Q
  move : Q → W → Move W Q
  /-- A new error object, of 20.5. -/
  error : ErrorKind → String → W → Value × W
  /-- The object of the `i`th function that is made, whose code is `c` -/
  function : Nat → Nat → W → Nat × W
  /-- What is done at once, without a throw or a call -/
  plain : String → List Value → W → Value × W

/-- A function that was made: which one of the program, and the scope it was made in -/
structure Made where
  code : Nat
  scope : List Value
  deriving Inhabited

structure Full (W : Type) where
  made : Array Made
  rest : W

abbrev St (W : Type) := State (Full W)
abbrev CallOf (W : Type) := Nat → Value → List Value → M (St W) Value

variable {W : Type}

def State.now (s : St W) (w : W) : St W := { s with world := { s.world with rest := w } }

namespace Platform
variable (P : Platform W)

/-- What the platform does until it is done, at most `n` steps -/
def run (call : CallOf W) : Nat → P.Q → M (St W) Value
  | 0, _ => fun _ => none
  | n + 1, q => fun s => match P.move q s.world.rest with
    | .done r w => some (r, s.now w)
    | .on q w => run call n q (s.now w)
    | .call i this args w k => match call i this args (s.now w) with
      | none => none
      | some (r, s) => run call n (k r) s

def makes (c : Nat) (scope : List Value) : M (St W) Value := fun s =>
  let (o, w) := P.function s.world.made.size c s.world.rest
  some (.ok (.obj o true), { s with world := ⟨s.world.made.push ⟨c, scope⟩, w⟩ })

def does (x : String) (args : List Value) : M (St W) Value := fun s =>
  let (v, w) := P.plain x args s.world.rest
  some (.ok v, s.now w)

/-- What is no object, or nothing -/
def noObject (v : Value) : M (St W) Value := if v.tag = .obj then fun _ => none else pure v

/-- The platform as the host of a function's evaluation. One whose ToPrimitive gives an object is taken for one that does not end. -/
def host (call : CallOf W) (n : Nat) : Host (St W) where
  toPrimitive v hint := P.run call n (P.ask (.toPrimitive v hint)) >>= noObject
  primitive v hint w r w' e := by
    simp only [bind, M.bind] at e
    cases q : P.run call n (P.ask (.toPrimitive v hint)) w with
    | none => rw [q] at e; cases e
    | some u =>
      obtain ⟨u, w₁⟩ := u
      rw [q] at e
      cases u with
      | thr _ => cases e
      | ok u =>
        by_cases p : u.tag = .obj
        · simp only [noObject, p, ite_true] at e; cases e
        · simp only [noObject, p, ite_false] at e; cases e; exact p
  error k m s := let (v, w) := P.error k m s.world.rest; (v, s.now w)
  instanceOf a b := P.run call n (P.ask (.instanceOf a b)) >>= fun r => pure (toBoolean r)
  has a b := P.run call n (P.ask (.has a b)) >>= fun r => pure (toBoolean r)
  perform op args := match op with
    | .closure c => P.makes c args
    | .plain x => P.does x args
    | op => P.run call n (P.ask (.perform op args))

/-- The program as ECMA-262 has it: a call of the `i`th function that was made, with calls in it at most `n` deep and no more than so many
steps. What a program does is what it does with enough. -/
def defined (fns : Nat → Option Fn) : Nat → CallOf W
  | 0 => fun _ _ _ _ => none
  | n + 1 => fun i this args s => match s.world.made[i]? with
    | none => none
    | some m => match fns m.code with
      | none => none
      | some f => evalCall (P.host (defined fns n) n) f (m.scope.headD .undef) this args n s

/-- Code that a machine runs -/
structure Coded (S : Type) where
  machine : Machine Value S
  start : List Value → Value → List Value → S

/-- The same of a program whose functions machines run -/
def callOf {S : Type} (code : Nat → Option (Coded S)) : Nat → CallOf W
  | 0 => fun _ _ _ _ => none
  | n + 1 => fun i this args s => match s.world.made[i]? with
    | none => none
    | some m => match code m.code with
      | none => none
      | some c => c.machine.run (P.host (callOf code n) n) n (c.start m.scope this args) s

end Platform

def sourceCode (fns : Nat → Option Fn) (i : Nat) : Option (Platform.Coded (J Value)) :=
  (fns i).map fun f => ⟨J.machine f.strict, fun scope this args => J.start f (scope.headD .undef) (entryCells f this args)⟩

def compiledCode (ils : Nat → Option Il.Func) (i : Nat) : Option (Platform.Coded (Il.I Value)) :=
  (ils i).map fun il => ⟨Il.machine il, fun scope this args => Il.start il (Il.passed il scope this args)⟩

end Js

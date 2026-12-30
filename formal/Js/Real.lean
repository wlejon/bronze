/-
What a program's real compiled code does on a platform: that which has calls by
a function's name, which run its code with a scope and ask nobody for its
object.

And what is asked of a platform for that to be the same as a program that makes
the object and calls it (`Uniform`): that it does not matter which object is
which, that no one can tell an object was made that nothing has, and that a call
of a function's object is a call of the function (10.2.1).
-/
import Js.Renamed
namespace Js

variable {W : Type}

namespace Platform
variable (P : Platform W)

/-- What runs the code of a function with the scopes it is given: which function, the scopes, `this` and the arguments -/
abbrev CodeOf (W : Type) := Nat → List Value → Value → List Value → M (St W) Value

/-- The platform as the host of compiled code, which may run the code of another function itself -/
def realHost (code : CodeOf W) (call : CallOf W) (n : Nat) : Host (St W) :=
  { P.host call n with
    perform := fun op args => match op, args with
      | .direct g, env :: module :: this :: args => code g [env, module] this args
      | op, args => (P.host call n).perform op args }

/-- What the code of a function does, with calls in it at most so many deep -/
def codeOf {S : Type} (code : Nat → Option (Coded S)) : Nat → CodeOf W
  | 0 => fun _ _ _ _ _ => none
  | n + 1 => fun g scope this args s => match code g with
    | none => none
    | some c =>
      c.machine.run (P.realHost (codeOf code n) (fun i this args s => match s.world.made[i]? with
        | none => none
        | some m => codeOf code n m.code m.scope this args s) n) n (c.start scope this args) s

/-- A call of the `i`th function that was made -/
def realCall {S : Type} (code : Nat → Option (Coded S)) (n : Nat) : CallOf W := fun i this args s => match s.world.made[i]? with
  | none => none
  | some m => P.codeOf code n m.code m.scope this args s

theorem codeOf_succ {S : Type} (code : Nat → Option (Coded S)) (n g : Nat) (scope : List Value) (this : Value) (args : List Value) (s : St W) :
    P.codeOf code (n + 1) g scope this args s = match code g with
      | none => none
      | some c => c.machine.run (P.realHost (P.codeOf code n) (P.realCall code n) n) n (c.start scope this args) s := rfl

end Platform

/-- What the platform has after a step -/
def Move.world {Q : Type} : Move W Q → W
  | .done _ w | .on _ w | .call _ _ _ w _ => w

/-- `w'` is what the platform may have some time after it had `w`, by whatever it does. -/
inductive Platform.Later (P : Platform W) (w : W) : W → Prop
  | refl : P.Later w w
  | move {w'} (q : P.Q) : P.Later w w' → P.Later w (P.move q w').world
  | error {w'} (k : ErrorKind) (m : String) : P.Later w w' → P.Later w (P.error k m w').2
  | plain {w'} (x : String) (args : List Value) : P.Later w w' → P.Later w (P.plain x args w').2
  | function {w'} (i c : Nat) : P.Later w w' → P.Later w (P.function i c w').2

theorem Platform.Later.trans {P : Platform W} {u v w : W} (a : P.Later u v) (b : P.Later v w) : P.Later u w := by
  induction b with
  | refl => exact a
  | move q _ h => exact .move q h
  | error k m _ h => exact .error k m h
  | plain x args _ h => exact .plain x args h
  | function i c _ h => exact .function i c h

/-- Which object, and which function that was made, of one program is which of another -/
structure Names where
  ren : Renaming
  fn : Nat → Nat → Prop

def Names.Le (π π' : Names) : Prop := π.ren.Le π'.ren ∧ ∀ i j, π.fn i j → π'.fn i j

theorem Names.Le.refl (π : Names) : π.Le π := ⟨.refl _, fun _ _ => id⟩
theorem Names.Le.trans {π π' π'' : Names} (a : π.Le π') (b : π'.Le π'') : π.Le π'' := ⟨a.1.trans b.1, fun i j h => b.2 i j (a.2 i j h)⟩

/-- No function and no record is new. -/
def Names.Keeps (π π' : Names) : Prop := (∀ i j, π'.fn i j ↔ π.fn i j) ∧ ∀ a b, π'.ren.rec_ a b ↔ π.ren.rec_ a b

def likeRes (π : Names) : Res Value → Res Value → Prop := LikeRes π.ren.same π.ren

def likeAsks (π : Names) : Asks → Asks → Prop
  | .toPrimitive v h, .toPrimitive v' h' => π.ren.same v v' ∧ h = h'
  | .instanceOf a b, .instanceOf a' b' | .has a b, .has a' b' => π.ren.same a a' ∧ π.ren.same b b'
  | .perform op args, .perform op' args' => op = op' ∧ π.ren.all args args'
  | _, _ => False

/-- What is asked of a platform. `W` is what it has, and `Alike` says when two of those are the same but for which object is which, and for
objects that only one of them has and that nothing in it refers to. `named` is the functions that compiled code calls by their names. -/
structure Uniform (P : Platform W) (named : Nat → Prop) where
  Alike : Names → W → W → Prop
  AlikeQ : Names → P.Q → P.Q → Prop
  /-- The object `o` is that of the function that was made `i`th, for good. -/
  Is : W → Nat → Nat → Prop
  grows : ∀ {π π' q q'}, π.Le π' → AlikeQ π q q' → AlikeQ π' q q'
  /-- Records are none of the platform's business. -/
  records : ∀ {π π' w w'}, π.Le π' → (∀ a b, π'.ren.obj a b ↔ π.ren.obj a b) → (∀ i j, π'.fn i j ↔ π.fn i j) → Alike π w w' → Alike π' w w'
  ask : ∀ {π a a'}, likeAsks π a a' → AlikeQ π (P.ask a) (P.ask a')
  /-- What it does, it does alike. -/
  move : ∀ {π w w' q q'}, Alike π w w' → AlikeQ π q q' → ∃ π', π.Le π' ∧ π.Keeps π' ∧ match P.move q w, P.move q' w' with
    | .done r w, .done r' w' => likeRes π' r r' ∧ Alike π' w w'
    | .on q w, .on q' w' => AlikeQ π' q q' ∧ Alike π' w w'
    | .call i this args w k, .call i' this' args' w' k' => π'.fn i i' ∧ π'.ren.same this this' ∧ π'.ren.all args args' ∧ Alike π' w w' ∧
        ∀ π'' r r', π'.Le π'' → likeRes π'' r r' → AlikeQ π'' (k r) (k' r')
    | _, _ => False
  error : ∀ {π w w'} (k : ErrorKind) (m : String), Alike π w w' → ∃ π', π.Le π' ∧ π.Keeps π' ∧
    π'.ren.same (P.error k m w).1 (P.error k m w').1 ∧ Alike π' (P.error k m w).2 (P.error k m w').2
  plain : ∀ {π w w' args args'} (x : String), Alike π w w' → π.ren.all args args' → ∃ π', π.Le π' ∧ π.Keeps π' ∧
    π'.ren.same (P.plain x args w).1 (P.plain x args' w').1 ∧ Alike π' (P.plain x args w).2 (P.plain x args' w').2
  /-- Both make a function. The numbers are new, so nothing else is called so. -/
  function : ∀ {π w w' i i'} (c : Nat), Alike π w w' → (∀ j, ¬π.fn i j) → (∀ j, ¬π.fn j i') → ∃ π', π.Le π' ∧
    (∀ j j', π'.fn j j' ↔ π.fn j j' ∨ (j = i ∧ j' = i')) ∧ (∀ a b, π'.ren.rec_ a b ↔ π.ren.rec_ a b) ∧
    π'.ren.obj (P.function i c w).1 (P.function i' c w').1 ∧ Alike π' (P.function i c w).2 (P.function i' c w').2
  /-- Only one makes a function: the other cannot tell. -/
  unseen : ∀ {π w w'} (i c : Nat), Alike π w w' → Alike π (P.function i c w).2 w'
  /-- The object of a function that is called by its name, and stays that -/
  is : ∀ {c} (i : Nat) (w : W), named c → Is (P.function i c w).2 (P.function i c w).1 i
  is_move : ∀ {w o i} (q : P.Q), Is w o i → match P.move q w with
    | .done _ w => Is w o i
    | .on _ w => Is w o i
    | .call _ _ _ w _ => Is w o i
  is_error : ∀ {w o i} (k : ErrorKind) (m : String), Is w o i → Is (P.error k m w).2 o i
  is_plain : ∀ {w o i} (x : String) (args : List Value), Is w o i → Is (P.plain x args w).2 o i
  is_function : ∀ {w o i} (j c : Nat), Is w o i → Is (P.function j c w).2 o i
  /-- A call of it is a call of the function, and nothing else. -/
  call : ∀ {w o i} (this : Value) (args : List Value), Is w o i → ∃ k,
    P.move (P.ask (.perform .call (.obj o true :: this :: args))) w = .call i this args w k ∧ ∀ r w, P.move (k r) w = .done r w

theorem Uniform.is_later {P : Platform W} {named : Nat → Prop} (U : Uniform P named) {w w' : W} {o i : Nat} (l : P.Later w w') (h : U.Is w o i) : U.Is w' o i := by
  induction l with
  | refl => exact h
  | @move w' q _ h => have := U.is_move q h; cases e : P.move q w' <;> (rw [e] at this; exact this)
  | error k m _ h => exact U.is_error k m h
  | plain x args _ h => exact U.is_plain x args h
  | function i c _ h => exact U.is_function i c h

end Js

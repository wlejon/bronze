/-
From the source to the compiled code as it is, in which a function that is
called by its name has no object: what `accept` and `erases` say together of a
whole program (`source_literal`).
-/
import Js.Accept
import Js.Erased
namespace Js.Erase
open Il

variable {W : Type} {P : Platform W} {lay : Nat → Option Layout}

/-- Before anything is run there is one function, the program's top level, and no record. -/
theorem Good.begin {U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true} {g : Nat} {l : Layout} (hl : lay g = some l) (t : Sound l) (top : l.top = true)
    {π : Names} {w w' : W} (al : U.Alike π w w') (fn : ∀ i j, π.fn i j → i = 0 ∧ j = 0) (rc : ∀ i j, ¬π.ren.rec_ i j) :
    Good lay U ⟨π, fun _ => none, fun i => (#[⟨g, [.undef, .undef]⟩] : Array Made)[i]?, fun _ => none⟩ ⟨#[], ⟨#[⟨g, [.undef, .undef]⟩], w⟩⟩ ⟨#[], ⟨#[⟨g, [.undef, .undef]⟩], w'⟩⟩ where
  rest := al
  par _ := rfl
  made _ := rfl
  recs i j h := (rc i j h).elim
  homes _ _ _ h := by cases h
  fns i j h := by
    obtain ⟨rfl, rfl⟩ := fn i j h
    exact ⟨g, l, .undef, .undef, .undef, .undef, rfl, rfl, hl, ⟨fun _ => rfl, fun h => (by rw [top] at h; cases h), fun _ => ⟨rfl, rfl⟩, fun q hq => by rw [(t.top top).2] at hq; cases hq⟩⟩

/-- A program, the reading of its compiled code that has an object for every function (`ils₁`), and the code as it is (`ils₂`). If each function
is accepted by both checkers, then on every platform on which no one can tell that an object was made that nothing has, a call of a function of the
source that comes to a result does so in the compiled code, with enough steps, and to the same but for which object is which. -/
theorem source_literal {spec : Nat → Option Around} {fns : Nat → Option Fn} {ils₁ ils₂ : Nat → Option Il.Func}
    (U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true)
    (each : ∀ i s, spec i = some s → match fns i, ils₁ i with
      | some f, some il => (∃ tab policy fuel, accept spec f il s tab policy fuel = true) ∨ Agrees W spec f il s
      | none, none => True
      | _, _ => False)
    (second : Literal lay ils₁ ils₂)
    {β : List Link} {a b c : St W} {x : Known} (g : Js.Good spec β a b) (gd : Good lay U x b c) {i j : Nat} (hi : x.names.fn i j)
    {this this' : Value} {args args' : List Value} (st : x.names.ren.same this this') (sa : x.names.ren.all args args') {n : Nat} {r : Res Value} {a' : St W}
    (h : P.defined fns n i this args a = some (r, a')) :
    ∃ π r' c' N, (∀ n, N ≤ n → P.realCall (compiledCode ils₂) n j this' args' c = some (r', c')) ∧ x.names.Le π ∧ likeRes π r r' ∧ U.Alike π a'.world.rest c'.world.rest := by
  obtain ⟨m, b', e, w⟩ := (program_same P each g i this args r a'.world.rest).1 ⟨n, a', h, rfl⟩
  obtain ⟨f, l, v, γ, v', μ, e₁, e₂, hl, sc⟩ := gd.fns i j hi
  cases m with
  | zero => cases e
  | succ m =>
    rw [callOf_ran e₁] at e
    obtain ⟨y, r', c', N, p, q, g', le⟩ := runs second m gd hl sc st sa r b' e
    exact ⟨y.names, r', c', N, fun n hn => by simp only [Platform.realCall, e₂]; exact p n hn, le.names, q, by rw [← w]; exact g'.rest⟩

end Js.Erase

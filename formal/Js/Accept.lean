/-
What it means that a function is accepted (`accepted`): called with whatever
arguments in whatever world, the function as ECMA-262 has it evaluated and the
compiled function end alike, with one result in one state of the world, or
neither ends.
-/
import Js.Check
import Js.JsMachine
namespace Js

/-- `entryCells` of any kind of value -/
def entryOf {V : Type} [Lit V] (f : Fn) (this : V) (args : List V) : List (Key × Cell V) :=
  (f.params.zipIdx.map fun (x, i) => (Key.name x, (⟨some (args[i]?.getD (lit .undef)), false⟩ : Cell V))).reverse ++
    ((.name "this", ⟨some this, true⟩) ::
      (((varsOf f.body).filter fun x => !f.params.contains x).map fun x => (.name x, ⟨some (lit .undef), false⟩)))

theorem entryOf_value (f : Fn) (this : Value) (args : List Value) : entryOf f this args = entryCells f this args := rfl

theorem entryOf_map {V V' : Type} [Lit V] [Lit V'] {g : V → V'} (hg : ∀ v, g (lit v) = lit v) (f : Fn) (this : V) (args : List V) :
    mapCells g (entryOf f this args) = entryOf f (g this) (args.map g) := by
  simp only [entryOf, mapCells, List.map_append, List.map_reverse, List.map_cons, List.map_map]
  congr 1
  · congr 2; funext p
    simp only [Function.comp, Cell.map, Option.map_some, List.getElem?_map]
    cases args[p.2]? <;> simp [hg]
  · congr 1; congr 1; funext x; simp [Cell.map, hg]

/-- The arguments a function of `p` parameters is given -/
def given (p : Nat) (args : List Value) : List Value := (List.range p).map fun i => args.getD i .undef

theorem given_get (p : Nat) (args : List Value) {i : Nat} (l : i < p) : (given p args)[i]? = some (args.getD i .undef) := by
  simp [given, l]

theorem entry_given (f : Fn) (this : Value) (args : List Value) : entryCells f this (given f.params.length args) = entryCells f this args := by
  unfold entryCells
  congr 2
  apply List.map_congr_left
  intro ⟨x, i⟩ m
  have l : i < f.params.length := by
    have := List.mem_zipIdx m
    omega
  simp only [given_get _ _ l, Option.getD_some, List.getD_eq_getElem?_getD]

/-- The pair of states a call begins in: a symbol for each argument, and one for `this` -/
def beginning (f : Fn) (il : Il.Func) : Conf where
  K := Array.replicate (f.params.length + 1) anyTag
  facts := []
  a := ⟨J.start f (lit .undef) (entryOf f (.sym f.params.length) ((List.range f.params.length).map .sym)), []⟩
  b := ⟨Il.start il (Il.passed il (.sym f.params.length) ((List.range f.params.length).map .sym)), []⟩

def accept (f : Fn) (il : Il.Func) (tab : Array Conf) (policy : Policy) (fuel : Nat) : Bool :=
  il.params.length = (if il.this then f.params.length + 1 else f.params.length) &&
  (match tab[0]? with
    | some e => e.covers ((Array.range (f.params.length + 1)).map .sym) (beginning f il)
    | none => false) &&
  tab.all fun e => e.closed && explore (Js₁ f.strict) (Il₂ il) tab policy fuel false false e

theorem carries_js (strict : Bool) : Carries (Js₁ strict) (J.machine strict) J.map where
  step ρ s := J.step_map (T.eval_lit ρ) strict s
  deliver _ _ _ := rfl
  raise _ _ _ := rfl

theorem carries_il (il : Il.Func) : Carries (Il₂ il) (Il.machine il) Il.I.map where
  step ρ s := Il.step_map (T.eval_lit ρ) il s
  deliver _ s v := Il.deliver_map il s v
  raise _ _ _ := rfl

theorem start_map {g : T → Value} (hg : ∀ v, g (lit v) = lit v) (il : Il.Func) (args : List T) :
    (Il.start il args).map g = Il.start il (args.map g) := by
  simp only [Il.start, Il.I.map, Il.Ctl.map, ← Il.setAll_map, List.map_replicate, List.map_map, hg]
  congr 2
  apply List.map_congr_left
  intro i _
  simp only [Function.comp, List.getD_eq_getElem?_getD, List.getElem?_map]
  cases args[i]? <;> simp [hg]

theorem store_nil (ρ : Valuation) (recs : Array Rec) : StoreOk ρ [] recs :=
  ⟨(fun _ m => nomatch m), (fun _ m => nomatch m)⟩

/-- A compiled function takes no more arguments than it has parameters for. -/
theorem start_given (il : Il.Func) (n : Nat) (p : il.params.length = if il.this then n + 1 else n) (this : Value) (args : List Value) :
    Il.start il (Il.passed il this (given n args)) = Il.start il (Il.passed il this args) := by
  simp only [Il.start]
  congr 2
  apply List.map_congr_left
  intro i m
  have l := List.mem_range.1 m
  rw [p] at l
  unfold Il.passed
  cases q : il.this with
  | false =>
    rw [q] at l
    simp only [Bool.false_eq_true, ite_false, List.getD_eq_getElem?_getD] at l ⊢
    rw [given_get _ _ l, Option.getD_some, List.getD_eq_getElem?_getD]
    rfl
  | true =>
    rw [q] at l
    simp only [ite_true] at l ⊢
    cases i with
    | zero => rfl
    | succ i =>
      simp only [List.getD_eq_getElem?_getD, List.getElem?_cons_succ]
      rw [given_get _ _ (by omega), Option.getD_some, List.getD_eq_getElem?_getD]
      rfl

theorem beginning_ok (f : Fn) (il : Il.Func) (p : il.params.length = if il.this then f.params.length + 1 else f.params.length) (this : Value)
    (args : List Value) (r₁ r₂ : Array Rec) :
    ∃ ρ, ConfOk ρ (beginning f il) (J.start f .undef (entryCells f this args)) r₁ (Il.start il (Il.passed il this args)) r₂ := by
  refine ⟨fun i => if i < f.params.length then args.getD i .undef else this, ?_, ?_, ?_, ?_⟩
  · intro i t e
    simp only [beginning, Array.getElem?_replicate] at e
    split at e
    · cases e; exact mem_anyTag _
    · cases e
  · intro _ _ f m; cases m
  · intro ρ' a
    have syms : ((List.range f.params.length).map T.sym).map (T.eval ρ') = given f.params.length args := by
      simp only [given, List.map_map]
      apply List.map_congr_left
      intro i m
      have l := List.mem_range.1 m
      simp only [Function.comp, T.eval]
      rw [a i (by simp [beginning]; omega)]
      simp only [l, ite_true]
    have self : ρ' f.params.length = this := by
      rw [a _ (by simp [beginning])]; simp
    refine ⟨?_, store_nil _ _⟩
    simp only [beginning, J.start, J.map, Ctl.map, List.map_nil, entryOf_map (T.eval_lit ρ'), syms, T.eval, self, entryOf_value, entry_given]
    rfl
  · intro ρ' a
    have syms : ((List.range f.params.length).map T.sym).map (T.eval ρ') = given f.params.length args := by
      simp only [given, List.map_map]
      apply List.map_congr_left
      intro i m
      have l := List.mem_range.1 m
      simp only [Function.comp, T.eval]
      rw [a i (by simp [beginning]; omega)]
      simp only [l, ite_true]
    have self : ρ' f.params.length = this := by
      rw [a _ (by simp [beginning])]; simp
    have each : ∀ (x : T) (xs : List T), (Il.passed il x xs).map (T.eval ρ') = Il.passed il (x.eval ρ') (xs.map (T.eval ρ')) := by
      intro x xs; unfold Il.passed; split <;> rfl
    refine ⟨?_, store_nil _ _⟩
    simp only [beginning]
    rw [start_map (T.eval_lit ρ'), each, syms]
    simp only [T.eval, self]
    exact start_given il _ p this args

/-- An accepted function and what it was compiled to: for every host, every `this`, every arguments and every state of the world, the
evaluation ECMA-262 has of the call comes to a result, a value or a throw, and a state of the world, exactly when the compiled function
comes to it. The function is one no scope of the program is around. -/
theorem accepted {f : Fn} {il : Il.Func} {tab : Array Conf} {policy : Policy} {fuel : Nat} (ok : accept f il tab policy fuel = true)
    {W : Type} (h : Host W) (this : Value) (args : List Value) (w : W) (r₁ r₂ : Array Rec) (r : Res Value) (w' : W) :
    (∃ n recs, evalCall h.lift f .undef this args n ⟨r₁, w⟩ = some (r, ⟨recs, w'⟩)) ↔
      ∃ n recs, (Il.machine il).run h.lift n (Il.start il (Il.passed il this args)) ⟨r₂, w⟩ = some (r, ⟨recs, w'⟩) := by
  simp only [accept, Bool.and_eq_true, decide_eq_true_eq, Array.all_eq_true_iff_forall_mem] at ok
  obtain ⟨⟨p, first⟩, all⟩ := ok
  have table : Table (Js₁ f.strict) (Il₂ il) tab policy fuel := fun e m => all e m
  have inTable : InTable tab (J.start f .undef (entryCells f this args)) r₁ (Il.start il (Il.passed il this args)) r₂ := by
    split at first
    · next e q =>
      have m := Array.mem_of_getElem? q
      obtain ⟨ρ, o⟩ := beginning_ok f il p this args r₁ r₂
      exact ⟨e, m, _, conf_covers (table e m).1 first o⟩
    · cases first
  have ends := table_ok (carries_js f.strict) (carries_il il) h table (w₁ := ⟨r₁, w⟩) (w₂ := ⟨r₂, w⟩) inTable rfl r w'
  rw [← ends]
  constructor
  · rintro ⟨n, recs, e⟩
    obtain ⟨k, e⟩ := (J.machine_eval h.lift f .undef this args ⟨r₁, w⟩ _).1 ⟨n, e⟩
    exact ⟨k, recs, e⟩
  · rintro ⟨n, recs, e⟩
    obtain ⟨k, e⟩ := (J.machine_eval h.lift f .undef this args ⟨r₁, w⟩ _).2 ⟨n, e⟩
    exact ⟨k, recs, e⟩

end Js

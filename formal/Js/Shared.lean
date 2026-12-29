/-
Bindings that functions share. The source has a binding in the record of a
scope, by its name; compiled code has it in a slot of a record of its own, or
has none and takes it for the number it always is. A `Link` says which is which.

`shares` is what holds between the two programs whenever the platform is asked
for something: linked bindings have the same value, and functions made alike
reach linked bindings alike (`Captures`). What a call may do meanwhile to what
was there before it is little (`Frame`): it writes no binding that is not
linked, gives none its first value, and leaves a `fixed` one as it is.
-/
import Js.Simulate
namespace Js

abbrev Loc := Nat × Key

def cellAt (recs : Array Rec) (l : Loc) : Option (Cell Value) := recs[l.1]?.bind fun r => cellOf r.cells l.2

/-- What functions take for granted of a binding they share -/
structure Flags where
  init : Bool               -- it has a value whenever another function runs
  fixed : Bool              -- what value it has, once it has one, never changes
  constant : Bool           -- it is a `const`
  number : Option Num       -- the value it has if it has one
  deriving DecidableEq, Repr, Inhabited

structure Link where
  left : Loc
  right : Option Loc
  flags : Flags

/-- The two sides of a linked binding agree. -/
def Holds (r₁ r₂ : Array Rec) (l : Link) : Prop :=
  ∃ c, cellAt r₁ l.left = some c ∧ c.constant = l.flags.constant ∧ (∀ q, l.right = some q → cellAt r₂ q = some ⟨c.value, false⟩) ∧
    (l.flags.init = true → c.value.isSome = true) ∧ ∀ n, l.flags.number = some n → ∀ v, c.value = some v → v = .num n

/-! ## Records later on -/

/-- The records there were are there still, with the same bindings. -/
def Grown (r r' : Array Rec) : Prop :=
  ∀ (a : Nat) (x : Rec), r[a]? = some x → ∃ x' : Rec, r'[a]? = some x' ∧ x'.parent = x.parent ∧
    ∀ k, (cellOf x'.cells k).map (·.constant) = (cellOf x.cells k).map (·.constant)

theorem Grown.refl (r : Array Rec) : Grown r r := fun _ x e => ⟨x, e, rfl, fun _ => rfl⟩
theorem Grown.trans {a b c : Array Rec} (x : Grown a b) (y : Grown b c) : Grown a c := by
  intro i r e
  obtain ⟨r₁, e₁, p₁, k₁⟩ := x i r e
  obtain ⟨r₂, e₂, p₂, k₂⟩ := y i r₁ e₁
  exact ⟨r₂, e₂, p₂.trans p₁, fun k => (k₂ k).trans (k₁ k)⟩

theorem got_lt {α : Type} {a : Array α} {i : Nat} {x : α} (e : a[i]? = some x) : i < a.size := by
  rcases Nat.lt_or_ge i a.size with l | l
  · exact l
  · rw [Array.getElem?_eq_none l] at e; cases e

theorem Grown.size {r r' : Array Rec} (g : Grown r r') : r.size ≤ r'.size := by
  rcases Nat.lt_or_ge r'.size r.size with l | l
  · obtain ⟨x', e, _⟩ := g r'.size _ (Array.getElem?_eq_getElem l)
    exact absurd (got_lt e) (Nat.lt_irrefl _)
  · exact l

theorem cellAt_lt {r : Array Rec} {l : Loc} {c : Cell Value} (e : cellAt r l = some c) : l.1 < r.size := by
  unfold cellAt at e
  cases q : r[l.1]? with
  | none => rw [q] at e; cases e
  | some x => exact got_lt q

theorem Grown.cell {r r' : Array Rec} (g : Grown r r') {l : Loc} {c : Cell Value} (e : cellAt r l = some c) :
    ∃ c', cellAt r' l = some c' ∧ c'.constant = c.constant := by
  unfold cellAt at e ⊢
  cases q : r[l.1]? with
  | none => rw [q] at e; cases e
  | some x =>
    rw [q] at e
    simp only [Option.bind_some] at e
    obtain ⟨x', e', _, k⟩ := g l.1 x q
    have k := k l.2
    rw [e] at k
    cases q' : cellOf x'.cells l.2 with
    | none => rw [q'] at k; cases k
    | some c' => rw [q'] at k; simp at k; exact ⟨c', by rw [e']; exact q', k⟩

/-- Where a name is found from a scope out: in this record, or in none -/
inductive Finds (recs : Array Rec) (k : Key) : Value → Option Nat → Prop where
  | nowhere {v} (h : ∀ a, v ≠ .record a) : Finds recs k v none
  | here {a r} (e : recs[a]? = some r) (h : (cellOf r.cells k).isSome = true) : Finds recs k (.record a) (some a)
  | out {a r u} (e : recs[a]? = some r) (h : (cellOf r.cells k).isSome = false) (l : ∀ b, r.parent = .record b → b < a)
      (f : Finds recs k r.parent u) : Finds recs k (.record a) u

theorem Finds.grown {r r' : Array Rec} (g : Grown r r') {k : Key} {v : Value} {u : Option Nat} (f : Finds r k v u) : Finds r' k v u := by
  have some_iff : ∀ {x x' : Rec}, (cellOf x'.cells k).map (·.constant) = (cellOf x.cells k).map (·.constant) →
      (cellOf x'.cells k).isSome = (cellOf x.cells k).isSome := by
    intro x x' e; have := congrArg Option.isSome e; simpa using this
  induction f with
  | nowhere h => exact .nowhere h
  | here e h => obtain ⟨x', e', _, k⟩ := g _ _ e; exact .here e' (by rw [some_iff (k _)]; exact h)
  | out e h l _ ih =>
    obtain ⟨x', e', p, k⟩ := g _ _ e
    exact .out e' (by rw [some_iff (k _)]; exact h) (by rw [p]; exact l) (by rw [p]; exact ih)

theorem Finds.resolve {recs : Array Rec} {k : Key} {v : Value} {u : Option Nat} (f : Finds recs k v u) :
    ∀ n, (∀ b, v = .record b → b < n) → resolveIn recs k n v = u := by
  induction f with
  | nowhere h =>
    intro n _
    cases n with
    | zero => rfl
    | succ n => rename_i w _; cases w <;> first | rfl | exact absurd rfl (h _)
  | here e h =>
    intro n l
    obtain ⟨n, rfl⟩ : ∃ j, n = j + 1 := ⟨n - 1, by have := l _ rfl; omega⟩
    simp only [resolveIn, e, h, ite_true]
  | out e h l _ ih =>
    intro n m
    have := m _ rfl
    obtain ⟨n, rfl⟩ : ∃ j, n = j + 1 := ⟨n - 1, by omega⟩
    simp only [resolveIn, e, h, Bool.false_eq_true, ite_false]
    exact ih n fun b eb => by have := l b eb; omega

/-- From the scope out, all of them, it is found as the evaluator finds it. -/
theorem Finds.all {recs : Array Rec} {k : Key} {v : Value} {u : Option Nat} (f : Finds recs k v u) : resolveIn recs k recs.size v = u := by
  refine f.resolve _ fun b eb => ?_
  subst eb
  cases f with
  | nowhere h => exact absurd rfl (h b)
  | here e _ => exact got_lt e
  | out e _ _ _ => exact got_lt e

theorem Finds.there {recs : Array Rec} {k : Key} {v : Value} {a : Nat} (f : Finds recs k v (some a)) : ∃ c, cellAt recs (a, k) = some c := by
  generalize h : some a = u at f
  induction f with
  | nowhere _ => cases h
  | here e q => cases h; obtain ⟨c, q⟩ := Option.isSome_iff_exists.1 q; exact ⟨c, by simp only [cellAt, e]; exact q⟩
  | out _ _ _ _ ih => exact ih h

/-- The record so many out from a scope -/
inductive Up (recs : Array Rec) : Nat → Value → Nat → Prop where
  | here {a r} (e : recs[a]? = some r) : Up recs 0 (.record a) a
  | out {n a r b} (e : recs[a]? = some r) (l : ∀ b, r.parent = .record b → b < a) (u : Up recs n r.parent b) : Up recs (n + 1) (.record a) b

theorem Up.grown {r r' : Array Rec} (g : Grown r r') {n : Nat} {v : Value} {b : Nat} (u : Up r n v b) : Up r' n v b := by
  induction u with
  | here e => obtain ⟨_, e', _⟩ := g _ _ e; exact .here e'
  | out e l _ ih => obtain ⟨_, e', p, _⟩ := g _ _ e; exact .out e' (by rw [p]; exact l) (by rw [p]; exact ih)

/-! ## What functions reach -/

/-- Where compiled code has a binding of a scope around it -/
structure Place where
  ofModule : Bool           -- from the module's record out, not from the one it was made in
  up : Nat
  slot : Nat
  deriving DecidableEq, Repr, Inhabited

structure Outer where
  name : String
  place : Option Place
  flags : Flags
  deriving DecidableEq, Repr, Inhabited

/-- What a function reaches of the scopes around it, and how -/
structure Around where
  inside : Bool                 -- whether there is a scope around it
  outers : List Outer
  absent : List String          -- the names it has that no scope around it binds
  depth : Option Nat            -- how many records out from the one it was made in there are, that it goes by
  ofModule : Option Nat         -- the same of the module's
  deriving DecidableEq, Repr, Inhabited

/-- The scopes a function was made in, in the source and in compiled code, are what `s` says. -/
structure Captures (s : Around) (β : List Link) (r₁ r₂ : Array Rec) (m₁ m₂ : List Value) : Prop where
  scope : ∃ v, m₁ = [v] ∧ (s.inside = true → ∃ (a : Nat) (x : Rec), v = .record a ∧ r₁[a]? = some x) ∧ (s.inside = false → v = .undef) ∧
    (∀ x ∈ s.absent, Finds r₁ (.name x) v none) ∧
    ∃ e m, m₂ = [e, m] ∧ (∀ d, s.depth = some d → ∃ b, Up r₂ d e b) ∧ (∀ d, s.ofModule = some d → ∃ b, Up r₂ d m b) ∧
      ∀ o ∈ s.outers, ∃ a, Finds r₁ (.name o.name) v (some a) ∧ ∃ l ∈ β, l.left = (a, .name o.name) ∧ l.flags = o.flags ∧
        match o.place with
        | none => l.right = none
        | some p => ∃ b, Up r₂ p.up (if p.ofModule then m else e) b ∧ l.right = some (b, .slot p.slot)

theorem Captures.grown {s : Around} {β β' : List Link} {r₁ r₂ r₁' r₂' : Array Rec} {m₁ m₂ : List Value} (c : Captures s β r₁ r₂ m₁ m₂)
    (sub : ∀ l ∈ β, l ∈ β') (g₁ : Grown r₁ r₁') (g₂ : Grown r₂ r₂') : Captures s β' r₁' r₂' m₁ m₂ := by
  obtain ⟨v, e₁, i, i', ab, e, m, e₂, d, dm, os⟩ := c
  refine ⟨v, e₁, fun t => ?_, i', fun x q => (ab x q).grown g₁, e, m, e₂, fun n q => ?_, fun n q => ?_, fun o q => ?_⟩
  · obtain ⟨a, x, ea, er⟩ := i t
    obtain ⟨x', er', _⟩ := g₁ _ _ er
    exact ⟨a, x', ea, er'⟩
  · obtain ⟨b, u⟩ := d n q; exact ⟨b, u.grown g₂⟩
  · obtain ⟨b, u⟩ := dm n q; exact ⟨b, u.grown g₂⟩
  · obtain ⟨a, f, l, ml, el, fl, p⟩ := os o q
    refine ⟨a, f.grown g₁, l, sub l ml, el, fl, ?_⟩
    split at p
    · exact p
    · obtain ⟨b, u, er⟩ := p; exact ⟨b, u.grown g₂, er⟩

/-! ## What holds between the two programs -/

section
variable {W : Type} (spec : Nat → Option Around)

/-- One binding of the one side is one of the other. -/
def Apart (β : List Link) : Prop := ∀ l ∈ β, ∀ k ∈ β, (l.left = k.left ∨ ∃ q, l.right = some q ∧ k.right = some q) → l = k

structure Good (β : List Link) (a b : St W) : Prop where
  rest : a.world.rest = b.world.rest
  size : a.world.made.size = b.world.made.size
  made : ∀ (i : Nat) (x y : Made), a.world.made[i]? = some x → b.world.made[i]? = some y →
    x.code = y.code ∧ ∃ s, spec x.code = some s ∧ Captures s β a.records b.records x.scope y.scope
  apart : Apart β
  holds : ∀ l ∈ β, Holds a.records b.records l

/-- What has become of the bindings there were -/
structure Frame' (β : List Link) (r₁ r₂ : Array Rec) (β' : List Link) (r₁' r₂' : Array Rec) : Prop where
  sub : ∀ l ∈ β, l ∈ β'
  new : ∀ l ∈ β', l ∈ β ∨ (r₁.size ≤ l.left.1 ∧ ∀ q, l.right = some q → r₂.size ≤ q.1)
  grown₁ : Grown r₁ r₁'
  grown₂ : Grown r₂ r₂'
  alone₁ : ∀ l : Loc, l.1 < r₁.size → (∀ k ∈ β, k.left ≠ l) → cellAt r₁' l = cellAt r₁ l
  alone₂ : ∀ l : Loc, l.1 < r₂.size → (∀ k ∈ β, k.right ≠ some l) → cellAt r₂' l = cellAt r₂ l
  kept : ∀ l ∈ β, ∀ c c', cellAt r₁ l.left = some c → cellAt r₁' l.left = some c' →
    c'.value.isSome = c.value.isSome ∧ (l.flags.fixed = true → c'.value = c.value)

theorem Frame'.refl (β : List Link) (r₁ r₂ : Array Rec) : Frame' β r₁ r₂ β r₁ r₂ where
  sub _ m := m
  new _ m := .inl m
  grown₁ := .refl _
  grown₂ := .refl _
  alone₁ _ _ _ := rfl
  alone₂ _ _ _ := rfl
  kept _ _ c c' e e' := by rw [e] at e'; cases e'; exact ⟨rfl, fun _ => rfl⟩

theorem Frame'.trans {β β' β'' : List Link} {r₁ r₂ s₁ s₂ t₁ t₂ : Array Rec} (x : Frame' β r₁ r₂ β' s₁ s₂) (y : Frame' β' s₁ s₂ β'' t₁ t₂) :
    Frame' β r₁ r₂ β'' t₁ t₂ where
  sub l m := y.sub l (x.sub l m)
  new l m := by
    rcases y.new l m with m | ⟨p, q⟩
    · exact x.new l m
    · exact .inr ⟨Nat.le_trans x.grown₁.size p, fun k e => Nat.le_trans x.grown₂.size (q k e)⟩
  grown₁ := x.grown₁.trans y.grown₁
  grown₂ := x.grown₂.trans y.grown₂
  alone₁ l b n := by
    rw [y.alone₁ l (Nat.lt_of_lt_of_le b x.grown₁.size) ?_, x.alone₁ l b n]
    intro k m e
    rcases x.new k m with m | ⟨p, _⟩
    · exact n k m e
    · rw [e] at p; omega
  alone₂ l b n := by
    rw [y.alone₂ l (Nat.lt_of_lt_of_le b x.grown₂.size) ?_, x.alone₂ l b n]
    intro k m e
    rcases x.new k m with m | ⟨_, p⟩
    · exact n k m e
    · have := p l e; omega
  kept l m c c' e e' := by
    obtain ⟨d, ed, _⟩ := x.grown₁.cell e
    have p := x.kept l m c d e ed
    have q := y.kept l (x.sub l m) d c' ed e'
    exact ⟨q.1.trans p.1, fun f => (q.2 f).trans (p.2 f)⟩

def shares (W : Type) (spec : Nat → Option Around) : Relation W (List Link) where
  good := Good spec
  step x a b y c d := Frame' x a.records b.records y c.records d.records
  refl _ := .refl _ _ _
  trans := .trans
  rest g := ⟨g.rest, g.size⟩
  now _ g := ⟨⟨rfl, g.size, g.made, g.apart, g.holds⟩, .refl _ _ _⟩

end
end Js

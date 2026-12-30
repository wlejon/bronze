/-
What holds between a program that makes an object for every function which is
called by its name, and the same program without those objects, whose calls run
the function's code (Erase.lean): the records of the first are those of the
second, and besides them those that the objects are kept in, of which only the
first knows.
-/
import Js.Erase
import Js.Alike
namespace Js.Erase

/-- `w` is `n` records out from `v`, by what is around each record. -/
def Walk (par : Nat → Option Value) : Nat → Value → Value → Prop
  | 0, v, w => v = w
  | n + 1, .record a, w => ∃ p, par a = some p ∧ Walk par n p w
  | _ + 1, _, _ => False

theorem Walk.only {par : Nat → Option Value} : ∀ {n : Nat} {v w w' : Value}, Walk par n v w → Walk par n v w' → w = w'
  | 0, _, _, _, h, k => h.symm.trans k
  | n + 1, .record a, _, _, ⟨p, e, h⟩, ⟨p', e', k⟩ => by
    rw [e] at e'; cases e'; exact Walk.only h k

theorem Walk.grows {par par' : Nat → Option Value} (g : ∀ a p, par a = some p → par' a = some p) :
    ∀ {n : Nat} {v w : Value}, Walk par n v w → Walk par' n v w
  | 0, _, _, h => h
  | _ + 1, .record a, _, ⟨p, e, h⟩ => ⟨p, g a p e, h.grows g⟩

theorem Walk.trans {par : Nat → Option Value} : ∀ {n m : Nat} {v w x : Value}, Walk par n v w → Walk par m w x → Walk par (n + m) v x
  | 0, m, _, _, _, h, k => by cases h; rw [Nat.zero_add]; exact k
  | n + 1, m, .record a, _, _, ⟨p, e, h⟩, k => by rw [Nat.succ_add]; exact ⟨p, e, h.trans k⟩

/-- What is further out from the same is further out from what is between. -/
theorem Walk.rest {par : Nat → Option Value} : ∀ {n m : Nat} {v w x : Value}, Walk par n v w → Walk par (n + m) v x → Walk par m w x
  | 0, m, _, _, _, h, k => by cases h; rw [Nat.zero_add] at k; exact k
  | n + 1, m, .record a, _, _, ⟨p, e, h⟩, k => by
    rw [Nat.succ_add] at k
    obtain ⟨p', e', k⟩ := k
    rw [e] at e'; cases e'
    exact h.rest k

/-- What is so of the first program for good: what is around each record, the functions that were made, and of each record of kept functions whose
it is and from where their homes are counted -/
structure Known where
  names : Names
  par : Nat → Option Value
  made : Nat → Option Made
  home : Nat → Option (Nat × (Nat → Value))

structure Known.Le (x y : Known) : Prop where
  names : x.names.Le y.names
  par : ∀ a p, x.par a = some p → y.par a = some p
  made : ∀ i m, x.made i = some m → y.made i = some m
  home : ∀ a h, x.home a = some h → y.home a = some h

theorem Known.Le.refl (x : Known) : x.Le x := ⟨.refl _, fun _ _ => id, fun _ _ => id, fun _ _ => id⟩
theorem Known.Le.trans {x y z : Known} (a : x.Le y) (b : y.Le z) : x.Le z :=
  ⟨a.1.trans b.1, fun i p h => b.2 i p (a.2 i p h), fun i p h => b.3 i p (a.3 i p h), fun i p h => b.4 i p (a.4 i p h)⟩

section
variable {W : Type} {P : Platform W} (lay : Nat → Option Layout)

/-- What a function needs is where its layout says, from its scope `v` and the record `γ` it is given. -/
def Fits (x : Known) (l : Layout) (v γ : Value) : Prop := ∀ q ∈ l.needs, ∃ ω m E k h, Walk x.par q.out γ (.record ω) ∧ x.home ω = some (m, E) ∧
  lay m = some k ∧ k.homes[q.slot]? = some h ∧ h.fn = q.fn ∧ h.up = q.home ∧ (inScope lay q.fn = true → Walk x.par q.up v (E q.slot))

/-- The scopes of a function that both programs run: `v` and `γ` of the first, `v'` and `μ` of the second -/
structure Scopes (x : Known) (l : Layout) (v γ v' μ : Value) : Prop where
  scope : l.hasScope = true → x.names.ren.same v v'
  around : l.top = false → ∃ M, Walk x.par l.level γ M ∧ x.names.ren.same M μ
  top : l.top = true → x.names.ren.same v v' ∧ x.names.ren.same γ μ
  fits : Fits lay x l v γ

theorem Fits.grows {x y : Known} (g : x.Le y) {l : Layout} {v γ : Value} (f : Fits lay x l v γ) : Fits lay y l v γ := by
  intro q i
  obtain ⟨ω, m, E, k, h, w, o, e, s, n, z, u⟩ := f q i
  exact ⟨ω, m, E, k, h, w.grows g.par, g.home _ _ o, e, s, n, z, fun c => (u c).grows g.par⟩

theorem Scopes.grows {x y : Known} (g : x.Le y) {l : Layout} {v γ v' μ : Value} (s : Scopes lay x l v γ v' μ) : Scopes lay y l v γ v' μ where
  scope h := g.names.1.same (s.scope h)
  around h := let ⟨M, w, e⟩ := s.around h; ⟨M, w.grows g.par, g.names.1.same e⟩
  top h := ⟨g.names.1.same (s.top h).1, g.names.1.same (s.top h).2⟩
  fits := s.fits.grows lay g

def CellLike (π : Renaming) : Option (Cell Value) → Option (Cell Value) → Prop
  | some ⟨some v, c⟩, some ⟨some v', c'⟩ => π.same v v' ∧ c = c'
  | some ⟨none, c⟩, some ⟨none, c'⟩ => c = c'
  | none, none => True
  | _, _ => False

theorem CellLike.grows {π π' : Renaming} (l : π.Le π') {c c' : Option (Cell Value)} (h : CellLike π c c') : CellLike π' c c' := by
  unfold CellLike at h ⊢
  split at h
  · exact ⟨l.same h.1, h.2⟩
  · exact h
  · trivial
  · exact h.elim

/-- One record is the other -/
structure RecLike (π : Renaming) (r r' : Rec) : Prop where
  parent : π.same r.parent r'.parent
  cells : ∀ k, CellLike π (cellOf r.cells k) (cellOf r'.cells k)

theorem RecLike.grows {π π' : Renaming} (l : π.Le π') {r r' : Rec} (h : RecLike π r r') : RecLike π' r r' :=
  ⟨l.same h.1, fun k => (h.2 k).grows l⟩

variable (U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true)

/-- What a slot of a record of kept functions has in it: nothing, or the object of the function that is kept there -/
def Keeps (x : Known) (w : W) (ω m : Nat) (E : Nat → Value) (k : Nat) (c : Cell Value) : Prop :=
  ∀ v, c.value = some v → ∃ o i u l h g, v = .obj o true ∧ lay m = some l ∧ l.homes[k]? = some h ∧ lay h.fn = some g ∧ U.Is w o i ∧
    x.made i = some ⟨h.fn, [u, .record ω]⟩ ∧ Fits lay x g u (.record ω) ∧ (g.hasScope = true → Walk x.par h.up (E k) u)

/-- What holds between the two programs -/
structure Good (x : Known) (a b : St W) : Prop where
  rest : U.Alike x.names a.world.rest b.world.rest
  par : ∀ i, x.par i = (a.records[i]?).map (·.parent)
  made : ∀ i, x.made i = a.world.made[i]?
  recs : ∀ i j, x.names.ren.rec_ i j → ∃ r r', a.records[i]? = some r ∧ b.records[j]? = some r' ∧ RecLike x.names.ren r r'
  homes : ∀ ω m E, x.home ω = some (m, E) → (∀ j, ¬x.names.ren.rec_ ω j) ∧ ∃ r, a.records[ω]? = some r ∧
    ∀ k c, cellOf r.cells (.slot k) = some c → Keeps lay U x a.world.rest ω m E k c
  fns : ∀ i j, x.names.fn i j → ∃ c l v γ v' μ, a.world.made[i]? = some ⟨c, [v, γ]⟩ ∧ b.world.made[j]? = some ⟨c, [v', μ]⟩ ∧
    lay c = some l ∧ Scopes lay x l v γ v' μ

theorem Keeps.grows {x y : Known} (g : x.Le y) {w w' : W} (is : ∀ o i, U.Is w o i → U.Is w' o i) {ω m : Nat} {E : Nat → Value} {k : Nat} {c : Cell Value}
    (h : Keeps lay U x w ω m E k c) : Keeps lay U y w' ω m E k c := by
  intro v e
  obtain ⟨o, i, u, l, h, f, e₁, e₂, e₃, e₄, e₅, e₆, e₇, e₈⟩ := h v e
  exact ⟨o, i, u, l, h, f, e₁, e₂, e₃, e₄, is o i e₅, g.made _ _ e₆, e₇.grows lay g, fun s => (e₈ s).grows g.par⟩

/-- The platform goes on, and nothing else -/
theorem Good.now {x : Known} {a b : St W} {π : Names} {w w' : W} (g : Good lay U x a b) (le : x.names.Le π) (keeps : x.names.Keeps π)
    (al : U.Alike π w w') (is : ∀ o i, U.Is a.world.rest o i → U.Is w o i) :
    x.Le { x with names := π } ∧ Good lay U { x with names := π } (a.now w) (b.now w') := by
  have l : x.Le { x with names := π } := ⟨le, fun _ _ => id, fun _ _ => id, fun _ _ => id⟩
  refine ⟨l, al, g.par, g.made, fun i j h => ?_, fun ω m E h => ?_, fun i j h => ?_⟩
  · obtain ⟨r, r', e, e', k⟩ := g.recs i j ((keeps.2 i j).1 h)
    exact ⟨r, r', e, e', k.grows le.1⟩
  · obtain ⟨n, r, e, k⟩ := g.homes ω m E h
    exact ⟨fun j q => n j ((keeps.2 ω j).1 q), r, e, fun s c q => (k s c q).grows lay U l is⟩
  · obtain ⟨c, k, v, γ, v', μ, e, e', q, s⟩ := g.fns i j ((keeps.1 i j).1 h)
    exact ⟨c, k, v, γ, v', μ, e, e', q, s.grows lay l⟩

/-- The two, for all that is proved of the platform's own steps (Alike.lean) -/
def between : Between U Known where
  names := Known.names
  good := Good lay U
  step x _ _ y _ _ := x.Le y
  refl _ := .refl _
  trans := .trans
  grows := Known.Le.names
  rest := Good.rest
  now g le keeps al later _ := let ⟨l, h⟩ := g.now lay U le keeps al fun _ _ => U.is_later later; ⟨_, rfl, h, l⟩

theorem got {α : Type} {xs : Array α} {i : Nat} {v : α} (h : xs[i]? = some v) : i < xs.size := by
  rcases Nat.lt_or_ge i xs.size with l | l
  · exact l
  · rw [Array.getElem?_eq_none l] at h; cases h

/-- A name for one more record -/
def Names.record (π : Names) (i j : Nat) (n : ∀ b, ¬π.ren.rec_ i b) (n' : ∀ a, ¬π.ren.rec_ a j) : Names where
  ren := { obj := π.ren.obj
           rec_ := fun a b => π.ren.rec_ a b ∨ (a = i ∧ b = j)
           one_obj := π.ren.one_obj
           one_rec := by
             intro a b c d h k
             rcases h with h | ⟨rfl, rfl⟩ <;> rcases k with k | ⟨rfl, rfl⟩
             · exact π.ren.one_rec h k
             · exact ⟨fun e => (n b (e ▸ h)).elim, fun e => (n' a (e ▸ h)).elim⟩
             · exact ⟨fun e => (n d (e ▸ k)).elim, fun e => (n' c (e ▸ k)).elim⟩
             · exact ⟨fun _ => rfl, fun _ => rfl⟩ }
  fn := π.fn

theorem Names.record_le {π : Names} {i j : Nat} {n : ∀ b, ¬π.ren.rec_ i b} {n' : ∀ a, ¬π.ren.rec_ a j} : π.Le (Names.record π i j n n') :=
  ⟨⟨fun _ _ => id, fun _ _ => .inl⟩, fun _ _ => id⟩

variable {lay U}

theorem Good.new₁ {x : Known} {a b : St W} (g : Good lay U x a b) (j : Nat) : ¬x.names.ren.rec_ a.records.size j := fun h => by
  obtain ⟨_, _, e, _⟩ := g.recs _ _ h
  exact Nat.lt_irrefl _ (got e)

theorem Good.new₂ {x : Known} {a b : St W} (g : Good lay U x a b) (i : Nat) : ¬x.names.ren.rec_ i b.records.size := fun h => by
  obtain ⟨_, _, _, e, _⟩ := g.recs _ _ h
  exact Nat.lt_irrefl _ (got e)

theorem push_got {α : Type} {xs : Array α} {i : Nat} {v w : α} (h : xs[i]? = some v) : (xs.push w)[i]? = some v := by
  rw [Array.getElem?_push_lt (got h), ← Array.getElem?_eq_getElem (got h)]; exact h

theorem push_new {α : Type} (xs : Array α) (w : α) : (xs.push w)[xs.size]? = some w := by simp

/-- With one more record of the first program known -/
theorem Good.pushed {x : Known} {a b : St W} (g : Good lay U x a b) (r : Rec) (names : Names) (home : Nat → Option (Nat × (Nat → Value)))
    (ln : x.names.Le names) (lh : ∀ i h, x.home i = some h → home i = some h) :
    x.Le { x with names, home, par := fun i => ((a.records.push r)[i]?).map (·.parent) } :=
  ⟨ln, fun i p h => by
    rw [g.par] at h
    cases e : a.records[i]? with
    | none => rw [e] at h; cases h
    | some q => rw [e] at h; show ((a.records.push r)[i]?).map _ = _; rw [push_got e]; exact h, fun _ _ => id, lh⟩

/-- Both make a record. -/
theorem Good.alloc {x : Known} {a b : St W} (g : Good lay U x a b) {p p' : Value} {cells cells' : List (Key × Cell Value)}
    (hp : x.names.ren.same p p') (hc : ∀ k, CellLike x.names.ren (cellOf cells k) (cellOf cells' k)) :
    ∃ y, x.Le y ∧ y.names.ren.rec_ a.records.size b.records.size ∧ y.par a.records.size = some p ∧
      Good lay U y { a with records := a.records.push ⟨p, cells⟩ } { b with records := b.records.push ⟨p', cells'⟩ } := by
  let π := Names.record x.names a.records.size b.records.size g.new₁ g.new₂
  have ln : x.names.Le π := Names.record_le
  have l := g.pushed ⟨p, cells⟩ π x.home ln fun _ _ => id
  refine ⟨_, l, .inr ⟨rfl, rfl⟩, by show ((a.records.push _)[_]?).map _ = _; rw [push_new]; rfl, ?_, fun _ => rfl, g.made, ?_, ?_, ?_⟩
  · exact U.records ln (fun _ _ => .rfl) (fun _ _ => .rfl) g.rest
  · intro i j h
    rcases h with h | ⟨rfl, rfl⟩
    · obtain ⟨r, r', e, e', k⟩ := g.recs i j h
      exact ⟨r, r', push_got e, push_got e', k.grows ln.1⟩
    · exact ⟨_, _, push_new _ _, push_new _ _, ln.1.same hp, fun k => (hc k).grows ln.1⟩
  · intro ω m E h
    obtain ⟨n, r, e, k⟩ := g.homes ω m E h
    refine ⟨fun j q => ?_, r, push_got e, fun s c q => (k s c q).grows lay U l fun _ _ => id⟩
    rcases q with q | ⟨rfl, _⟩
    · exact n j q
    · exact Nat.lt_irrefl _ (got e)
  · intro i j h
    obtain ⟨c, k, v, γ, v', μ, e, e', q, s⟩ := g.fns i j h
    exact ⟨c, k, v, γ, v', μ, e, e', q, s.grows lay l⟩

/-- Only the first makes a record, for the functions that `m` keeps. -/
theorem Good.keeping {x : Known} {a b : St W} (g : Good lay U x a b) (p : Value) (cells : List (Key × Cell Value)) (m : Nat) (E : Nat → Value)
    (hc : ∀ k c, cellOf cells (.slot k) = some c → c.value = none) :
    ∃ y, x.Le y ∧ y.names = x.names ∧ y.par a.records.size = some p ∧ y.home a.records.size = some (m, E) ∧
      Good lay U y { a with records := a.records.push ⟨p, cells⟩ } b := by
  have none_ : x.home a.records.size = none := by
    cases h : x.home a.records.size with
    | none => rfl
    | some q => obtain ⟨_, _, e, _⟩ := g.homes _ q.1 q.2 h; exact (Nat.lt_irrefl _ (got e)).elim
  let home := fun i => if i = a.records.size then some (m, E) else x.home i
  have lh : ∀ i h, x.home i = some h → home i = some h := fun i h e => by
    show (if _ then _ else _) = _
    rw [ite_eq_right (fun c => by rw [c, none_] at e; cases e)]; exact e
  have l := g.pushed ⟨p, cells⟩ x.names home (.refl _) lh
  refine ⟨_, l, rfl, by show ((a.records.push _)[_]?).map _ = _; rw [push_new]; rfl, ite_eq_left rfl, g.rest, fun _ => rfl, g.made, ?_, ?_, ?_⟩
  · intro i j h
    obtain ⟨r, r', e, e', k⟩ := g.recs i j h
    exact ⟨r, r', push_got e, e', k⟩
  · intro ω m' E' h
    by_cases c : ω = a.records.size
    · subst c
      refine ⟨g.new₁, _, push_new _ _, fun s c q v e => ?_⟩
      rw [hc s c q] at e; cases e
    · replace h : x.home ω = some (m', E') := by rw [← h]; exact (ite_eq_right c).symm
      obtain ⟨n, r, e, k⟩ := g.homes ω m' E' h
      exact ⟨n, r, push_got e, fun s c q => (k s c q).grows lay U l fun _ _ => id⟩
  · intro i j h
    obtain ⟨c, k, v, γ, v', μ, e, e', q, s⟩ := g.fns i j h
    exact ⟨c, k, v, γ, v', μ, e, e', q, s.grows lay l⟩

end
end Js.Erase

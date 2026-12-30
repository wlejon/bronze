/-
What changes the two programs of Between.lean, and leaves what holds between
them: a write to a record of both, one to a slot for a kept function, and
functions that both make or that only the first does.
-/
import Js.Between
import Js.Side
namespace Js.Erase

variable {W : Type} {P : Platform W} {lay : Nat → Option Layout} {U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true}

theorem written_at {recs : Array Rec} {a : Nat} {r : Rec} (e : recs[a]? = some r) (k : Key) (o : Option Value) :
    (written recs a k o)[a]? = some { r with cells := writeCell r.cells k o } := by
  unfold written; rw [Array.getElem?_modify, e]; simp

theorem written_apart {recs : Array Rec} {a b : Nat} (n : a ≠ b) (k : Key) (o : Option Value) : (written recs a k o)[b]? = recs[b]? := by
  unfold written; rw [Array.getElem?_modify]; simp [n]

theorem written_parent (recs : Array Rec) (a : Nat) (k : Key) (o : Option Value) (i : Nat) :
    ((written recs a k o)[i]?).map (·.parent) = (recs[i]?).map (·.parent) := by
  by_cases n : a = i
  · subst n
    cases e : recs[a]? with
    | none => unfold written; rw [Array.getElem?_modify, e]; simp
    | some r => rw [written_at e]; rfl
  · rw [written_apart n]

/-- The same is written to two records of which one is the other. -/
theorem like_write {π : Renaming} {r r' : Rec} (l : RecLike π r r') (k : Key) {o o' : Option Value}
    (v : match o, o' with | some v, some v' => π.same v v' | none, none => True | _, _ => False) :
    RecLike π { r with cells := writeCell r.cells k o } { r' with cells := writeCell r'.cells k o' } := by
  refine ⟨l.1, fun k' => ?_⟩
  simp only [cellOf_write]
  split
  · have := l.2 k
    cases c₁ : cellOf r.cells k <;> cases c₂ : cellOf r'.cells k <;> rw [c₁, c₂] at this
    · trivial
    · exact this.elim
    · rename_i c; obtain ⟨cv, _⟩ := c; cases cv <;> exact this.elim
    · rename_i c c'
      have q : c.constant = c'.constant := by
        obtain ⟨cv, cc⟩ := c; obtain ⟨cv', cc'⟩ := c'
        cases cv <;> cases cv' <;> first | exact this | exact this.2 | exact this.elim
      cases o <;> cases o' <;> first | exact v.elim | exact q | exact ⟨v, q⟩
  · exact l.2 k'

/-- Both write a binding, of records that are each other's. -/
theorem Good.write {x : Known} {a b : St W} (g : Good lay U x a b) {i j : Nat} (h : x.names.ren.rec_ i j) (k : Key) {o o' : Option Value}
    (v : match o, o' with | some v, some v' => x.names.ren.same v v' | none, none => True | _, _ => False) :
    Good lay U x { a with records := written a.records i k o } { b with records := written b.records j k o' } := by
  refine ⟨g.rest, fun n => (g.par n).trans (written_parent _ _ _ _ _).symm, g.made, fun i' j' h' => ?_, fun ω m E q => ?_, g.fns⟩
  · obtain ⟨r, r', e, e', l⟩ := g.recs i' j' h'
    by_cases c : i = i'
    · subst c
      have := (x.names.ren.one_rec h h').1 rfl
      subst this
      exact ⟨_, _, written_at e k o, written_at e' k o', like_write l k v⟩
    · have c' : j ≠ j' := fun e => c ((x.names.ren.one_rec h h').2 e)
      exact ⟨r, r', by rw [← e]; exact written_apart c k o, by rw [← e']; exact written_apart c' k o', l⟩
  · obtain ⟨n, r, e, l⟩ := g.homes ω m E q
    exact ⟨n, r, by rw [← e]; exact written_apart (fun (c : i = ω) => n j (by rw [← c]; exact h)) k o, l⟩

/-- The first keeps a function that it made. -/
theorem Good.keep {x : Known} {a b : St W} (g : Good lay U x a b) {ω m : Nat} {E : Nat → Value} (h : x.home ω = some (m, E)) (k : Nat) (v : Value)
    (ok : Keeps lay U x a.world.rest ω m E k ⟨some v, false⟩) : Good lay U x { a with records := written a.records ω (.slot k) (some v) } b := by
  refine ⟨g.rest, fun n => (g.par n).trans (written_parent _ _ _ _ _).symm, g.made, fun i' j' h' => ?_, fun ω' m' E' q => ?_, g.fns⟩
  · obtain ⟨r, r', e, e', l⟩ := g.recs i' j' h'
    have c : ω ≠ i' := fun c => (g.homes ω m E h).1 j' (c ▸ h')
    exact ⟨r, r', by rw [← e]; exact written_apart c _ _, e', l⟩
  · obtain ⟨n, r, e, l⟩ := g.homes ω' m' E' q
    by_cases c : ω = ω'
    · subst c
      rw [h] at q; cases q
      refine ⟨n, _, written_at e _ _, fun k' c q => ?_⟩
      simp only [cellOf_write] at q
      split at q
      · next p =>
        cases p
        cases c₁ : cellOf r.cells (.slot k) with
        | none => rw [c₁] at q; cases q
        | some c₀ => rw [c₁] at q; cases q; exact fun u eu => ok u eu
      · exact l k' c q
    · exact ⟨n, r, by rw [← e]; exact written_apart c _ _, l⟩

theorem Good.next₁ {x : Known} {a b : St W} (g : Good lay U x a b) (j : Nat) : ¬x.names.fn a.world.made.size j := fun h => by
  obtain ⟨_, _, _, _, _, _, e, _⟩ := g.fns _ _ h
  exact Nat.lt_irrefl _ (got e)

theorem Good.next₂ {x : Known} {a b : St W} (g : Good lay U x a b) (i : Nat) : ¬x.names.fn i b.world.made.size := fun h => by
  obtain ⟨_, _, _, _, _, _, _, e, _⟩ := g.fns _ _ h
  exact Nat.lt_irrefl _ (got e)

/-- Both make a function, in scopes that are each other's. -/
theorem Good.function {x : Known} {a b : St W} (g : Good lay U x a b) {c : Nat} {l : Layout} {v γ v' μ : Value} (hl : lay c = some l)
    (s : Scopes lay x l v γ v' μ) : ∃ y o o' a' b', x.Le y ∧ P.makes c [v, γ] a = some (.ok (.obj o true), a') ∧ P.makes c [v', μ] b = some (.ok (.obj o' true), b') ∧
      y.names.ren.obj o o' ∧ Good lay U y a' b' ∧ y.par = x.par ∧ y.home = x.home ∧ a'.records = a.records ∧
      y.made a.world.made.size = some ⟨c, [v, γ]⟩ ∧ ((∃ m k, lay m = some k ∧ k.homes.any (·.fn = c) = true) → U.Is a'.world.rest o a.world.made.size) := by
  obtain ⟨π, le, fn, rec_, ob, al⟩ := U.function c g.rest g.next₁ g.next₂
  let y : Known := { x with names := π, made := fun i => (a.world.made.push ⟨c, [v, γ]⟩)[i]? }
  have ly : x.Le y := ⟨le, fun _ _ => id, fun i m h => by rw [g.made] at h; exact push_got h, fun _ _ => id⟩
  refine ⟨y, _, _, _, _, ly, rfl, rfl, ob, ⟨al, g.par, fun _ => rfl, fun i j h => ?_, fun ω m E h => ?_, fun i j h => ?_⟩, rfl, rfl, rfl, push_new _ _, U.is _ _⟩
  · obtain ⟨r, r', e, e', k⟩ := g.recs i j ((rec_ i j).1 h)
    exact ⟨r, r', e, e', k.grows le.1⟩
  · obtain ⟨n, r, e, k⟩ := g.homes ω m E h
    exact ⟨fun j q => n j ((rec_ ω j).1 q), r, e, fun s d q => (k s d q).grows lay U ly fun _ _ => U.is_function _ _⟩
  · rcases (fn i j).1 h with h | ⟨rfl, rfl⟩
    · obtain ⟨d, k, v, γ, v', μ, e, e', q, s⟩ := g.fns i j h
      exact ⟨d, k, v, γ, v', μ, push_got e, push_got e', q, s.grows lay ly⟩
    · exact ⟨c, l, v, γ, v', μ, push_new _ _, push_new _ _, hl, s.grows lay ly⟩

/-- Only the first makes a function: the second has no object of it. -/
theorem Good.unseen {x : Known} {a b : St W} (g : Good lay U x a b) (c : Nat) (scope : List Value) : ∃ y o a', x.Le y ∧ P.makes c scope a = some (.ok (.obj o true), a') ∧
      Good lay U y a' b ∧ y.names = x.names ∧ y.par = x.par ∧ y.home = x.home ∧ a'.records = a.records ∧ y.made a.world.made.size = some ⟨c, scope⟩ ∧
      ((∃ m k, lay m = some k ∧ k.homes.any (·.fn = c) = true) → U.Is a'.world.rest o a.world.made.size) := by
  let y : Known := { x with made := fun i => (a.world.made.push ⟨c, scope⟩)[i]? }
  have ly : x.Le y := ⟨.refl _, fun _ _ => id, fun i m h => by rw [g.made] at h; exact push_got h, fun _ _ => id⟩
  refine ⟨y, _, _, ly, rfl, ⟨U.unseen _ _ g.rest, g.par, fun _ => rfl, g.recs, fun ω m E h => ?_, fun i j h => ?_⟩, rfl, rfl, rfl, rfl, push_new _ _, U.is _ _⟩
  · obtain ⟨n, r, e, k⟩ := g.homes ω m E h
    exact ⟨n, r, e, fun s d q => (k s d q).grows lay U ly fun _ _ => U.is_function _ _⟩
  · obtain ⟨d, k, v, γ, v', μ, e, e', q, s⟩ := g.fns i j h
    exact ⟨d, k, v, γ, v', μ, push_got e, e', q, s.grows lay ly⟩

end Js.Erase

/-
What a pair of states over terms stands for (`ConfOk`), the bindings that are
shared with other functions among it, and how that goes on where the platform
is asked for something: before it, shared bindings agree (`synced_ok`);
after it they have new values, the same on both sides (`renewed_ok`).

Between two such moments each side writes its bindings when it does. So it is
kept what the states were at the last of them (`u₁`, `u₂`), and which bindings
may have been written since.
-/
import Js.Side
namespace Js

/-- A shared binding that is known of: a symbol of a record of each side, and which binding of that -/
structure Entry where
  left : Nat × Key
  right : Option (Nat × Key)
  flags : Flags
  outer : Bool                  -- it was there when the function was called
  was : Option T := none        -- what value it had when the platform was last asked for something, if it was there
  deriving DecidableEq

/-- A function that was made since the platform was last asked for something: which, and in what scopes on each side -/
structure Pending where
  code : Nat
  v : T
  e : T
  m : T
  deriving DecidableEq

def Pending.left (ρ : Valuation) (p : Pending) : Made := ⟨p.code, [p.v.eval ρ]⟩
def Pending.right (ρ : Valuation) (p : Pending) : Made := ⟨p.code, [p.e.eval ρ, p.m.eval ρ]⟩

structure Conf where
  K : T.Kinds
  facts : List Fact
  a : Side (J T)
  b : Side (Il.I T)
  shared : List Entry := []
  unsure : List Entry := []     -- those of which it is not known whether they have a value
  pending : List Pending := []  -- what they reach need not agree before the platform is asked for something

def Entry.Is (ρ : Valuation) (e : Entry) (k : Link) : Prop :=
  ρ e.left.1 = .record k.left.1 ∧ e.left.2 = k.left.2 ∧ e.flags = k.flags ∧ match e.right, k.right with
    | none, none => True
    | some p, some q => ρ p.1 = .record q.1 ∧ p.2 = q.2
    | _, _ => False

theorem Entry.Is.right {ρ : Valuation} {e : Entry} {k : Link} (i : e.Is ρ k) {q : Loc} (h : k.right = some q) :
    ∃ p, e.right = some p ∧ ρ p.1 = .record q.1 ∧ p.2 = q.2 := by
  have r := i.2.2.2
  rw [h] at r
  cases x : e.right with
  | none => rw [x] at r; exact r.elim
  | some p => rw [x] at r; exact ⟨p, rfl, r⟩

theorem Entry.Is.right' {ρ : Valuation} {e : Entry} {k : Link} (i : e.Is ρ k) {p : Nat × Key} (h : e.right = some p) :
    ∃ q, k.right = some q ∧ ρ p.1 = .record q.1 ∧ p.2 = q.2 := by
  have r := i.2.2.2
  rw [h] at r
  cases x : k.right with
  | none => rw [x] at r; exact r.elim
  | some q => rw [x] at r; exact ⟨q, rfl, r⟩

/-- Its symbols are among the first `n`. -/
def Entry.Low (n : Nat) (e : Entry) : Prop := e.left.1 < n ∧ ∀ q, e.right = some q → q.1 < n

theorem Entry.Is.agree {n : Nat} {ρ ρ' : Valuation} {e : Entry} {k : Link} (i : e.Is ρ k) (l : e.Low n) (a : Agree n ρ ρ') : e.Is ρ' k := by
  refine ⟨by rw [a _ l.1]; exact i.1, i.2.1, i.2.2.1, ?_⟩
  have r := i.2.2.2
  cases hp : e.right with
  | none => cases hq : k.right with
    | none => trivial
    | some q => rw [hp, hq] at r; exact r.elim
  | some p => cases hq : k.right with
    | none => rw [hp, hq] at r; exact r.elim
    | some q => rw [hp, hq] at r; exact ⟨by rw [a _ (l.2 p hp)]; exact r.1, r.2⟩

theorem Mine.agree {n : Nat} {ρ ρ' : Valuation} {store : List SRec} {l : Loc} (m : Mine ρ' store l) (b : Below n store) (a : Agree n ρ ρ') :
    Mine ρ store l := by
  obtain ⟨r, mr, e, k⟩ := m
  exact ⟨r, mr, by rw [← a _ (b r mr)]; exact e, k⟩

structure IdsOk (c : Conf) : Prop where
  a : Below c.K.size c.a.store
  b : Below c.K.size c.b.store
  shared : ∀ e ∈ c.shared, e.Low c.K.size
  unsure : ∀ e ∈ c.unsure, e.Low c.K.size

section
variable {W : Type} (spec : Nat → Option Around) (β₀ : List Link) (z₁ z₂ : Array Rec)

/-- For one valuation: `w₁` and `w₂` are the states there are, `u₁` and `u₂` those when the platform was last asked for something. `own₁` and
`own₂` are the bindings the function may write. What there was when it was called, `β₀`, `z₁` and `z₂`, has only become what it may. -/
structure Held (ρ : Valuation) (c : Conf) (w₁ w₂ : St W) (β : List Link) (u₁ u₂ : St W) (own₁ own₂ : Loc → Prop) : Prop where
  good : Good spec β u₁ u₂
  frame : Frame' β₀ z₁ z₂ β u₁.records u₂.records
  world₁ : w₁.world.made = u₁.world.made ++ (c.pending.map (·.left ρ)).toArray
  world₂ : w₂.world.made = u₂.world.made ++ (c.pending.map (·.right ρ)).toArray
  rest : w₁.world.rest = w₂.world.rest
  touch₁ : Touches own₁ u₁.records w₁.records
  touch₂ : Touches own₂ u₂.records w₂.records
  mine₁ : ∀ l, Mine ρ c.a.store l → own₁ l
  mine₂ : ∀ l, Mine ρ c.b.store l → own₂ l
  late₁ : ∀ l : Loc, u₁.records.size ≤ l.1 → own₁ l
  late₂ : ∀ l : Loc, u₂.records.size ≤ l.1 → own₂ l
  old₁ : ∀ l, own₁ l → l.1 < z₁.size → ∃ k ∈ β₀, k.left = l
  old₂ : ∀ l, own₂ l → l.1 < z₂.size → ∃ k ∈ β₀, k.right = some l
  shared₁ : ∀ k ∈ β, own₁ k.left → ∃ e ∈ c.shared, e.Is ρ k
  shared₂ : ∀ k ∈ β, ∀ q, k.right = some q → own₂ q → ∃ e ∈ c.shared, e.Is ρ k
  listed : ∀ e ∈ c.shared, ∃ k ∈ β, e.Is ρ k ∧ (e.outer = false → z₁.size ≤ k.left.1) ∧
    (e.outer = true → k ∈ β₀ ∧ ∃ v, cellAt u₁.records k.left = some v ∧ v.value = e.was.map (T.eval ρ))
  unsure : ∀ e ∈ c.unsure, ∃ k ∈ β₀, e.Is ρ k ∧ ¬own₁ k.left ∧ ∀ q, k.right = some q → ¬own₂ q

/-- The pair of states on values is one that the pair on terms stands for, with `ρ` for the symbols. -/
structure ConfOk (ρ : Valuation) (c : Conf) (s₁ : J Value) (w₁ : St W) (s₂ : Il.I Value) (w₂ : St W) : Prop where
  fits : T.Fits c.K ρ
  facts : FactsOk c.K.size ρ c.facts
  a : SideOk J.map c.K.size ρ c.a s₁ w₁.records
  b : SideOk Il.I.map c.K.size ρ c.b s₂ w₂.records
  ids : IdsOk c
  held : ∃ β u₁ u₂ own₁ own₂, ∀ ρ', Agree c.K.size ρ ρ' → Held spec β₀ z₁ z₂ ρ' c w₁ w₂ β u₁ u₂ own₁ own₂

variable {spec β₀ z₁ z₂}

/-- What it takes for a pair just after the platform was asked for something, or as good as that -/
theorem held_new {ρ : Valuation} {c : Conf} (np : c.pending = []) {v₁ v₂ : St W} {β : List Link} (g : Good spec β v₁ v₂)
    (f : Frame' β₀ z₁ z₂ β v₁.records v₂.records) (ids : IdsOk c)
    (m₁ : ∀ l, Mine ρ c.a.store l → (l.1 < z₁.size → ∃ k ∈ β₀, k.left = l) ∧ ∀ k ∈ β, k.left = l → ∃ e ∈ c.shared, e.Is ρ k)
    (m₂ : ∀ l, Mine ρ c.b.store l → (l.1 < z₂.size → ∃ k ∈ β₀, k.right = some l) ∧ ∀ k ∈ β, k.right = some l → ∃ e ∈ c.shared, e.Is ρ k)
    (listed : ∀ e ∈ c.shared, ∃ k ∈ β, e.Is ρ k ∧ (e.outer = false → z₁.size ≤ k.left.1) ∧
      (e.outer = true → k ∈ β₀ ∧ ∃ v, cellAt v₁.records k.left = some v ∧ ∀ ρ', Agree c.K.size ρ ρ' → v.value = e.was.map (T.eval ρ')))
    (unsure : ∀ e ∈ c.unsure, ∃ k ∈ β₀, e.Is ρ k ∧ ¬Mine ρ c.a.store k.left ∧ ∀ q, k.right = some q → ¬Mine ρ c.b.store q) :
    ∃ β u₁ u₂ own₁ own₂, ∀ ρ', Agree c.K.size ρ ρ' → Held spec β₀ z₁ z₂ ρ' c v₁ v₂ β u₁ u₂ own₁ own₂ := by
  refine ⟨β, v₁, v₂, fun l => Mine ρ c.a.store l ∨ v₁.records.size ≤ l.1, fun l => Mine ρ c.b.store l ∨ v₂.records.size ≤ l.1, fun ρ' a => ?_⟩
  have low₁ : ∀ k ∈ β, k.left.1 < v₁.records.size := fun k m => by obtain ⟨_, e, _⟩ := g.holds k m; exact cellAt_lt e
  have low₂ : ∀ k ∈ β, ∀ q, k.right = some q → q.1 < v₂.records.size := fun k m q e => by
    obtain ⟨_, _, _, r, _⟩ := g.holds k m; exact cellAt_lt (r q e)
  refine ⟨g, f, by simp [np], by simp [np], g.rest, .refl _ _, .refl _ _, fun l m => .inl (m.agree ids.a a), fun l m => .inl (m.agree ids.b a), fun _ => .inr, fun _ => .inr,
    ?_, ?_, ?_, ?_, ?_, ?_⟩
  · intro l o lt
    rcases o with o | o
    · exact (m₁ l o).1 lt
    · have := f.grown₁.size; omega
  · intro l o lt
    rcases o with o | o
    · exact (m₂ l o).1 lt
    · have := f.grown₂.size; omega
  · intro k m o
    rcases o with o | o
    · obtain ⟨e, me, i⟩ := (m₁ _ o).2 k m rfl
      exact ⟨e, me, i.agree (ids.shared e me) a⟩
    · have := low₁ k m; omega
  · intro k m q h o
    rcases o with o | o
    · obtain ⟨e, me, i⟩ := (m₂ _ o).2 k m h
      exact ⟨e, me, i.agree (ids.shared e me) a⟩
    · have := low₂ k m q h; omega
  · intro e me
    obtain ⟨k, mk, i, no, yes⟩ := listed e me
    refine ⟨k, mk, i.agree (ids.shared e me) a, no, fun o => ?_⟩
    obtain ⟨m, v, ev, h⟩ := yes o
    exact ⟨m, v, ev, h ρ' a⟩
  · intro e me
    obtain ⟨k, mk, i, n₁, n₂⟩ := unsure e me
    refine ⟨k, mk, i.agree (ids.unsure e me) a, fun o => ?_, fun q h o => ?_⟩
    · rcases o with o | o
      · exact n₁ o
      · have := low₁ k (f.sub k mk); omega
    · rcases o with o | o
      · exact n₂ q h o
      · have := low₂ k (f.sub k mk) q h; omega

/-! ## Bindings that agree -/

def valueOf (store : List SRec) (p : Nat × Key) : Option (Cell T) := (store.find? fun r => r.id == p.1).bind fun r => cellOf r.cells p.2

theorem valueOf_rec {store : List SRec} {p : Nat × Key} {c : Cell T} (e : valueOf store p = some c) :
    ∃ r ∈ store, r.id = p.1 ∧ cellOf r.cells p.2 = some c := by
  unfold valueOf at e
  cases q : store.find? fun r => r.id == p.1 with
  | none => rw [q] at e; cases e
  | some r =>
    rw [q] at e
    have := List.find?_some q
    simp only [beq_iff_eq] at this
    exact ⟨r, List.mem_of_find?_eq_some q, this, e⟩

theorem valueOf_ok {store : List SRec} {ρ : Valuation} {recs : Array Rec} (ok : StoreOk ρ store recs) {p : Nat × Key} {c : Cell T}
    (e : valueOf store p = some c) {a : Nat} (h : ρ p.1 = .record a) : cellAt recs (a, p.2) = some (c.map (T.eval ρ)) := by
  obtain ⟨r, m, ei, ec⟩ := valueOf_rec e
  obtain ⟨b, x, o⟩ := ok.each r m
  have := o.id
  rw [ei, h] at this; cases this
  simp only [cellAt, o.is, Option.bind_some]
  exact o.cells _ _ ec

theorem valueOf_mine {store : List SRec} {ρ : Valuation} {p : Nat × Key} {c : Cell T} (e : valueOf store p = some c) {a : Nat}
    (h : ρ p.1 = .record a) : Mine ρ store (a, p.2) := by
  obtain ⟨r, m, ei, ec⟩ := valueOf_rec e
  exact ⟨r, m, by rw [ei]; exact h, by rw [ec]; rfl⟩

/-- Two that are known are the same binding only if they are written the same. -/
theorem known_apart {store : List SRec} {ρ : Valuation} {recs : Array Rec} (ok : StoreOk ρ store recs) {r : SRec} (m : r ∈ store) {k : Key}
    (kn : (cellOf r.cells k).isSome = true) {p : Nat × Key} {c : Cell T} (e : valueOf store p = some c) (ek : p.2 = k) (h : ρ r.id = ρ p.1) :
    r.id = p.1 := by
  obtain ⟨q, mq, ei, ec⟩ := valueOf_rec e
  rcases Classical.em (r.id = p.1) with eq | ne
  · exact eq
  · have := (ok.apart r m q mq (by rw [ei]; exact ne) (by rw [ei]; exact h)).2.2 k kn
    rw [← ek, ec] at this; cases this

/-- The two sides of a shared binding agree, and it is as is taken for granted of it. -/
def Conf.agrees (c : Conf) (e : Entry) : Bool := match valueOf c.a.store e.left with
  | none => false
  | some p => p.constant = e.flags.constant &&
    (match e.right with
      | none => true
      | some q => valueOf c.b.store q = some ⟨p.value, false⟩) &&
    (!e.flags.init || p.value.isSome) &&
    (match e.flags.number, p.value with
      | some n, some t => decide (t = .val (.num n))
      | _, _ => true) &&
    (!e.outer || (p.value.isSome == e.was.isSome && (!e.flags.fixed || p.value = e.was)))

def Conf.synced (c : Conf) : Bool := c.shared.all c.agrees

theorem agrees_known {c : Conf} {e : Entry} (h : c.agrees e = true) : ∃ p, valueOf c.a.store e.left = some p := by
  unfold Conf.agrees at h
  split at h
  · cases h
  · next p q => exact ⟨p, q⟩

theorem agrees_right {c : Conf} {e : Entry} (h : c.agrees e = true) {q : Nat × Key} (r : e.right = some q) : ∃ p, valueOf c.b.store q = some p := by
  unfold Conf.agrees at h
  split at h
  · cases h
  · simp only [r, Bool.and_eq_true, decide_eq_true_eq] at h
    exact ⟨_, h.1.1.1.2⟩

theorem agrees_ok {c : Conf} {e : Entry} (h : c.agrees e = true) {ρ : Valuation} {r₁ r₂ : Array Rec} (a : StoreOk ρ c.a.store r₁)
    (b : StoreOk ρ c.b.store r₂) {k : Link} (i : e.Is ρ k) : Holds r₁ r₂ k ∧ ∀ v, cellAt r₁ k.left = some v →
      e.outer = true → v.value.isSome = e.was.isSome ∧ (k.flags.fixed = true → v.value = e.was.map (T.eval ρ)) := by
  unfold Conf.agrees at h
  split at h
  · cases h
  · next p q =>
    simp only [Bool.and_eq_true, Bool.or_eq_true, Bool.not_eq_true', decide_eq_true_eq, beq_iff_eq] at h
    obtain ⟨⟨⟨⟨hc, hr⟩, hi⟩, hn⟩, ho⟩ := h
    have at_ := valueOf_ok a q i.1
    rw [i.2.1] at at_
    refine ⟨⟨_, at_, by rw [← i.2.2.1]; exact hc, fun l el => ?_, fun t => ?_, fun n en v ev => ?_⟩, fun v ev o => ?_⟩
    · obtain ⟨u, eu, hu, ku⟩ := i.right el
      rw [eu] at hr
      simp only [decide_eq_true_eq] at hr
      have := valueOf_ok b hr hu
      rw [ku] at this
      exact this
    · rw [← i.2.2.1] at t
      rcases hi with x | x
      · rw [t] at x; cases x
      · simpa [Cell.map] using x
    · rw [← i.2.2.1] at en
      rw [en] at hn
      cases ep : p.value with
      | none => simp only [Cell.map, ep] at ev; cases ev
      | some t =>
        simp only [ep, decide_eq_true_eq] at hn
        simp only [Cell.map, ep, hn] at ev
        cases ev; rfl
    · have : (k.left.1, k.left.2) = k.left := rfl
      rw [this] at at_
      rw [at_] at ev; cases ev
      rcases ho with x | ⟨x, y⟩
      · rw [o] at x; cases x
      · refine ⟨by simpa [Cell.map] using x, fun t => ?_⟩
        rw [← i.2.2.1] at t
        rcases y with y | y
        · rw [t] at y; cases y
        · simp only [Cell.map, y]

/-- Where all shared bindings agree, what holds whenever the platform is asked for something holds, but for the functions made since. -/
theorem based_ok (hz : ∀ k ∈ β₀, k.left.1 < z₁.size) {ρ : Valuation} {c : Conf} {w₁ w₂ : St W} {β : List Link} {u₁ u₂ : St W} {own₁ own₂ : Loc → Prop}
    (h : Held spec β₀ z₁ z₂ ρ c w₁ w₂ β u₁ u₂ own₁ own₂) (a : StoreOk ρ c.a.store w₁.records) (b : StoreOk ρ c.b.store w₂.records)
    (s : c.synced = true) {x₁ x₂ : St W} (e₁ : x₁.records = w₁.records) (e₂ : x₂.records = w₂.records) (m₁ : x₁.world.made = u₁.world.made)
    (m₂ : x₂.world.made = u₂.world.made) (r : x₁.world.rest = x₂.world.rest) :
    Good spec β x₁ x₂ ∧ Frame' β₀ z₁ z₂ β w₁.records w₂.records := by
  simp only [Conf.synced, List.all_eq_true] at s
  have low₁ : ∀ k ∈ β, k.left.1 < u₁.records.size := fun k m => by obtain ⟨_, e, _⟩ := h.good.holds k m; exact cellAt_lt e
  have holds : ∀ k ∈ β, Holds w₁.records w₂.records k := by
    intro k m
    rcases Classical.em (own₁ k.left) with o | n₁
    · obtain ⟨e, me, i⟩ := h.shared₁ k m o
      exact (agrees_ok (s e me) a b i).1
    · rcases Classical.em (∃ q, k.right = some q ∧ own₂ q) with ⟨q, eq, o⟩ | n₂
      · obtain ⟨e, me, i⟩ := h.shared₂ k m q eq o
        exact (agrees_ok (s e me) a b i).1
      · obtain ⟨v, ev, cv, rv, iv, nv⟩ := h.good.holds k m
        refine ⟨v, by rw [h.touch₁.same _ (low₁ k m) n₁]; exact ev, cv, fun q eq => ?_, iv, nv⟩
        rw [h.touch₂.same _ (cellAt_lt (rv q eq)) fun o => n₂ ⟨q, eq, o⟩]
        exact rv q eq
  refine ⟨⟨r, by rw [m₁, m₂]; exact h.good.size, fun i x y ex ey => ?_, h.good.apart, by rw [e₁, e₂]; exact holds⟩,
    ⟨h.frame.sub, h.frame.new, h.frame.grown₁.trans h.touch₁.grown, h.frame.grown₂.trans h.touch₂.grown, fun l lt n => ?_, fun l lt n => ?_,
      fun k m v v' ev ev' => ?_⟩⟩
  · rw [m₁] at ex; rw [m₂] at ey
    obtain ⟨ec, t, et, cap⟩ := h.good.made i x y ex ey
    rw [e₁, e₂]
    exact ⟨ec, t, et, cap.grown (fun _ m => m) h.touch₁.grown h.touch₂.grown⟩
  · rw [h.touch₁.same l (Nat.lt_of_lt_of_le lt h.frame.grown₁.size) ?_, h.frame.alone₁ l lt n]
    intro o; obtain ⟨k, m, e⟩ := h.old₁ l o lt; exact n k m e
  · rw [h.touch₂.same l (Nat.lt_of_lt_of_le lt h.frame.grown₂.size) ?_, h.frame.alone₂ l lt n]
    intro o; obtain ⟨k, m, e⟩ := h.old₂ l o lt; exact n k m e
  · obtain ⟨u, eu, _⟩ := h.frame.grown₁.cell ev
    have ku := h.frame.kept k m v u ev eu
    have mk := h.frame.sub k m
    rcases Classical.em (own₁ k.left) with o | n₁
    · obtain ⟨e, me, i⟩ := h.shared₁ k mk o
      obtain ⟨k', mk', i', no, yes⟩ := h.listed e me
      have same : k' = k := h.good.apart k' mk' k mk (.inl (Prod.ext (by have := i'.1; rw [i.1] at this; injection this with this; exact this.symm) (i'.2.1.symm.trans i.2.1)))
      subst same
      cases eo : e.outer with
      | false => have := no eo; have := hz _ m; omega
      | true =>
        obtain ⟨_, u', eu', wu⟩ := yes eo
        rw [eu] at eu'; cases eu'
        have q := (agrees_ok (s e me) a b i).2 v' ev' eo
        refine ⟨?_, fun f => ?_⟩
        · rw [q.1, ← ku.1, wu]; simp
        · rw [q.2 f, ← wu, ku.2 f]
    · rw [h.touch₁.same _ (low₁ k mk) n₁, eu] at ev'
      cases ev'
      exact ku

/-- Where no function was made since either -/
theorem synced_ok (hz : ∀ k ∈ β₀, k.left.1 < z₁.size) {ρ : Valuation} {c : Conf} {w₁ w₂ : St W} {β : List Link} {u₁ u₂ : St W} {own₁ own₂ : Loc → Prop}
    (h : Held spec β₀ z₁ z₂ ρ c w₁ w₂ β u₁ u₂ own₁ own₂) (np : c.pending = []) (a : StoreOk ρ c.a.store w₁.records)
    (b : StoreOk ρ c.b.store w₂.records) (s : c.synced = true) : Good spec β w₁ w₂ ∧ Frame' β₀ z₁ z₂ β w₁.records w₂.records :=
  based_ok hz h a b s rfl rfl (by rw [h.world₁, np]; simp) (by rw [h.world₂, np]; simp) h.rest

/-! ## After the platform was asked for something -/

/-- What a shared binding that has a value has then: the `j`th new symbol, unless it is known -/
def nextValue (base j : Nat) (e : Entry) (t : T) : T := match e.flags.number with
  | some n => .val (.num n)
  | none => if e.flags.fixed then t else .sym (base + j)

def renewCell (sel : Entry → Option (Nat × Key)) (sh : List (Entry × Nat)) (base id : Nat) (k : Key) (c : Cell T) : Cell T :=
  match sh.find? fun p => sel p.1 == some (id, k) with
  | some (e, j) => { c with value := c.value.map (nextValue base j e) }
  | none => c

def renewStore (sel : Entry → Option (Nat × Key)) (sh : List (Entry × Nat)) (base : Nat) (store : List SRec) : List SRec :=
  store.map fun r => { r with cells := r.cells.map fun p => (p.1, renewCell sel sh base r.id p.1 p.2) }

theorem cellOf_keyed {V : Type} (g : Key → Cell V → Cell V) (k : Key) : ∀ cells : List (Key × Cell V),
    cellOf (cells.map fun p => (p.1, g p.1 p.2)) k = (cellOf cells k).map (g k)
  | [] => rfl
  | (k', c) :: rest => by
    simp only [List.map_cons, cellOf]
    split
    · next e => subst e; rfl
    · exact cellOf_keyed g k rest

theorem renew_mine {sel : Entry → Option (Nat × Key)} {sh : List (Entry × Nat)} {base : Nat} {store : List SRec} {ρ : Valuation} {l : Loc}
    (m : Mine ρ (renewStore sel sh base store) l) : Mine ρ store l := by
  obtain ⟨r', m, e, k⟩ := m
  obtain ⟨r, mr, rfl⟩ := List.mem_map.1 m
  simp only [cellOf_keyed (fun k c => renewCell sel sh base r.id k c), Option.isSome_map] at k
  exact ⟨r, mr, e, k⟩

theorem renew_ok {sel : Entry → Option (Nat × Key)} {sh : List (Entry × Nat)} {base : Nat} {store : List SRec} {ρ : Valuation} {recs recs' : Array Rec}
    (ok : StoreOk ρ store recs) (g : Grown recs recs')
    (found : ∀ p ∈ sh, ∀ r ∈ store, ∀ k c a, sel p.1 = some (r.id, k) → ρ r.id = .record a → cellOf r.cells k = some c →
      ∃ c', cellAt recs' (a, k) = some c' ∧ c'.value = (c.value.map (nextValue base p.2 p.1)).map (T.eval ρ))
    (not : ∀ r ∈ store, ∀ k a, (cellOf r.cells k).isSome = true → ρ r.id = .record a → (∀ p ∈ sh, sel p.1 ≠ some (r.id, k)) →
      cellAt recs' (a, k) = cellAt recs (a, k)) : StoreOk ρ (renewStore sel sh base store) recs' := by
  constructor
  · intro r' m
    obtain ⟨r, mr, rfl⟩ := List.mem_map.1 m
    obtain ⟨a, x, o⟩ := ok.each r mr
    obtain ⟨x', e', px, kx⟩ := g a x o.is
    refine ⟨a, x', o.id, e', fun k c ec => ?_, fun w k ec => ?_, fun t e => by rw [px]; exact o.parent t e, fun f mf => ?_⟩
    · simp only [cellOf_keyed (fun k c => renewCell sel sh base r.id k c)] at ec
      obtain ⟨c₀, ec₀, rfl⟩ := Option.map_eq_some_iff.1 ec
      clear ec
      rename cellOf r.cells k = some c₀ => ec
      have was := o.cells k c₀ ec
      have here : ∀ c', cellAt recs' (a, k) = some c' ↔ cellOf x'.cells k = some c' := by
        intro c'; simp only [cellAt, e', Option.bind_some]
      unfold renewCell
      split
      · next e j q =>
        have mq := List.mem_of_find?_eq_some q
        have sq := List.find?_some q
        simp only [beq_iff_eq] at sq
        obtain ⟨c', at_, v⟩ := found _ mq r mr k c₀ a sq o.id ec
        rw [here] at at_
        have kk := kx k
        rw [at_, was] at kk
        simp only [Option.map_some, Option.some.injEq, Cell.map] at kk
        rw [at_]
        cases c'
        simp only at v kk
        simp only [Cell.map, v, kk]
      · next q =>
        rw [← here, not r mr k a (by rw [ec]; rfl) o.id fun p mp e => ?_]
        · simp only [cellAt, o.is, Option.bind_some]; exact was
        · have := List.find?_eq_none.1 q p mp
          simp only [beq_iff_eq] at this
          exact this e
    · simp only [cellOf_keyed (fun k c => renewCell sel sh base r.id k c), Option.map_eq_none_iff] at ec
      have kk := kx k
      rw [o.whole w k ec] at kk
      simpa using kk
    · obtain ⟨u, f, l⟩ := o.finds f mf; exact ⟨u, f.grown g, l⟩
  · intro r' mr' s' ms' ne e
    obtain ⟨r, mr, rfl⟩ := List.mem_map.1 mr'
    obtain ⟨s, ms, rfl⟩ := List.mem_map.1 ms'
    obtain ⟨w, w', d⟩ := ok.apart r mr s ms ne e
    refine ⟨w, w', fun k kn => ?_⟩
    simp only [cellOf_keyed (fun k c => renewCell sel sh base r.id k c), Option.isSome_map] at kn
    simp only [cellOf_keyed (fun k c => renewCell sel sh base s.id k c), d k kn, Option.map_none]

/-- The pair after the platform was asked for something; what it gave is the symbol `c.K.size`. -/
def Conf.renewed (c : Conf) (t : Tags) : Conf :=
  let sh := c.shared.zipIdx
  let a := renewStore (some ·.left) sh (c.K.size + 1) c.a.store
  { K := c.K.push t ++ Array.replicate c.shared.length anyTag
    facts := c.facts
    a := ⟨c.a.state, a⟩
    b := ⟨c.b.state, renewStore (·.right) sh (c.K.size + 1) c.b.store⟩
    shared := c.shared.map fun e => { e with was := (valueOf a e.left).bind (·.value) }
    unsure := c.unsure }

/-- What a shared binding has, by the symbol of its record -/
def seen (ρ : Valuation) (recs : Array Rec) (e : Entry) : Value := match ρ e.left.1 with
  | .record a => ((cellAt recs (a, e.left.2)).bind (·.value)).getD .undef
  | _ => .undef

/-- The symbols after the platform was asked for something -/
def after (c : Conf) (ρ : Valuation) (v : Value) (recs : Array Rec) : Valuation := fun i =>
  if i < c.K.size then ρ i else if i = c.K.size then v else match c.shared[i - (c.K.size + 1)]? with
    | some e => seen ρ recs e
    | none => .undef

theorem after_agree (c : Conf) (ρ : Valuation) (v : Value) (recs : Array Rec) : Agree c.K.size ρ (after c ρ v recs) := by
  intro i l; simp only [after, l, ite_true]
theorem after_value (c : Conf) (ρ : Valuation) (v : Value) (recs : Array Rec) : after c ρ v recs c.K.size = v := by simp [after]
theorem after_seen (c : Conf) (ρ : Valuation) (v : Value) (recs : Array Rec) {j : Nat} {e : Entry} (h : c.shared[j]? = some e) :
    after c ρ v recs (c.K.size + 1 + j) = seen ρ recs e := by
  have a : ¬ c.K.size + 1 + j < c.K.size := by omega
  have b : ¬ c.K.size + 1 + j = c.K.size := by omega
  have d : c.K.size + 1 + j - (c.K.size + 1) = j := by omega
  simp only [after, a, b, d, ite_false, h]

theorem renewed_size (c : Conf) (t : Tags) : (c.renewed t).K.size = c.K.size + 1 + c.shared.length := by
  simp [Conf.renewed]

theorem after_fits {c : Conf} {ρ : Valuation} (h : T.Fits c.K ρ) {v : Value} {t : Tags} (m : v.tag ∈ t) (recs : Array Rec) :
    T.Fits (c.renewed t).K (after c ρ v recs) := by
  intro i t' e
  simp only [Conf.renewed] at e
  rcases Nat.lt_trichotomy i c.K.size with l | l | l
  · rw [Array.getElem?_append_left (by simp; omega), Array.getElem?_push_lt l] at e
    rw [after_agree c ρ v recs i l]
    exact h i t' (by rw [Array.getElem?_eq_getElem l]; exact e)
  · subst l
    rw [Array.getElem?_append_left (by simp)] at e
    simp at e
    rw [after_value, ← e]; exact m
  · rw [Array.getElem?_append_right (by simp; omega), Array.getElem?_replicate] at e
    split at e
    · cases e; exact mem_anyTag _
    · cases e

theorem renewed_ok (hz : ∀ k ∈ β₀, k.left.1 < z₁.size) {ρ : Valuation} {c : Conf} {w₁ w₂ : St W} {β : List Link} {u₁ u₂ : St W} {own₁ own₂ : Loc → Prop}
    (held : ∀ ρ', Agree c.K.size ρ ρ' → Held spec β₀ z₁ z₂ ρ' c w₁ w₂ β u₁ u₂ own₁ own₂) (ids : IdsOk c)
    (a : ∀ ρ', Agree c.K.size ρ ρ' → StoreOk ρ' c.a.store w₁.records) (b : ∀ ρ', Agree c.K.size ρ ρ' → StoreOk ρ' c.b.store w₂.records)
    (np : c.pending = []) (s : c.synced = true) {β' : List Link} {v₁ v₂ : St W} (g : Good spec β' v₁ v₂)
    (f : Frame' β w₁.records w₂.records β' v₁.records v₂.records) (v : Value) (t : Tags) :
    let ρ₁ := after c ρ v v₁.records
    let c' := c.renewed t
    (∀ ρ', Agree c'.K.size ρ₁ ρ' → StoreOk ρ' c'.a.store v₁.records) ∧ (∀ ρ', Agree c'.K.size ρ₁ ρ' → StoreOk ρ' c'.b.store v₂.records) ∧
      IdsOk c' ∧ ∃ β u₁ u₂ own₁ own₂, ∀ ρ', Agree c'.K.size ρ₁ ρ' → Held spec β₀ z₁ z₂ ρ' c' v₁ v₂ β u₁ u₂ own₁ own₂ := by
  intro ρ₁ c'
  have grow : c.K.size ≤ c'.K.size := by rw [renewed_size]; omega
  have h₀ := held ρ (.refl _ _)
  obtain ⟨gw, fw⟩ := synced_ok hz h₀ np (a ρ (.refl _ _)) (b ρ (.refl _ _)) s
  have syn := s
  simp only [Conf.synced, List.all_eq_true] at syn
  have back : ∀ ρ', Agree c'.K.size ρ₁ ρ' → Agree c.K.size ρ ρ' := fun ρ' x => (after_agree c ρ v _).trans grow x
  have low₁ : ∀ k ∈ β, k.left.1 < w₁.records.size := fun k m => by obtain ⟨_, e, _⟩ := gw.holds k m; exact cellAt_lt e
  -- what a shared binding has now
  have now_ : ∀ ρ', Agree c'.K.size ρ₁ ρ' → ∀ (e : Entry) (j : Nat), c.shared[j]? = some e → ∀ k ∈ β, e.Is ρ' k → ∀ p : Cell T,
      (∃ q, cellAt w₁.records k.left = some q ∧ q.value = p.value.map (T.eval ρ')) →
      ∃ q', cellAt v₁.records k.left = some q' ∧ q'.value = (p.value.map (nextValue (c.K.size + 1) j e)).map (T.eval ρ') := by
    rintro ρ' x e j ej k mk i p ⟨q, eq, vq⟩
    obtain ⟨q', eq', _⟩ := f.grown₁.cell eq
    have kp := f.kept k mk q q' eq eq'
    refine ⟨q', eq', ?_⟩
    cases ep : p.value with
    | none =>
      rw [ep] at vq
      have := kp.1
      rw [vq] at this
      simpa using this
    | some t =>
      rw [ep] at vq
      have some_ : q'.value.isSome = true := by rw [kp.1, vq]; rfl
      obtain ⟨y, ey⟩ := Option.isSome_iff_exists.1 some_
      simp only [Option.map_some, nextValue]
      split
      · next n en =>
        obtain ⟨q₂, e₂, _, _, _, nn⟩ := g.holds k (f.sub k mk)
        rw [eq'] at e₂; cases e₂
        rw [i.2.2.1] at en
        rw [ey, nn n en y ey]; rfl
      · split
        · next fx => rw [i.2.2.1] at fx; rw [kp.2 fx, vq]; rfl
        · have lj : j < c.shared.length := by
            rcases Nat.lt_or_ge j c.shared.length with l | l
            · exact l
            · rw [List.getElem?_eq_none l] at ej; cases ej
          have low := ids.shared e (List.mem_of_getElem? ej)
          have : ρ e.left.1 = .record k.left.1 := by rw [← back ρ' x _ low.1]; exact i.1
          simp only [T.eval]
          rw [x _ (by rw [renewed_size]; omega), show ρ₁ (c.K.size + 1 + j) = seen ρ v₁.records e from after_seen c ρ v _ ej, ey]
          simp only [seen, this, i.2.1]
          rw [show (k.left.1, k.left.2) = k.left from rfl, eq']
          simp only [Option.bind_some, ey, Option.getD_some]
  have members : ∀ {p : Entry × Nat}, p ∈ c.shared.zipIdx → c.shared[p.2]? = some p.1 := fun m => List.mem_zipIdx_iff_getElem?.1 m
  have storeA : ∀ ρ', Agree c'.K.size ρ₁ ρ' → StoreOk ρ' c'.a.store v₁.records := by
    intro ρ' x
    have hρ := held ρ' (back ρ' x)
    have aρ := a ρ' (back ρ' x)
    refine renew_ok aρ f.grown₁ (fun p mp r mr k y i es ei ey => ?_) fun r mr k i kn ei no => ?_
    · have ej := members mp
      obtain ⟨l, ml, il, _⟩ := hρ.listed p.1 (List.mem_of_getElem? ej)
      injection es with es
      have el : l.left = (i, k) := by
        refine Prod.ext ?_ (by rw [← il.2.1, es])
        have := il.1; rw [es] at this; simp only at this
        rw [ei] at this; injection this with this; exact this.symm
      have := now_ ρ' x p.1 p.2 ej l ml il y ⟨y.map (T.eval ρ'), by
        obtain ⟨b, z, o⟩ := aρ.each r mr
        have eb := o.id; rw [ei] at eb; cases eb
        rw [el]; simp only [cellAt, o.is, Option.bind_some]; exact o.cells _ _ ey, rfl⟩
      rw [el] at this
      exact this
    · refine f.alone₁ (i, k) ?_ fun l ml el => ?_
      · obtain ⟨b, z, o⟩ := aρ.each r mr
        have eb := o.id; rw [ei] at eb; cases eb; exact got_lt o.is
      · obtain ⟨e, me, ie⟩ := hρ.shared₁ l ml (hρ.mine₁ _ (by rw [el]; exact ⟨r, mr, ei, kn⟩))
        obtain ⟨j, ej⟩ := List.getElem?_of_mem me
        obtain ⟨y, ey⟩ := agrees_known (syn e me)
        have ek : e.left.2 = k := by rw [ie.2.1, el]
        have := known_apart aρ mr kn ey ek (by rw [ei, ie.1, el])
        exact no (e, j) (List.mem_zipIdx_iff_getElem?.2 ej) (congrArg some (Prod.ext this.symm ek))
  have storeB : ∀ ρ', Agree c'.K.size ρ₁ ρ' → StoreOk ρ' c'.b.store v₂.records := by
    intro ρ' x
    have hρ := held ρ' (back ρ' x)
    have bρ := b ρ' (back ρ' x)
    refine renew_ok bρ f.grown₂ (fun p mp r mr k y i es ei ey => ?_) fun r mr k i kn ei no => ?_
    · have ej := members mp
      obtain ⟨l, ml, il, _⟩ := hρ.listed p.1 (List.mem_of_getElem? ej)
      obtain ⟨q, eq, hq, kq⟩ := il.right' es
      simp only at hq kq
      rw [ei] at hq
      have eq₂ : q = (i, k) := Prod.ext (by injection hq with hq; exact hq.symm) kq.symm
      subst eq₂
      obtain ⟨u, eu, _, ru, _⟩ := gw.holds l ml
      have here : cellAt w₂.records (i, k) = some (y.map (T.eval ρ')) := by
        obtain ⟨b, z, o⟩ := bρ.each r mr
        have eb := o.id; rw [ei] at eb; cases eb
        simp only [cellAt, o.is, Option.bind_some]; exact o.cells _ _ ey
      have vu : u.value = y.value.map (T.eval ρ') := by
        have := ru _ eq; rw [here] at this
        simp only [Option.some.injEq] at this
        have := congrArg Cell.value this
        exact this.symm
      obtain ⟨u', eu', vu'⟩ := now_ ρ' x p.1 p.2 ej l ml il y ⟨u, eu, vu⟩
      obtain ⟨u₂, e₂, _, r₂, _⟩ := g.holds l (f.sub l ml)
      rw [eu'] at e₂; cases e₂
      exact ⟨_, r₂ _ eq, vu'⟩
    · refine f.alone₂ (i, k) ?_ fun l ml el => ?_
      · obtain ⟨b, z, o⟩ := bρ.each r mr
        have eb := o.id; rw [ei] at eb; cases eb; exact got_lt o.is
      · obtain ⟨e, me, ie⟩ := hρ.shared₂ l ml _ el (hρ.mine₂ _ ⟨r, mr, ei, kn⟩)
        obtain ⟨j, ej⟩ := List.getElem?_of_mem me
        obtain ⟨p, ep, hp, kp⟩ := ie.right el
        obtain ⟨y, ey⟩ := agrees_right (syn e me) ep
        have := known_apart bρ mr kn ey kp (by rw [ei, hp])
        exact no (e, j) (List.mem_zipIdx_iff_getElem?.2 ej) (ep.trans (congrArg some (Prod.ext this.symm kp)))
  have below : ∀ {store : List SRec} (sel : Entry → Option (Nat × Key)), Below c.K.size store →
      Below c'.K.size (renewStore sel c.shared.zipIdx (c.K.size + 1) store) := by
    intro store sel x r m
    obtain ⟨q, mq, rfl⟩ := List.mem_map.1 m
    exact Nat.lt_of_lt_of_le (x q mq) grow
  have ids' : IdsOk c' := by
    refine ⟨below _ ids.a, below _ ids.b, fun e m => ?_, fun e m => ?_⟩
    · obtain ⟨q, mq, rfl⟩ := List.mem_map.1 m
      exact ⟨Nat.lt_of_lt_of_le (ids.shared q mq).1 grow, fun p ep => Nat.lt_of_lt_of_le ((ids.shared q mq).2 p ep) grow⟩
    · exact ⟨Nat.lt_of_lt_of_le (ids.unsure e m).1 grow, fun p ep => Nat.lt_of_lt_of_le ((ids.unsure e m).2 p ep) grow⟩
  have ag := after_agree c ρ v v₁.records
  refine ⟨storeA, storeB, ids', held_new rfl g (fw.trans f) ids' (fun l m => ?_) (fun l m => ?_) (fun e m => ?_) fun e m => ?_⟩
  · have m := (renew_mine m).agree ids.a ag
    refine ⟨h₀.old₁ l (h₀.mine₁ l m), fun k mk el => ?_⟩
    rcases f.new k mk with mk | ⟨late, _⟩
    · obtain ⟨e, me, i⟩ := h₀.shared₁ k mk (h₀.mine₁ _ (by rw [el]; exact m))
      exact ⟨_, List.mem_map.2 ⟨e, me, rfl⟩, i.agree (ids.shared e me) ag⟩
    · obtain ⟨r, mr, er, _⟩ := m
      obtain ⟨b, x, o⟩ := (a ρ (.refl _ _)).each r mr
      have eb := o.id; rw [er] at eb; injection eb with eb
      have := got_lt o.is
      rw [el] at late; omega
  · have m := (renew_mine m).agree ids.b ag
    refine ⟨h₀.old₂ l (h₀.mine₂ l m), fun k mk el => ?_⟩
    rcases f.new k mk with mk | ⟨_, late⟩
    · obtain ⟨e, me, i⟩ := h₀.shared₂ k mk _ el (h₀.mine₂ _ m)
      exact ⟨_, List.mem_map.2 ⟨e, me, rfl⟩, i.agree (ids.shared e me) ag⟩
    · obtain ⟨r, mr, er, _⟩ := m
      obtain ⟨b, x, o⟩ := (b ρ (.refl _ _)).each r mr
      have eb := o.id; rw [er] at eb; injection eb with eb
      have := got_lt o.is
      have := late l el; omega
  · obtain ⟨q, mq, rfl⟩ := List.mem_map.1 m
    obtain ⟨k, mk, i, no, yes⟩ := h₀.listed q mq
    have i₁ := i.agree (ids.shared q mq) ag
    refine ⟨k, f.sub k mk, i₁, no, fun o => ⟨(yes o).1, ?_⟩⟩
    obtain ⟨y, ey⟩ := agrees_known (syn q mq)
    -- it is known after as it was before
    have known : ∃ y', valueOf c'.a.store q.left = some y' := by
      unfold valueOf at ey ⊢
      have fd : (c'.a.store.find? fun r => r.id == q.left.1) = (c.a.store.find? fun r => r.id == q.left.1).map fun r =>
          { r with cells := r.cells.map fun p => (p.1, renewCell (some ·.left) c.shared.zipIdx (c.K.size + 1) r.id p.1 p.2) } := by
        simp only [c', Conf.renewed, renewStore, List.find?_map]; rfl
      rw [fd]
      cases fr : c.a.store.find? fun r => r.id == q.left.1 with
      | none => rw [fr] at ey; cases ey
      | some r =>
        rw [fr] at ey
        simp only [Option.bind_some] at ey
        simp only [Option.map_some, Option.bind_some, cellOf_keyed (fun k c' => renewCell (some ·.left) c.shared.zipIdx (c.K.size + 1) r.id k c'), ey]
        exact ⟨_, rfl⟩
    obtain ⟨y', ey'⟩ := known
    obtain ⟨u, eu, _⟩ := g.holds k (f.sub k mk)
    refine ⟨u, eu, fun ρ' x => ?_⟩
    have := valueOf_ok (storeA ρ' x) ey' ((i₁.agree ⟨(ids'.shared _ m).1, (ids'.shared _ m).2⟩ x).1)
    rw [i.2.1, show (k.left.1, k.left.2) = k.left from rfl, eu] at this
    cases this
    show _ = ((valueOf c'.a.store q.left).bind (·.value)).map _
    rw [ey']; rfl
  · obtain ⟨k, mk, i, n₁, n₂⟩ := h₀.unsure e m
    exact ⟨k, mk, i.agree (ids.unsure e m) ag, fun x => n₁ (h₀.mine₁ _ ((renew_mine x).agree ids.a ag)),
      fun q eq x => n₂ q eq (h₀.mine₂ _ ((renew_mine x).agree ids.b ag))⟩

end
end Js

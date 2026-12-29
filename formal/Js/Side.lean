/-
One side of what the checker looks at: a state of a machine over terms, and
what is known of the records that are still of use, each by the symbol that
stands for it. A record the function has made is known in whole. Of one around
the function only some bindings are, and where names lead from it.

`silent` takes a step that needs nothing of the world, and `silent_ok` says it
is the step the machine takes on the values the terms stand for, whatever those
are, and that it writes no binding but one that is known.
-/
import Js.Sym
import Js.Shared
namespace Js

structure SRec where
  id : Nat
  parent : Option T
  cells : List (Key × Cell T)
  whole : Bool := true                       -- it has no binding but these
  finds : List (Key × Option Nat) := []      -- which record a name is found in from here, or none
  deriving DecidableEq

structure Side (S : Type) where
  state : S
  store : List SRec

/-- Two valuations that say the same of the first `n` symbols -/
def Agree (n : Nat) (ρ ρ' : Valuation) : Prop := ∀ i, i < n → ρ' i = ρ i

theorem Agree.refl (n : Nat) (ρ : Valuation) : Agree n ρ ρ := fun _ _ => rfl
theorem Agree.trans {n m : Nat} {a b c : Valuation} (l : n ≤ m) (x : Agree n a b) (y : Agree m b c) : Agree n a c :=
  fun i h => (y i (Nat.lt_of_lt_of_le h l)).trans (x i h)

theorem fits_agree {K : T.Kinds} {ρ ρ' : Valuation} (h : T.Fits K ρ) (a : Agree K.size ρ ρ') : T.Fits K ρ' := by
  intro i t e
  rw [a i (got_lt e)]
  exact h i t e

/-- Which record a symbol for one stands for -/
def Leads (ρ : Valuation) : Option Nat → Option Nat → Prop
  | none, none => True
  | some i, some b => ρ i = .record b
  | _, _ => False

/-- What is known of a record is so of the one its symbol stands for. -/
structure RecordOk (ρ : Valuation) (recs : Array Rec) (r : SRec) (a : Nat) (x : Rec) : Prop where
  id : ρ r.id = .record a
  is : recs[a]? = some x
  cells : ∀ k c, cellOf r.cells k = some c → cellOf x.cells k = some (c.map (T.eval ρ))
  whole : r.whole = true → ∀ k, cellOf r.cells k = none → cellOf x.cells k = none
  parent : ∀ t, r.parent = some t → x.parent = t.eval ρ ∧ ∀ b, t.eval ρ = .record b → b < a
  finds : ∀ p ∈ r.finds, ∃ u, Finds recs p.1 (.record a) u ∧ Leads ρ p.2 u

structure StoreOk (ρ : Valuation) (store : List SRec) (recs : Array Rec) : Prop where
  each : ∀ r ∈ store, ∃ a x, RecordOk ρ recs r a x
  /-- Two may be one record only where no binding is known of both. -/
  apart : ∀ r ∈ store, ∀ q ∈ store, r.id ≠ q.id → ρ r.id = ρ q.id →
    r.whole = false ∧ q.whole = false ∧ ∀ k, (cellOf r.cells k).isSome = true → cellOf q.cells k = none

/-- A binding that is known -/
def Mine (ρ : Valuation) (store : List SRec) (l : Loc) : Prop := ∃ r ∈ store, ρ r.id = .record l.1 ∧ (cellOf r.cells l.2).isSome = true

/-- What takes a machine over terms to one over values -/
structure Carries {S S' : Type} (mt : Machine T S) (mv : Machine Value S') (map : (T → Value) → S → S') : Prop where
  step : ∀ ρ s, mv.step (map (T.eval ρ) s) = (mt.step s).map (T.eval ρ) (map (T.eval ρ))
  deliver : ∀ ρ s v, map (T.eval ρ) (mt.deliver s v) = mv.deliver (map (T.eval ρ) s) (v.eval ρ)
  raise : ∀ ρ s v, map (T.eval ρ) (mt.raise s v) = mv.raise (map (T.eval ρ) s) (v.eval ρ)

/-- `s` is what the side stands for, whatever the symbols are that are still to come. -/
def SideOk {S S' : Type} (map : (T → Value) → S → S') (n : Nat) (ρ : Valuation) (side : Side S) (s : S') (recs : Array Rec) : Prop :=
  ∀ ρ', Agree n ρ ρ' → map (T.eval ρ') side.state = s ∧ StoreOk ρ' side.store recs

theorem SideOk.later {S S' : Type} {map : (T → Value) → S → S'} {n m : Nat} {ρ ρ₁ : Valuation} {side : Side S} {s : S'} {recs : Array Rec}
    (h : SideOk map n ρ side s recs) (l : n ≤ m) (a : Agree n ρ ρ₁) : SideOk map m ρ₁ side s recs :=
  fun ρ' b => h ρ' (a.trans l b)

/-! ## Bindings -/

theorem cellOf_map {V V' : Type} (g : V → V') (k : Key) : ∀ cells : List (Key × Cell V), cellOf (mapCells g cells) k = (cellOf cells k).map (Cell.map g)
  | [] => rfl
  | (k', c) :: rest => by
    simp only [mapCells, List.map_cons, cellOf]
    split
    · rfl
    · exact cellOf_map g k rest

def writeCell {V : Type} (cells : List (Key × Cell V)) (k : Key) : Option V → List (Key × Cell V)
  | some v => putCell cells k v
  | none => blankCell cells k

theorem cellOf_write {V : Type} (k : Key) (o : Option V) (k' : Key) : ∀ cells : List (Key × Cell V),
    cellOf (writeCell cells k o) k' = if k' = k then (cellOf cells k).map (fun c => { c with value := o }) else cellOf cells k'
  | [] => by cases o <;> simp [writeCell, putCell, blankCell, cellOf]
  | (i, c) :: rest => by
    have ih := cellOf_write k o k' rest
    by_cases q : i = k
    · subst q
      by_cases p : k' = i
      · subst p; cases o <;> simp [writeCell, putCell, blankCell, cellOf]
      · have : ¬ i = k' := fun e => p e.symm
        cases o <;> simp [writeCell, putCell, blankCell, cellOf, p, this]
    · have e : cellOf (writeCell ((i, c) :: rest) k o) k' = if i = k' then some c else cellOf (writeCell rest k o) k' := by
        cases o <;> simp [writeCell, putCell, blankCell, cellOf, q]
      rw [e, ih]
      by_cases p : k' = k
      · subst p; simp [cellOf, q]
      · simp [cellOf, p]

/-- `r` with a binding of the record `a` written -/
def written (recs : Array Rec) (a : Nat) (k : Key) (o : Option Value) : Array Rec := recs.modify a fun r => { r with cells := writeCell r.cells k o }

theorem written_grown (recs : Array Rec) (a : Nat) (k : Key) (o : Option Value) : Grown recs (written recs a k o) := by
  intro b x e
  unfold written
  rw [Array.getElem?_modify, e]
  split
  · refine ⟨_, rfl, rfl, fun k' => ?_⟩
    simp only [cellOf_write]
    split
    · next q => subst q; cases cellOf x.cells k' <;> rfl
    · rfl
  · exact ⟨x, rfl, rfl, fun _ => rfl⟩

theorem written_other (recs : Array Rec) (a : Nat) (k : Key) (o : Option Value) (l : Loc) (n : l ≠ (a, k)) : cellAt (written recs a k o) l = cellAt recs l := by
  unfold written cellAt
  rw [Array.getElem?_modify]
  split
  · next q =>
    cases recs[l.1]? with
    | none => rfl
    | some x =>
      simp only [Option.map_some, Option.bind_some, cellOf_write]
      split
      · next p => exact absurd (Prod.ext q.symm p) n
      · rfl
  · rfl

/-- Only these bindings are written, of those there were. -/
structure Touches (mine : Loc → Prop) (r r' : Array Rec) : Prop where
  grown : Grown r r'
  same : ∀ l : Loc, l.1 < r.size → ¬mine l → cellAt r' l = cellAt r l

theorem Touches.refl (mine : Loc → Prop) (r : Array Rec) : Touches mine r r := ⟨.refl _, fun _ _ _ => rfl⟩
theorem Touches.trans {mine : Loc → Prop} {a b c : Array Rec} (x : Touches mine a b) (y : Touches mine b c) : Touches mine a c :=
  ⟨x.grown.trans y.grown, fun l q n => (y.same l (Nat.lt_of_lt_of_le q x.grown.size) n).trans (x.same l q n)⟩
theorem Touches.imp {mine mine' : Loc → Prop} {a b : Array Rec} (x : Touches mine a b) (i : ∀ l, mine l → mine' l) : Touches mine' a b :=
  ⟨x.grown, fun l q n => x.same l q fun m => n (i l m)⟩

theorem push_grown (recs : Array Rec) (x : Rec) : Grown recs (recs.push x) := by
  intro a y e
  refine ⟨y, ?_, rfl, fun _ => rfl⟩
  rw [Array.getElem?_push_lt (got_lt e)]
  rw [Array.getElem?_eq_getElem (got_lt e)] at e
  exact e

theorem push_touches (mine : Loc → Prop) (recs : Array Rec) (x : Rec) : Touches mine recs (recs.push x) := by
  refine ⟨push_grown _ _, fun l q _ => ?_⟩
  unfold cellAt
  rw [Array.getElem?_push_lt q, Array.getElem?_eq_getElem q]

theorem RecordOk.grown {ρ : Valuation} {recs recs' : Array Rec} {r : SRec} {a : Nat} {x : Rec} (o : RecordOk ρ recs r a x) (g : Grown recs recs')
    (same : ∀ k, (cellOf r.cells k).isSome = true → cellAt recs' (a, k) = cellAt recs (a, k)) : ∃ x', RecordOk ρ recs' r a x' := by
  obtain ⟨x', e', p, ks⟩ := g a x o.is
  refine ⟨x', o.id, e', fun k c q => ?_, fun w k q => ?_, fun t q => by rw [p]; exact o.parent t q, fun f m => ?_⟩
  · have s := same k (by rw [q]; rfl)
    simp only [cellAt, e', o.is, Option.bind_some] at s
    rw [s]; exact o.cells k c q
  · have := ks k
    rw [o.whole w k q] at this
    simpa using this
  · obtain ⟨u, f, l⟩ := o.finds f m; exact ⟨u, f.grown g, l⟩

/-! ## Records that are known -/

def look (store : List SRec) : T → Option SRec
  | .sym n => store.find? fun r => r.id == n
  | _ => none

theorem look_ok {store : List SRec} {t : T} {r : SRec} (e : look store t = some r) : r ∈ store ∧ t = .sym r.id := by
  cases t with
  | sym n =>
    simp only [look] at e
    have p := List.find?_some e
    simp only [beq_iff_eq] at p
    exact ⟨List.mem_of_find?_eq_some e, by rw [p]⟩
  | _ => cases e

def notRecord : T → Bool
  | .val (.record _) => false
  | .val _ => true
  | _ => false

theorem notRecord_ok {t : T} (h : notRecord t = true) (ρ : Valuation) (a : Nat) : t.eval ρ ≠ .record a := by
  unfold notRecord at h
  split at h
  · cases h
  · next v n => intro e; simp only [T.eval] at e; exact n a (by rw [e])
  · cases h

/-- The binding, if it is known, or that there is none -/
def SRec.at_ (r : SRec) (k : Key) : Option (Option (Cell T)) := match cellOf r.cells k with
  | some c => some (some c)
  | none => if r.whole then some none else none

theorem RecordOk.at_ {ρ : Valuation} {recs : Array Rec} {r : SRec} {a : Nat} {x : Rec} (o : RecordOk ρ recs r a x) {k : Key} {u : Option (Cell T)}
    (e : r.at_ k = some u) : cellOf x.cells k = u.map (Cell.map (T.eval ρ)) := by
  unfold SRec.at_ at e
  split at e
  · next c q => cases e; exact o.cells k c q
  · next q =>
    split at e
    · next w => cases e; exact o.whole w k q
    · cases e

theorem SRec.at_some {r : SRec} {k : Key} {c : Cell T} (e : r.at_ k = some (some c)) : cellOf r.cells k = some c := by
  unfold SRec.at_ at e
  split at e
  · next q => cases e; exact q
  · split at e <;> cases e

def findsOf (finds : List (Key × Option Nat)) (k : Key) : Option (Option Nat) := (finds.find? fun p => p.1 == k).map (·.2)

theorem findsOf_mem {finds : List (Key × Option Nat)} {k : Key} {u : Option Nat} (e : findsOf finds k = some u) : (k, u) ∈ finds := by
  unfold findsOf at e
  obtain ⟨p, q, e⟩ := Option.map_eq_some_iff.1 e
  have := List.find?_some q
  simp only [beq_iff_eq] at this
  subst e; subst this
  exact List.mem_of_find?_eq_some q

/-- The record from `t` out that has `k`, if where that is can be told -/
def walk (store : List SRec) (k : Key) : Nat → T → Option (Option Nat)
  | 0, _ => none
  | n + 1, t =>
    if notRecord t then some none else
    match look store t with
    | some r => match findsOf r.finds k with
      | some u => some u
      | none => match r.at_ k with
        | some (some _) => some (some r.id)
        | some none => match r.parent with
          | some p => walk store k n p
          | none => none
        | none => none
    | none => none

theorem walk_ok {store : List SRec} {recs : Array Rec} {ρ : Valuation} (h : StoreOk ρ store recs) {k : Key} :
    ∀ {n : Nat} {t : T} {res : Option Nat}, walk store k n t = some res → ∃ u, Finds recs k (t.eval ρ) u ∧ Leads ρ res u := by
  intro n
  induction n with
  | zero => intro t res e; cases e
  | succ n ih =>
    intro t res e
    simp only [walk] at e
    split at e
    · next q => cases e; exact ⟨none, .nowhere (notRecord_ok q ρ), trivial⟩
    · split at e
      · next r q =>
        obtain ⟨m, et⟩ := look_ok q
        obtain ⟨a, x, o⟩ := h.each r m
        have ev : t.eval ρ = .record a := by rw [et]; exact o.id
        rw [ev]
        split at e
        · next u f => cases e; exact o.finds _ (findsOf_mem f)
        · split at e
          · next c d => cases e; exact ⟨some a, .here o.is (by rw [o.at_ d]; rfl), o.id⟩
          · next d =>
            split at e
            · next p ep =>
              obtain ⟨u, f, l⟩ := ih e
              obtain ⟨xp, below⟩ := o.parent p ep
              exact ⟨u, .out o.is (by rw [o.at_ d]; rfl) (by rw [xp]; exact below) (by rw [xp]; exact f), l⟩
            · cases e
          · cases e
      · cases e

def update (store : List SRec) (id : Nat) (f : List (Key × Cell T) → List (Key × Cell T)) : List SRec :=
  store.map fun r => if r.id = id then { r with cells := f r.cells } else r

theorem update_ids {store : List SRec} {id : Nat} {f : List (Key × Cell T) → List (Key × Cell T)} {r : SRec} (m : r ∈ update store id f) :
    ∃ q ∈ store, q.id = r.id ∧ q.whole = r.whole ∧ ((q.id = id ∧ r.cells = f q.cells) ∨ (q.id ≠ id ∧ r = q)) := by
  obtain ⟨q, mq, rfl⟩ := List.mem_map.1 m
  refine ⟨q, mq, ?_⟩
  split
  · next e => exact ⟨rfl, rfl, .inl ⟨e, rfl⟩⟩
  · next e => exact ⟨rfl, rfl, .inr ⟨e, rfl⟩⟩

theorem writes_known {cells : List (Key × Cell T)} {k k' : Key} {o : Option T} (e : (cellOf (writeCell cells k o) k').isSome = true) :
    (cellOf cells k').isSome = true := by
  rw [cellOf_write] at e
  split at e
  · next q => subst q; simpa using e
  · exact e

theorem write_mine {store : List SRec} {ρ : Valuation} {id : Nat} {k : Key} {o : Option T} {l : Loc}
    (m : Mine ρ (update store id fun cells => writeCell cells k o) l) : Mine ρ store l := by
  obtain ⟨r, mr, e, s⟩ := m
  obtain ⟨q, mq, ei, _, h⟩ := update_ids mr
  refine ⟨q, mq, by rw [ei]; exact e, ?_⟩
  rcases h with ⟨_, h⟩ | ⟨_, h⟩
  · rw [h] at s; exact writes_known s
  · rw [← h]; exact s

theorem write_ok {store : List SRec} {recs : Array Rec} {ρ : Valuation} (h : StoreOk ρ store recs) {q : SRec} (m : q ∈ store)
    {a : Nat} (ea : ρ q.id = .record a) {k : Key} (kn : (cellOf q.cells k).isSome = true) (o : Option T) :
    StoreOk ρ (update store q.id fun cells => writeCell cells k o) (written recs a k (o.map (T.eval ρ))) := by
  have g := written_grown recs a k (o.map (T.eval ρ))
  constructor
  · intro r' mr'
    obtain ⟨r, mr, rfl⟩ := List.mem_map.1 mr'
    obtain ⟨b, x, ok⟩ := h.each r mr
    by_cases same : r.id = q.id
    · simp only [same, ite_true]
      have : b = a := by have := ok.id; rw [same, ea] at this; cases this; rfl
      subst this
      have at_ : (written recs b k (o.map (T.eval ρ)))[b]? = some { x with cells := writeCell x.cells k (o.map (T.eval ρ)) } := by
        unfold written; rw [Array.getElem?_modify]; simp only [ite_true, ok.is, Option.map_some]
      refine ⟨b, _, by simp only [same] at *; exact ea, at_, ?_, ?_, ok.parent, ?_⟩
      · intro k' c e
        simp only [cellOf_write] at e ⊢
        split
        · next p =>
          rw [ite_eq_left p] at e
          obtain ⟨c', e', rfl⟩ := Option.map_eq_some_iff.1 e
          rw [ok.cells k c' e']; rfl
        · next p => rw [ite_eq_right p] at e; exact ok.cells k' c e
      · intro w k' e
        simp only [cellOf_write] at e ⊢
        split
        · next p =>
          rw [ite_eq_left p] at e
          rw [ok.whole w k (by simpa using e)]; rfl
        · next p => rw [ite_eq_right p] at e; exact ok.whole w k' e
      · intro f mf; obtain ⟨u, f, l⟩ := ok.finds f mf; exact ⟨u, f.grown g, l⟩
    · simp only [same, ite_false]
      obtain ⟨x', ok'⟩ := ok.grown g fun k' kn' => written_other _ _ _ _ _ fun e => by
        cases e
        have := (h.apart q m r mr (fun e => same e.symm) (ea.trans ok.id.symm)).2.2 k kn
        rw [this] at kn'; cases kn'
      exact ⟨b, x', ok'⟩
  · intro r' mr' s' ms' ne e
    obtain ⟨r, mr, ei, ew, hr⟩ := update_ids mr'
    obtain ⟨s, ms, ei', ew', hs⟩ := update_ids ms'
    rw [← ei, ← ei'] at ne e
    obtain ⟨w, w', d⟩ := h.apart r mr s ms ne e
    refine ⟨ew ▸ w, ew' ▸ w', fun k' kn' => ?_⟩
    have kr : (cellOf r.cells k').isSome = true := by
      rcases hr with ⟨_, hr⟩ | ⟨_, hr⟩
      · rw [hr] at kn'; exact writes_known kn'
      · rw [← hr]; exact kn'
    have ks := d k' kr
    rcases hs with ⟨_, hs⟩ | ⟨_, hs⟩
    · rw [hs, cellOf_write]
      split
      · next p => subst p; rw [ks]; rfl
      · exact ks
    · rw [hs]; exact ks

theorem push_ok {store : List SRec} {recs : Array Rec} {ρ : Valuation} (h : StoreOk ρ store recs) {id : Nat} (eid : ρ id = .record recs.size)
    {parent : T} (below : ∀ b, parent.eval ρ = .record b → b < recs.size) (cells : List (Key × Cell T)) {x : Rec} (xp : x.parent = parent.eval ρ)
    (xc : ∀ k, cellOf x.cells k = (cellOf cells k).map (Cell.map (T.eval ρ))) :
    StoreOk ρ (⟨id, some parent, cells, true, []⟩ :: store) (recs.push x) := by
  have old : ∀ r ∈ store, ∃ a, ρ r.id = .record a ∧ a < recs.size := by
    intro r m
    obtain ⟨a, x, o⟩ := h.each r m
    exact ⟨a, o.id, got_lt o.is⟩
  have apart : ∀ r ∈ store, ρ r.id ≠ ρ id := by
    intro r m e
    obtain ⟨a, ea, l⟩ := old r m
    rw [ea, eid] at e; cases e
    exact Nat.lt_irrefl _ l
  constructor
  · intro r m
    cases m with
    | head =>
      refine ⟨recs.size, x, eid, by simp, fun k c e => ?_, fun _ k e => ?_, fun t e => ?_, fun _ m => nomatch m⟩
      · rw [xc]; simp only at e; rw [e]; rfl
      · rw [xc]; simp only at e; rw [e]; rfl
      · cases e; exact ⟨xp, below⟩
    | tail _ m =>
      obtain ⟨a, y, o⟩ := h.each r m
      obtain ⟨y', o'⟩ := o.grown (push_grown recs x) fun k _ => (push_touches (fun _ => False) recs x).same _ (got_lt o.is) not_false
      exact ⟨a, y', o'⟩
  · intro r mr q mq ne e
    cases mr with
    | head =>
      cases mq with
      | head => exact absurd rfl ne
      | tail _ mq => exact absurd e.symm (apart q mq)
    | tail _ mr =>
      cases mq with
      | head => exact absurd e (apart r mr)
      | tail _ mq => exact h.apart r mr q mq ne e

/-! ## A step that needs nothing of the world -/

variable {S S' W : Type}

/-- Whether a record can be made in `t`: in none, or in one that is known -/
def canHold (store : List SRec) (t : T) : Bool := notRecord t || (look store t).isSome

def silent (m : Machine T S) (K : T.Kinds) (facts : List Fact) (side : Side S) : Option (T.Kinds × Side S) :=
  match m.step side.state with
  | .next s => some (K, { side with state := s })
  | .op o args s => (T.mk K o args).map fun t => (K, { side with state := m.deliver s t })
  | .test c yes no => (known K facts c).map fun b => (K, { side with state := if b then yes else no })
  | .alloc p cells s =>
    if canHold side.store p then some (K.push [.record], ⟨m.deliver s (.sym K.size), ⟨K.size, some p, cells, true, []⟩ :: side.store⟩) else none
  | .copy a s => match look side.store a with
    | some r => match r.whole, r.parent with
      | true, some p => some (K.push [.record], ⟨m.deliver s (.sym K.size), ⟨K.size, some p, r.cells, true, []⟩ :: side.store⟩)
      | _, _ => none
    | none => none
  | .find a k s absent => (walk side.store k (side.store.length + 1) a).map fun
    | some i => (K, { side with state := m.deliver s (.sym i) })
    | none => (K, { side with state := absent })
  | .parent a s => match look side.store a with
    | some r => r.parent.map fun p => (K, { side with state := m.deliver s p })
    | none => none
  | .get a k s empty => match look side.store a with
    | some r => (r.at_ k).map fun c => match c.bind (·.value) with
      | some v => (K, { side with state := m.deliver s v })
      | none => (K, { side with state := empty })
    | none => none
  | .set a k v s empty constant => match look side.store a with
    | some r => (r.at_ k).map fun
      | some ⟨some _, c⟩ => if c then (K, { side with state := constant }) else (K, ⟨s, update side.store r.id fun cells => writeCell cells k (some v)⟩)
      | _ => (K, { side with state := empty })
    | none => none
  | .init a k v s => match look side.store a with
    | some r => if (cellOf r.cells k).isSome then some (K, ⟨s, update side.store r.id fun cells => writeCell cells k (some v)⟩) else none
    | none => none
  | .blank a k s => match look side.store a with
    | some r => if (cellOf r.cells k).isSome then some (K, ⟨s, update side.store r.id fun cells => writeCell cells k none⟩) else none
    | none => none
  | .ret _ | .thr _ | .stuck => none

def set (ρ : Valuation) (n : Nat) (v : Value) : Valuation := fun i => if i = n then v else ρ i
theorem set_agree (ρ : Valuation) (n : Nat) (v : Value) : Agree n ρ (set ρ n v) := fun i l => by
  simp only [set, Nat.ne_of_lt l, ite_false]
theorem set_same (ρ : Valuation) (n : Nat) (v : Value) : set ρ n v n = v := by simp [set]

theorem fits_push {K : T.Kinds} {ρ : Valuation} (h : T.Fits K ρ) {v : Value} {t : Tags} (m : v.tag ∈ t) : T.Fits (K.push t) (set ρ K.size v) := by
  intro i t' e
  rcases Nat.lt_trichotomy i K.size with l | l | l
  · rw [Array.getElem?_push_lt l] at e
    rw [set_agree ρ K.size v i l]
    exact h i t' (by rw [Array.getElem?_eq_getElem l]; exact e)
  · subst l
    simp at e
    rw [set_same, ← e]
    exact m
  · rw [Array.getElem?_eq_none (by simp; omega)] at e; cases e

variable {mt : Machine T S} {mv : Machine Value S'} {map : (T → Value) → S → S'}

/-- What a silent step may do to what is known of the symbols: nothing, or one more, for a record it makes -/
def Extends (K K' : T.Kinds) (ρ : Valuation) (records : Nat) : Prop :=
  K' = K ∨ K' = K.push [.record] ∧ ρ K.size = .record records

theorem look_rec {store : List SRec} {recs : Array Rec} {ρ : Valuation} (ok : StoreOk ρ store recs) {a : T} {r : SRec} (q : look store a = some r) :
    ∃ i x, r ∈ store ∧ a.eval ρ = .record i ∧ RecordOk ρ recs r i x := by
  obtain ⟨m, ea⟩ := look_ok q
  obtain ⟨i, x, o⟩ := ok.each r m
  exact ⟨i, x, m, by rw [ea]; exact o.id, o⟩

theorem canHold_ok {store : List SRec} {recs : Array Rec} {ρ : Valuation} (ok : StoreOk ρ store recs) {t : T} (q : canHold store t = true) :
    ∀ b, t.eval ρ = .record b → b < recs.size := by
  intro b e
  simp only [canHold, Bool.or_eq_true] at q
  rcases q with q | q
  · exact absurd e (notRecord_ok q ρ b)
  · obtain ⟨r, q⟩ := Option.isSome_iff_exists.1 q
    obtain ⟨i, x, _, ea, o⟩ := look_rec ok q
    rw [ea] at e; cases e
    exact got_lt o.is

/-- What a silent step is for one valuation -/
structure StepAt (mv : Machine Value S') (ρ : Valuation) (store store' : List SRec) (s s' : S') (w w' : State W) : Prop where
  run : ∀ h : Host (State W), mv.run1 h s w = .on s' w'
  world : w'.world = w.world
  stands : StoreOk ρ store' w'.records
  touches : Touches (Mine ρ store) w.records w'.records
  mine : ∀ l, Mine ρ store' l → Mine ρ store l ∨ w.records.size ≤ l.1

theorem StepAt.still {ρ : Valuation} {store : List SRec} {s s' : S'} {w : State W} (run : ∀ h : Host (State W), mv.run1 h s w = .on s' w)
    (ok : StoreOk ρ store w.records) : StepAt mv ρ store store s s' w w := ⟨run, rfl, ok, .refl _ _, fun _ m => .inl m⟩

theorem StepAt.pushed {ρ : Valuation} {store : List SRec} {s s' : S'} {w : State W} {r : SRec} {x : Rec}
    (run : ∀ h : Host (State W), mv.run1 h s w = .on s' { w with records := w.records.push x })
    (ok : StoreOk ρ (r :: store) (w.records.push x)) (e : ρ r.id = .record w.records.size) :
    StepAt mv ρ store (r :: store) s s' w { w with records := w.records.push x } := by
  refine ⟨run, rfl, ok, push_touches _ _ _, fun l m => ?_⟩
  obtain ⟨q, m, eq, k⟩ := m
  cases m with
  | head => rw [e] at eq; injection eq with eq; exact .inr (Nat.le_of_eq eq)
  | tail _ m => exact .inl ⟨q, m, eq, k⟩

theorem StepAt.wrote {ρ : Valuation} {store : List SRec} {s s' : S'} {w : State W} {r : SRec} {i : Nat} {k : Key} {o : Option T}
    (ok : StoreOk ρ store w.records) (m : r ∈ store) (ei : ρ r.id = .record i) (kn : (cellOf r.cells k).isSome = true)
    (run : ∀ h : Host (State W), mv.run1 h s w = .on s' { w with records := written w.records i k (o.map (T.eval ρ)) }) :
    StepAt mv ρ store (update store r.id fun cells => writeCell cells k o) s s' w { w with records := written w.records i k (o.map (T.eval ρ)) } :=
  ⟨run, rfl, write_ok ok m ei kn o, ⟨written_grown _ _ _ _, fun l _ n => written_other _ _ _ _ _ fun e => n (by rw [e]; exact ⟨r, m, ei, kn⟩)⟩,
    fun _ m => .inl (write_mine m)⟩

/-- For one valuation: the machine takes the step on what the state stands for. -/
theorem silent_at (C : Carries mt mv map) {K K' : T.Kinds} {facts : List Fact} {side side' : Side S} {ρ : Valuation}
    {w : State W} (fits : T.Fits K ρ) (hf : ∀ f ∈ facts, f.Holds ρ) (ok : StoreOk ρ side.store w.records)
    (e : silent mt K facts side = some (K', side')) (x : Extends K K' ρ w.records.size) :
    ∃ w₁, StepAt mv ρ side.store side'.store (map (T.eval ρ) side.state) (map (T.eval ρ) side'.state) w w₁ := by
  have run := C.step ρ side.state
  have grown : K ≠ K.push [.record] := fun e => by have := congrArg Array.size e; simp at this
  unfold silent at e
  split at e
  · next s q =>
    cases e
    rw [q] at run
    exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map]) ok⟩
  · next o args s q =>
    rw [q] at run
    cases t : T.mk K o args with
    | none => rw [t] at e; cases e
    | some t' =>
      rw [t] at e; cases e
      exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, T.mk_ok fits t, C.deliver]) ok⟩
  · next c yes no q =>
    rw [q] at run
    cases t : known K facts c with
    | none => rw [t] at e; cases e
    | some b =>
      rw [t] at e; cases e
      refine ⟨w, .still (fun h => ?_) ok⟩
      simp only [Machine.run1, run, Req.map, known_ok fits hf t]
      cases b <;> rfl
  · next p cells s q =>
    rw [q] at run
    split at e
    · next can =>
      cases e
      have ev : ρ K.size = .record w.records.size := by
        rcases x with x | x
        · exact absurd x.symm grown
        · exact x.2
      exact ⟨_, .pushed (x := ⟨p.eval ρ, mapCells (T.eval ρ) cells⟩) (fun h => by simp only [Machine.run1, run, Req.map, C.deliver, T.eval, ev])
        (push_ok ok ev (canHold_ok ok can) cells rfl fun k => cellOf_map _ _ _) ev⟩
    · cases e
  · next a s q =>
    rw [q] at run
    split at e
    · next r t =>
      split at e
      · next p ew ep =>
        cases e
        have ev : ρ K.size = .record w.records.size := by
          rcases x with x | x
          · exact absurd x.symm grown
          · exact x.2
        obtain ⟨i, y, _, ea, o⟩ := look_rec ok t
        obtain ⟨yp, below⟩ := o.parent p ep
        refine ⟨_, .pushed (x := ⟨y.parent, y.cells⟩) (fun h => by simp only [Machine.run1, run, Req.map, ea, o.is, C.deliver, T.eval, ev])
          (push_ok ok ev (fun b eb => Nat.lt_trans (below b eb) (got_lt o.is)) r.cells yp fun k => ?_) ev⟩
        cases ek : cellOf r.cells k with
        | none => exact o.whole ew k ek
        | some c => exact o.cells k c ek
      · cases e
    · cases e
  · next a k s absent q =>
    rw [q] at run
    cases t : walk side.store k (side.store.length + 1) a with
    | none => rw [t] at e; cases e
    | some res =>
      rw [t] at e
      obtain ⟨u, f, l⟩ := walk_ok ok t
      have f := f.all
      cases res with
      | none =>
        cases e
        cases u with
        | some _ => exact l.elim
        | none => exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, f]) ok⟩
      | some i =>
        cases e
        cases u with
        | none => exact l.elim
        | some b => exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, f, C.deliver, T.eval, show ρ i = .record b from l]) ok⟩
  · next a s q =>
    rw [q] at run
    split at e
    · next r t =>
      obtain ⟨p, ep, e⟩ := Option.map_eq_some_iff.1 e
      cases e
      obtain ⟨i, y, _, ea, o⟩ := look_rec ok t
      exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, ea, o.is, C.deliver, (o.parent p ep).1]) ok⟩
    · cases e
  · next a k s empty q =>
    rw [q] at run
    split at e
    · next r t =>
      obtain ⟨u, eu, e⟩ := Option.map_eq_some_iff.1 e
      obtain ⟨i, y, _, ea, o⟩ := look_rec ok t
      have c : w.cell i k = u.map (Cell.map (T.eval ρ)) := by simp only [State.cell, o.is, Option.bind_some, o.at_ eu]
      match u, eu, e, c with
      | none, _, e, c => cases e; exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, ea, c, Option.map_none]) ok⟩
      | some ⟨none, _⟩, _, e, c =>
        cases e; exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Option.map_none, Cell.map]) ok⟩
      | some ⟨some v, _⟩, _, e, c =>
        cases e; exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Cell.map, C.deliver]) ok⟩
    · cases e
  · next a k v s empty constant q =>
    rw [q] at run
    split at e
    · next r t =>
      obtain ⟨u, eu, e⟩ := Option.map_eq_some_iff.1 e
      obtain ⟨i, y, m, ea, o⟩ := look_rec ok t
      have c : w.cell i k = u.map (Cell.map (T.eval ρ)) := by simp only [State.cell, o.is, Option.bind_some, o.at_ eu]
      match u, eu, e, c with
      | none, _, e, c => cases e; exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, ea, c, Option.map_none]) ok⟩
      | some ⟨none, _⟩, _, e, c =>
        cases e; exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Option.map_none, Cell.map]) ok⟩
      | some ⟨some old, true⟩, _, e, c =>
        cases e; exact ⟨w, .still (fun h => by simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Cell.map, ite_true]) ok⟩
      | some ⟨some old, false⟩, eu, e, c =>
        cases e
        refine ⟨_, .wrote (o := some v) ok m o.id (by rw [SRec.at_some eu]; rfl) fun h => ?_⟩
        simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Cell.map, Bool.false_eq_true, ite_false]
        rfl
    · cases e
  · next a k v s q =>
    rw [q] at run
    split at e
    · next r t =>
      split at e
      · next kn =>
        cases e
        obtain ⟨i, y, m, ea, o⟩ := look_rec ok t
        refine ⟨_, .wrote (o := some v) ok m o.id kn fun h => ?_⟩
        simp only [Machine.run1, run, Req.map, ea]
        rfl
      · cases e
    · cases e
  · next a k s q =>
    rw [q] at run
    split at e
    · next r t =>
      split at e
      · next kn =>
        cases e
        obtain ⟨i, y, m, ea, o⟩ := look_rec ok t
        refine ⟨_, .wrote (o := none) ok m o.id kn fun h => ?_⟩
        simp only [Machine.run1, run, Req.map, ea]
        rfl
      · cases e
    · cases e
  · cases e
  · cases e
  · cases e

/-- The symbols a store has records for are among the first `n`. -/
def Below (n : Nat) (store : List SRec) : Prop := ∀ r ∈ store, r.id < n

theorem update_below {n : Nat} {store : List SRec} {id : Nat} {f : List (Key × Cell T) → List (Key × Cell T)} (b : Below n store) :
    Below n (update store id f) := by
  intro r m
  obtain ⟨q, mq, e, _⟩ := update_ids m
  rw [← e]; exact b q mq

theorem silent_kinds {K K' : T.Kinds} {facts : List Fact} {side side' : Side S} (e : silent mt K facts side = some (K', side')) :
    (K' = K ∨ K' = K.push [.record]) ∧ (Below K.size side.store → Below K'.size side'.store) := by
  have more : ∀ {r : SRec} {store : List SRec}, r.id = K.size → Below K.size store → Below (K.push [.record]).size (r :: store) := by
    intro r store e b q m
    cases m with
    | head => simp [e]
    | tail _ m => have := b q m; simp; omega
  unfold silent at e
  split at e
  · cases e; exact ⟨.inl rfl, id⟩
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact ⟨.inl rfl, id⟩
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact ⟨.inl rfl, id⟩
  · split at e
    · cases e; exact ⟨.inr rfl, more rfl⟩
    · cases e
  · split at e
    · split at e
      · cases e; exact ⟨.inr rfl, more rfl⟩
      · cases e
    · cases e
  · obtain ⟨r, _, e⟩ := Option.map_eq_some_iff.1 e; cases r <;> (cases e; exact ⟨.inl rfl, id⟩)
  · split at e
    · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact ⟨.inl rfl, id⟩
    · cases e
  · split at e
    · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; split at e <;> (cases e; exact ⟨.inl rfl, id⟩)
    · cases e
  · split at e
    · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e
      split at e
      · split at e
        · cases e; exact ⟨.inl rfl, id⟩
        · cases e; exact ⟨.inl rfl, fun b => by simp only; exact update_below b⟩
      · cases e; exact ⟨.inl rfl, id⟩
    · cases e
  · split at e
    · split at e
      · cases e; exact ⟨.inl rfl, fun b => by simp only; exact update_below b⟩
      · cases e
    · cases e
  · split at e
    · split at e
      · cases e; exact ⟨.inl rfl, fun b => by simp only; exact update_below b⟩
      · cases e
    · cases e
  all_goals cases e

def FactsOk (n : Nat) (ρ : Valuation) (facts : List Fact) : Prop := ∀ ρ', Agree n ρ ρ' → ∀ f ∈ facts, f.Holds ρ'

/-- What a step leads to -/
structure Stepped (map : (T → Value) → S → S') (mv : Machine Value S') (K : T.Kinds) (ρ : Valuation) (side : Side S) (s : S') (w : State W)
    (K' : T.Kinds) (side' : Side S) : Prop where
  grows : K.size ≤ K'.size
  to : ∃ ρ₁ s₁ w₁, Agree K.size ρ ρ₁ ∧ T.Fits K' ρ₁ ∧ (∀ h : Host (State W), mv.run1 h s w = .on s₁ w₁) ∧ w₁.world = w.world ∧
    SideOk map K'.size ρ₁ side' s₁ w₁.records ∧ ∀ ρ', Agree K'.size ρ₁ ρ' → Touches (Mine ρ' side.store) w.records w₁.records ∧
      ∀ l, Mine ρ' side'.store l → Mine ρ' side.store l ∨ w.records.size ≤ l.1

theorem silent_ok (C : Carries mt mv map) (some_host : Host (State W)) {K K' : T.Kinds} {facts : List Fact} {side side' : Side S} {ρ : Valuation}
    {s : S'} {w : State W} (fits : T.Fits K ρ) (hf : FactsOk K.size ρ facts) (ok : SideOk map K.size ρ side s w.records)
    (e : silent mt K facts side = some (K', side')) : Stepped map mv K ρ side s w K' side' := by
  have go : ∀ ρ₁, Agree K.size ρ ρ₁ → T.Fits K' ρ₁ → K.size ≤ K'.size →
      (∀ ρ', Agree K'.size ρ₁ ρ' → Extends K K' ρ' w.records.size) → Stepped map mv K ρ side s w K' side' := by
    intro ρ₁ a f l x
    have at_ : ∀ ρ', Agree K'.size ρ₁ ρ' → ∃ w₁, StepAt mv ρ' side.store side'.store s (map (T.eval ρ') side'.state) w w₁ := by
      intro ρ' b
      have c := a.trans l b
      have r := silent_at C (fits_agree fits c) (hf ρ' c) (ok ρ' c).2 e (x ρ' b)
      rw [(ok ρ' c).1] at r
      exact r
    obtain ⟨w₁, r⟩ := at_ ρ₁ (.refl _ _)
    have all : ∀ ρ', Agree K'.size ρ₁ ρ' → StepAt mv ρ' side.store side'.store s (map (T.eval ρ₁) side'.state) w w₁ ∧
        map (T.eval ρ') side'.state = map (T.eval ρ₁) side'.state := by
      intro ρ' b
      obtain ⟨w₂, r₂⟩ := at_ ρ' b
      have q := r₂.run some_host
      rw [r.run some_host] at q
      simp only [Next.on.injEq] at q
      obtain ⟨q₁, rfl⟩ := q
      rw [q₁]
      exact ⟨r₂, rfl⟩
    exact ⟨l, ρ₁, _, w₁, a, f, r.run, r.world, fun ρ' b => ⟨(all ρ' b).2, (all ρ' b).1.stands⟩,
      fun ρ' b => ⟨(all ρ' b).1.touches, (all ρ' b).1.mine⟩⟩
  rcases (silent_kinds e).1 with q | q
  · subst q
    exact go ρ (.refl _ _) fits (Nat.le_refl _) fun _ _ => .inl rfl
  · subst q
    refine go (set ρ K.size (.record w.records.size)) (set_agree _ _ _) (fits_push fits (by simp [Value.tag])) (by simp) fun ρ' b => .inr ⟨rfl, ?_⟩
    rw [b K.size (by simp), set_same]

end Js

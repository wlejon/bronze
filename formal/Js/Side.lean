/-
One side of what the checker looks at: a state of a machine over terms, and the
records it has made that are still of use, each known by the symbol that stands
for it. `silent` takes a step that needs nothing of the world, and `silent_ok`
says it is the step the machine takes on the values the terms stand for,
whatever those are.
-/
import Js.Sym
import Js.Runs
namespace Js

structure SRec where
  id : Nat
  parent : T
  cells : List (Key × Cell T)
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
  have : i < K.size := by
    rcases Nat.lt_or_ge i K.size with l | l
    · exact l
    · rw [Array.getElem?_eq_none l] at e; cases e
  rw [a i this]
  exact h i t e

/-- A record that is there: the one its symbol stands for, with what the terms stand for in it, made after the one around it -/
def RecordOk (ρ : Valuation) (recs : Array Rec) (r : SRec) : Prop :=
  ∃ a, ρ r.id = .record a ∧ recs[a]? = some ⟨r.parent.eval ρ, mapCells (T.eval ρ) r.cells⟩ ∧ ∀ b, r.parent.eval ρ = .record b → b < a

structure StoreOk (ρ : Valuation) (store : List SRec) (recs : Array Rec) : Prop where
  each : ∀ r ∈ store, RecordOk ρ recs r
  apart : ∀ r ∈ store, ∀ q ∈ store, r.id ≠ q.id → ρ r.id ≠ ρ q.id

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

/-! ## Records -/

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

theorem cellOf_map {V V' : Type} (g : V → V') (k : Key) : ∀ cells : List (Key × Cell V), cellOf (mapCells g cells) k = (cellOf cells k).map (Cell.map g)
  | [] => rfl
  | (k', c) :: rest => by
    simp only [mapCells, List.map_cons, cellOf]
    split
    · rfl
    · exact cellOf_map g k rest

theorem putCell_map {V V' : Type} (g : V → V') (k : Key) (v : V) :
    ∀ cells : List (Key × Cell V), putCell (mapCells g cells) k (g v) = mapCells g (putCell cells k v)
  | [] => rfl
  | (k', c) :: rest => by
    simp only [mapCells, List.map_cons, putCell]
    split
    · rfl
    · simp only [List.map_cons]; congr 1; exact putCell_map g k v rest

theorem blankCell_map {V V' : Type} (g : V → V') (k : Key) :
    ∀ cells : List (Key × Cell V), blankCell (mapCells g cells) k = mapCells g (blankCell cells k)
  | [] => rfl
  | (k', c) :: rest => by
    simp only [mapCells, List.map_cons, blankCell]
    split
    · rfl
    · simp only [List.map_cons]; congr 1; exact blankCell_map g k rest

/-- The record from `t` out that has `k`, if where that is can be told -/
def walk (store : List SRec) (k : Key) : Nat → T → Option (Option Nat)
  | 0, _ => none
  | n + 1, t =>
    if notRecord t then some none else
    match look store t with
    | some r => if (cellOf r.cells k).isSome then some (some r.id) else walk store k n r.parent
    | none => none

theorem resolveIn_none {recs : Array Rec} {k : Key} {v : Value} (h : ∀ a, v ≠ .record a) (n : Nat) : resolveIn recs k n v = none := by
  cases n with
  | zero => rfl
  | succ n => cases v <;> first | rfl | exact absurd rfl (h _)

theorem walk_ok {store : List SRec} {recs : Array Rec} {ρ : Valuation} (h : StoreOk ρ store recs) {k : Key} :
    ∀ {n : Nat} {t : T} {res : Option Nat}, walk store k n t = some res →
      ∀ f, (∀ b, t.eval ρ = .record b → b < f) →
        match res with
        | some i => ∃ a, ρ i = .record a ∧ resolveIn recs k f (t.eval ρ) = some a
        | none => resolveIn recs k f (t.eval ρ) = none := by
  intro n
  induction n with
  | zero => intro t res e; cases e
  | succ n ih =>
    intro t res e f lt
    simp only [walk] at e
    split at e
    · next q => cases e; exact resolveIn_none (notRecord_ok q ρ) f
    · split at e
      · next r q =>
        obtain ⟨m, et⟩ := look_ok q
        obtain ⟨a, ea, er, below⟩ := h.each r m
        have ev : t.eval ρ = .record a := by rw [et]; exact ea
        have l := lt a ev
        obtain ⟨f, rfl⟩ : ∃ g, f = g + 1 := ⟨f - 1, by omega⟩
        split at e
        · next c =>
          cases e
          refine ⟨a, ea, ?_⟩
          simp only [ev, resolveIn, er, cellOf_map, Option.isSome_map, c, ite_true]
        · next c =>
          have := ih e f (fun b eb => by have := below b eb; omega)
          have step : resolveIn recs k (f + 1) (t.eval ρ) = resolveIn recs k f (r.parent.eval ρ) := by
            simp only [ev, resolveIn, er, cellOf_map, Option.isSome_map, c]
            rfl
          rw [step]
          exact this
      · cases e

def update (store : List SRec) (id : Nat) (f : List (Key × Cell T) → List (Key × Cell T)) : List SRec :=
  store.map fun r => if r.id = id then { r with cells := f r.cells } else r

theorem update_ok {store : List SRec} {recs : Array Rec} {ρ : Valuation} (h : StoreOk ρ store recs) {q : SRec} (m : q ∈ store)
    {a : Nat} (ea : ρ q.id = .record a) (f : List (Key × Cell T) → List (Key × Cell T))
    (f' : List (Key × Cell Value) → List (Key × Cell Value)) (ef : ∀ cells, f' (mapCells (T.eval ρ) cells) = mapCells (T.eval ρ) (f cells)) :
    StoreOk ρ (update store q.id f) (recs.modify a fun r => { r with cells := f' r.cells }) := by
  constructor
  · intro r' mr'
    obtain ⟨r, mr, rfl⟩ := List.mem_map.1 mr'
    obtain ⟨b, eb, er, below⟩ := h.each r mr
    by_cases same : r.id = q.id
    · simp only [ite_eq_left same]
      have : b = a := by rw [same, ea] at eb; cases eb; rfl
      subst this
      refine ⟨b, by simp only [same]; exact ea, ?_, below⟩
      rw [Array.getElem?_modify]
      simp only [ite_true, er, Option.map_some, ef]
    · simp only [same, ite_false]
      refine ⟨b, eb, ?_, below⟩
      have ne : a ≠ b := by
        intro e
        subst e
        exact h.apart r mr q m same (eb.trans ea.symm)
      rw [Array.getElem?_modify]
      simp only [ne, ite_false, er]
  · intro r' mr' s' ms'
    obtain ⟨r, mr, rfl⟩ := List.mem_map.1 mr'
    obtain ⟨s, ms, rfl⟩ := List.mem_map.1 ms'
    have ids : ∀ r : SRec, (if r.id = q.id then { r with cells := f r.cells } else r).id = r.id := by
      intro r; split <;> rfl
    rw [ids, ids]
    exact h.apart r mr s ms

theorem lt_size {α : Type} {a : Array α} {i : Nat} {x : α} (e : a[i]? = some x) : i < a.size := by
  rcases Nat.lt_or_ge i a.size with l | l
  · exact l
  · rw [Array.getElem?_eq_none l] at e; cases e

theorem push_ok {store : List SRec} {recs : Array Rec} {ρ : Valuation} (h : StoreOk ρ store recs) {id : Nat} (eid : ρ id = .record recs.size)
    {parent : T} (below : ∀ b, parent.eval ρ = .record b → b < recs.size) (cells : List (Key × Cell T)) :
    StoreOk ρ (⟨id, parent, cells⟩ :: store) (recs.push ⟨parent.eval ρ, mapCells (T.eval ρ) cells⟩) := by
  have old : ∀ r ∈ store, ∃ a, ρ r.id = .record a ∧ a < recs.size := by
    intro r m
    obtain ⟨a, ea, er, _⟩ := h.each r m
    exact ⟨a, ea, lt_size er⟩
  constructor
  · intro r m
    cases m with
    | head => exact ⟨recs.size, eid, by simp, below⟩
    | tail _ m =>
      obtain ⟨a, ea, er, b⟩ := h.each r m
      refine ⟨a, ea, ?_, b⟩
      rw [Array.getElem?_push_lt (lt_size er)]
      rw [Array.getElem?_eq_getElem (lt_size er)] at er
      exact er
  · intro r mr q mq ne
    cases mr with
    | head =>
      cases mq with
      | head => exact absurd rfl ne
      | tail _ mq =>
        obtain ⟨a, ea, l⟩ := old q mq
        rw [ea]; simp only [eid]; intro e; cases e; exact absurd l (Nat.lt_irrefl _)
    | tail _ mr =>
      cases mq with
      | head =>
        obtain ⟨a, ea, l⟩ := old r mr
        rw [ea]; simp only [eid]; intro e; cases e; exact absurd l (Nat.lt_irrefl _)
      | tail _ mq => exact h.apart r mr q mq ne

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
    if canHold side.store p then some (K.push [.record], ⟨m.deliver s (.sym K.size), ⟨K.size, p, cells⟩ :: side.store⟩) else none
  | .copy a s => (look side.store a).map fun r => (K.push [.record], ⟨m.deliver s (.sym K.size), ⟨K.size, r.parent, r.cells⟩ :: side.store⟩)
  | .find a k s absent => (walk side.store k (side.store.length + 1) a).map fun
    | some i => (K, { side with state := m.deliver s (.sym i) })
    | none => (K, { side with state := absent })
  | .parent a s => (look side.store a).map fun r => (K, { side with state := m.deliver s r.parent })
  | .get a k s empty => (look side.store a).map fun r => match cellOf r.cells k with
    | some ⟨some v, _⟩ => (K, { side with state := m.deliver s v })
    | _ => (K, { side with state := empty })
  | .set a k v s empty constant => (look side.store a).map fun r => match cellOf r.cells k with
    | some ⟨some _, c⟩ =>
      if c then (K, { side with state := constant }) else (K, ⟨s, update side.store r.id fun cells => putCell cells k v⟩)
    | _ => (K, { side with state := empty })
  | .init a k v s => (look side.store a).map fun r => (K, ⟨s, update side.store r.id fun cells => putCell cells k v⟩)
  | .blank a k s => (look side.store a).map fun r => (K, ⟨s, update side.store r.id fun cells => blankCell cells k⟩)
  | .ret _ | .thr _ | .stuck => none

/-- What a step leads to -/
structure Stepped (map : (T → Value) → S → S') (mv : Machine Value S') (h : Host (State W)) (K : T.Kinds) (ρ : Valuation) (s : S') (w : State W)
    (K' : T.Kinds) (side' : Side S) : Prop where
  grows : K.size ≤ K'.size
  to : ∃ ρ₁ s₁ w₁, Agree K.size ρ ρ₁ ∧ T.Fits K' ρ₁ ∧ mv.run1 h s w = .on s₁ w₁ ∧ w₁.world = w.world ∧ SideOk map K'.size ρ₁ side' s₁ w₁.records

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
    ∃ i, r ∈ store ∧ a.eval ρ = .record i ∧ ρ r.id = .record i ∧ recs[i]? = some ⟨r.parent.eval ρ, mapCells (T.eval ρ) r.cells⟩ ∧
      ∀ b, r.parent.eval ρ = .record b → b < i := by
  obtain ⟨m, ea⟩ := look_ok q
  obtain ⟨i, ei, er, b⟩ := ok.each r m
  exact ⟨i, m, by rw [ea]; exact ei, ei, er, b⟩

theorem canHold_ok {store : List SRec} {recs : Array Rec} {ρ : Valuation} (ok : StoreOk ρ store recs) {t : T} (q : canHold store t = true) :
    ∀ b, t.eval ρ = .record b → b < recs.size := by
  intro b e
  simp only [canHold, Bool.or_eq_true] at q
  rcases q with q | q
  · exact absurd e (notRecord_ok q ρ b)
  · obtain ⟨r, q⟩ := Option.isSome_iff_exists.1 q
    obtain ⟨i, _, ea, _, er, _⟩ := look_rec ok q
    rw [ea] at e; cases e
    exact lt_size er

/-- For one valuation: the machine takes the step on what the state stands for. -/
theorem silent_at (C : Carries mt mv map) (h : Host (State W)) {K K' : T.Kinds} {facts : List Fact} {side side' : Side S} {ρ : Valuation}
    {w : State W} (fits : T.Fits K ρ) (hf : ∀ f ∈ facts, f.Holds ρ) (ok : StoreOk ρ side.store w.records)
    (e : silent mt K facts side = some (K', side')) (x : Extends K K' ρ w.records.size) :
    ∃ w₁, mv.run1 h (map (T.eval ρ) side.state) w = .on (map (T.eval ρ) side'.state) w₁ ∧ w₁.world = w.world ∧ StoreOk ρ side'.store w₁.records := by
  have run := C.step ρ side.state
  have grown : K ≠ K.push [.record] := fun e => by have := congrArg Array.size e; simp at this
  unfold silent at e
  split at e
  · next s q =>
    cases e
    rw [q] at run
    exact ⟨w, by simp only [Machine.run1, run, Req.map], rfl, ok⟩
  · next o args s q =>
    rw [q] at run
    cases t : T.mk K o args with
    | none => rw [t] at e; cases e
    | some t' =>
      rw [t] at e; cases e
      exact ⟨w, by simp only [Machine.run1, run, Req.map, T.mk_ok fits t, C.deliver], rfl, ok⟩
  · next c yes no q =>
    rw [q] at run
    cases t : known K facts c with
    | none => rw [t] at e; cases e
    | some b =>
      rw [t] at e; cases e
      refine ⟨w, ?_, rfl, ok⟩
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
      refine ⟨{ w with records := w.records.push ⟨p.eval ρ, mapCells (T.eval ρ) cells⟩ }, ?_, rfl, push_ok ok ev (canHold_ok ok can) cells⟩
      simp only [Machine.run1, run, Req.map, C.deliver, T.eval, ev]
    · cases e
  · next a s q =>
    rw [q] at run
    cases t : look side.store a with
    | none => rw [t] at e; cases e
    | some r =>
      rw [t] at e; cases e
      have ev : ρ K.size = .record w.records.size := by
        rcases x with x | x
        · exact absurd x.symm grown
        · exact x.2
      obtain ⟨i, _, ea, _, er, below⟩ := look_rec ok t
      refine ⟨{ w with records := w.records.push ⟨r.parent.eval ρ, mapCells (T.eval ρ) r.cells⟩ }, ?_, rfl,
        push_ok ok ev (fun b eb => Nat.lt_trans (below b eb) (lt_size er)) r.cells⟩
      simp only [Machine.run1, run, Req.map, ea, er, C.deliver, T.eval, ev]
  · next a k s absent q =>
    rw [q] at run
    cases t : walk side.store k (side.store.length + 1) a with
    | none => rw [t] at e; cases e
    | some res =>
      rw [t] at e
      have inside : ∀ b, a.eval ρ = .record b → b < w.records.size := by
        apply canHold_ok ok
        simp only [walk] at t
        simp only [canHold, Bool.or_eq_true]
        split at t
        · next q => exact .inl q
        · split at t
          · next q => exact .inr (by rw [q]; rfl)
          · cases t
      have found := walk_ok ok t w.records.size inside
      cases res with
      | none =>
        cases e
        simp only at found
        exact ⟨w, by simp only [Machine.run1, run, Req.map, found], rfl, ok⟩
      | some i =>
        cases e
        obtain ⟨b, eb, found⟩ := found
        exact ⟨w, by simp only [Machine.run1, run, Req.map, found, C.deliver, T.eval, eb], rfl, ok⟩
  · next a s q =>
    rw [q] at run
    cases t : look side.store a with
    | none => rw [t] at e; cases e
    | some r =>
      rw [t] at e; cases e
      obtain ⟨i, _, ea, _, er, _⟩ := look_rec ok t
      exact ⟨w, by simp only [Machine.run1, run, Req.map, ea, er, C.deliver], rfl, ok⟩
  · next a k s empty q =>
    rw [q] at run
    cases t : look side.store a with
    | none => rw [t] at e; cases e
    | some r =>
      rw [t] at e
      obtain ⟨i, _, ea, _, er, _⟩ := look_rec ok t
      have c : w.cell i k = (cellOf r.cells k).map (Cell.map (T.eval ρ)) := by
        simp only [State.cell, er, Option.bind_some, cellOf_map]
      simp only [Option.map_some, Option.some.injEq] at e
      cases d : cellOf r.cells k with
      | none =>
        rw [d] at c e; cases e
        exact ⟨w, by simp only [Machine.run1, run, Req.map, ea, c, Option.map_none], rfl, ok⟩
      | some cell =>
        obtain ⟨v, cst⟩ := cell
        cases v with
        | none =>
          rw [d] at c e; cases e
          exact ⟨w, by simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Option.map_none, Cell.map], rfl, ok⟩
        | some v =>
          rw [d] at c e; cases e
          exact ⟨w, by simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Cell.map, C.deliver], rfl, ok⟩
  · next a k v s empty constant q =>
    rw [q] at run
    cases t : look side.store a with
    | none => rw [t] at e; cases e
    | some r =>
      rw [t] at e
      obtain ⟨i, m, ea, ei, er, _⟩ := look_rec ok t
      have c : w.cell i k = (cellOf r.cells k).map (Cell.map (T.eval ρ)) := by
        simp only [State.cell, er, Option.bind_some, cellOf_map]
      simp only [Option.map_some, Option.some.injEq] at e
      cases d : cellOf r.cells k with
      | none =>
        rw [d] at c e; cases e
        exact ⟨w, by simp only [Machine.run1, run, Req.map, ea, c, Option.map_none], rfl, ok⟩
      | some cell =>
        obtain ⟨old, cst⟩ := cell
        cases old with
        | none =>
          rw [d] at c e; cases e
          exact ⟨w, by simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Option.map_none, Cell.map], rfl, ok⟩
        | some old =>
          rw [d] at c e
          cases cst with
          | true =>
            cases e
            exact ⟨w, by simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Cell.map, ite_true], rfl, ok⟩
          | false =>
            cases e
            refine ⟨w.put i k (v.eval ρ), ?_, rfl,
              update_ok ok m ei (fun cells => putCell cells k v) (fun cells => putCell cells k (v.eval ρ)) (putCell_map (T.eval ρ) k v)⟩
            simp only [Machine.run1, run, Req.map, ea, c, Option.map_some, Cell.map, Bool.false_eq_true, ite_false]
  · next a k v s q =>
    rw [q] at run
    cases t : look side.store a with
    | none => rw [t] at e; cases e
    | some r =>
      rw [t] at e; cases e
      obtain ⟨i, m, ea, ei, er, _⟩ := look_rec ok t
      exact ⟨w.put i k (v.eval ρ), by simp only [Machine.run1, run, Req.map, ea], rfl,
        update_ok ok m ei (fun cells => putCell cells k v) (fun cells => putCell cells k (v.eval ρ)) (putCell_map (T.eval ρ) k v)⟩
  · next a k s q =>
    rw [q] at run
    cases t : look side.store a with
    | none => rw [t] at e; cases e
    | some r =>
      rw [t] at e; cases e
      obtain ⟨i, m, ea, ei, er, _⟩ := look_rec ok t
      exact ⟨w.blank i k, by simp only [Machine.run1, run, Req.map, ea], rfl,
        update_ok ok m ei (fun cells => blankCell cells k) (fun cells => blankCell cells k) (blankCell_map (T.eval ρ) k)⟩
  · cases e
  · cases e
  · cases e

theorem silent_kinds {K K' : T.Kinds} {facts : List Fact} {side side' : Side S} (e : silent mt K facts side = some (K', side')) :
    K' = K ∨ K' = K.push [.record] := by
  unfold silent at e
  split at e
  · cases e; exact .inl rfl
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact .inl rfl
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact .inl rfl
  · split at e
    · cases e; exact .inr rfl
    · cases e
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact .inr rfl
  · obtain ⟨r, _, e⟩ := Option.map_eq_some_iff.1 e; cases r <;> (cases e; exact .inl rfl)
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact .inl rfl
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; split at e <;> (cases e; exact .inl rfl)
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e
    split at e
    · split at e <;> (cases e; exact .inl rfl)
    · cases e; exact .inl rfl
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact .inl rfl
  · obtain ⟨_, _, e⟩ := Option.map_eq_some_iff.1 e; cases e; exact .inl rfl
  all_goals cases e

def FactsOk (n : Nat) (ρ : Valuation) (facts : List Fact) : Prop := ∀ ρ', Agree n ρ ρ' → ∀ f ∈ facts, f.Holds ρ'

theorem silent_ok (C : Carries mt mv map) (h : Host (State W)) {K K' : T.Kinds} {facts : List Fact} {side side' : Side S} {ρ : Valuation}
    {s : S'} {w : State W} (fits : T.Fits K ρ) (hf : FactsOk K.size ρ facts) (ok : SideOk map K.size ρ side s w.records)
    (e : silent mt K facts side = some (K', side')) : Stepped map mv h K ρ s w K' side' := by
  have go : ∀ ρ₁, Agree K.size ρ ρ₁ → T.Fits K' ρ₁ → K.size ≤ K'.size →
      (∀ ρ', Agree K'.size ρ₁ ρ' → Extends K K' ρ' w.records.size) → Stepped map mv h K ρ s w K' side' := by
    intro ρ₁ a f l x
    have at_ : ∀ ρ', Agree K'.size ρ₁ ρ' → ∃ w₁, mv.run1 h s w = .on (map (T.eval ρ') side'.state) w₁ ∧ w₁.world = w.world ∧
        StoreOk ρ' side'.store w₁.records := by
      intro ρ' b
      have c := a.trans l b
      have r := silent_at C h (fits_agree fits c) (hf ρ' c) (ok ρ' c).2 e (x ρ' b)
      rw [(ok ρ' c).1] at r
      exact r
    obtain ⟨w₁, r, ww, _⟩ := at_ ρ₁ (.refl _ _)
    refine ⟨l, ρ₁, _, w₁, a, f, r, ww, fun ρ' b => ?_⟩
    obtain ⟨w₂, r₂, _, st⟩ := at_ ρ' b
    rw [r] at r₂
    simp only [Next.on.injEq] at r₂
    rw [r₂.2]
    exact ⟨r₂.1.symm, st⟩
  rcases silent_kinds e with q | q
  · subst q
    exact go ρ (.refl _ _) fits (Nat.le_refl _) fun _ _ => .inl rfl
  · subst q
    refine go (set ρ K.size (.record w.records.size)) (set_agree _ _ _) (fits_push fits (by simp [Value.tag])) (by simp) fun ρ' b => .inr ⟨rfl, ?_⟩
    rw [b K.size (by simp), set_same]

end Js

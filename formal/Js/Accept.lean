/-
What it means that a function is accepted (`accepted`): wherever it was made,
if the scopes around it are what is said of them, and called with whatever
arguments, the function as ECMA-262 has it and the compiled one do the same.

And what it means of a whole program (`program_same`): on every platform, a call
of any of its functions comes to a result, a value or a throw, and to a state of
the world exactly where the compiled program's does.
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
  simp only [Il.start, Il.I.map, Il.Ctl.map, ← Il.setAll_map, Array.map_replicate, List.map_map, hg]
  congr 2
  apply List.map_congr_left
  intro i _
  simp only [Function.comp, List.getD_eq_getElem?_getD, List.getElem?_map]
  cases args[i]? <;> simp [hg]

/-- A compiled function takes no more arguments than it has parameters for. -/
theorem start_given (il : Il.Func) (n : Nat) (p : il.params.length = if il.this then n + 3 else n + 2) (e m this : Value) (args : List Value) :
    Il.start il (Il.passed il [e, m] this (given n args)) = Il.start il (Il.passed il [e, m] this args) := by
  simp only [Il.start]
  congr 2
  apply List.map_congr_left
  intro i q
  have l := List.mem_range.1 q
  rw [p] at l
  unfold Il.passed
  match i with
  | 0 => rfl
  | 1 => rfl
  | i + 2 =>
    simp only [List.cons_append, List.nil_append, List.getD_eq_getElem?_getD, List.getElem?_cons_succ]
    cases q : il.this with
    | false =>
      rw [q] at l
      simp only [Bool.false_eq_true, ite_false] at l ⊢
      rw [given_get _ _ (by omega), Option.getD_some, List.getD_eq_getElem?_getD]
      rfl
    | true =>
      rw [q] at l
      simp only [ite_true] at l ⊢
      cases i with
      | zero => rfl
      | succ i =>
        simp only [List.getElem?_cons_succ]
        rw [given_get _ _ (by omega), Option.getD_some, List.getD_eq_getElem?_getD]
        rfl

/-! ## Where a call begins -/

/-- How many symbols there are for the records out from one, that one among them -/
def reachOf (d : Option Nat) : Nat := d.getD 0 + 1

/-- Which symbol is which: the arguments, `this`, the source's scope, the records out from the one the compiled function was made in, those
out from the module's, and the record in the source of each name that is looked up from the function -/
structure Marks where
  scope : Nat
  env : Nat
  module : Nat
  records : Nat
  size : Nat

def marks (f : Fn) (s : Around) : Marks :=
  let n := f.params.length
  let e := n + 2 + reachOf s.depth
  let m := e + reachOf s.ofModule
  ⟨n + 1, n + 2, e, m, m + s.outers.length⟩

/-- A record of which no binding is known -/
def unseen (id : Nat) (parent : Option T) (finds : List (Key × Option Nat)) : SRec := ⟨id, parent, [], false, finds⟩

/-- The records from the symbol `base` out, `d` of them besides that one -/
def chain (base : Nat) (d : Option Nat) : List SRec := match d with
  | none => []
  | some d => (List.range (d + 1)).map fun j => unseen (base + j) (if j < d then some (.sym (base + j + 1)) else none) []

def entryAt (k : Marks) (o : Outer) (i : Nat) : Entry where
  left := (k.records + i, .name o.name)
  right := o.place.map fun p => ((if p.ofModule then k.module else k.env) + p.up, .slot p.slot)
  flags := o.flags
  outer := true

/-- The pair of states a call begins in -/
def beginning (f : Fn) (il : Il.Func) (s : Around) : Conf :=
  let n := f.params.length
  let k := marks f s
  let args := (List.range n).map T.sym
  { K := Array.replicate k.size anyTag
    facts := []
    a := ⟨J.start f (if s.inside then .sym k.scope else .val .undef) (entryOf f (.sym n) args),
      (if s.inside then [unseen k.scope none (s.outers.zipIdx.map (fun (o, i) => (.name o.name, some (k.records + i))) ++ s.absent.map fun x => (.name x, none))]
        else []) ++ s.outers.zipIdx.map fun (_, i) => unseen (k.records + i) none []⟩
    b := ⟨Il.start il (Il.passed il [.sym k.env, .sym k.module] (.sym n) args), chain k.env s.depth ++ chain k.module s.ofModule⟩
    unsure := s.outers.zipIdx.map fun (o, i) => entryAt k o i }

/-- Each place is in a record that there is a symbol for. -/
def Around.within (s : Around) : Bool := s.outers.all fun o => o.place.all fun p => match if p.ofModule then s.ofModule else s.depth with
  | some d => p.up ≤ d
  | none => false

def accept (spec : Nat → Option Around) (f : Fn) (il : Il.Func) (s : Around) (tab : Array Conf) (policy : Policy) (fuel : Nat) : Bool :=
  il.params.length = (if il.this then f.params.length + 3 else f.params.length + 2) && s.within &&
  (match tab[0]? with
    | some e => e.covers ((Array.range (marks f s).size).map .sym) (beginning f il s)
    | none => false) &&
  tab.all fun e => e.closed && explore spec (Js₁ f.strict) (Il₂ il) tab policy fuel false false e

theorem Finds.unique {recs : Array Rec} {k : Key} {v : Value} {u u' : Option Nat} (x : Finds recs k v u) (y : Finds recs k v u') : u = u' :=
  x.all.symm.trans y.all

theorem Up.unique {recs : Array Rec} {n : Nat} {v : Value} {b b' : Nat} (x : Up recs n v b) (y : Up recs n v b') : b = b' := by
  induction x with
  | here _ => cases y; rfl
  | out e _ _ ih =>
    cases y with
    | out e' _ y => rw [e] at e'; cases e'; exact ih y

/-- The one out from it is there too, and is its parent. -/
theorem Up.last {recs : Array Rec} {n : Nat} {v : Value} {b : Nat} (u : Up recs (n + 1) v b) :
    ∃ a x, Up recs n v a ∧ recs[a]? = some x ∧ x.parent = .record b ∧ b < a := by
  generalize h : n + 1 = k at u
  induction u generalizing n with
  | here _ => omega
  | @out m a r b e l u ih =>
    cases m with
    | zero =>
      obtain rfl : n = 0 := by omega
      generalize hp : r.parent = p at u
      cases u with
      | here e' => exact ⟨a, r, .here e, e, hp, l _ hp⟩
    | succ m =>
      obtain rfl : n = m + 1 := by omega
      obtain ⟨a', x, u', e', p', l'⟩ := ih rfl
      exact ⟨a', x, .out e l u', e', p', l'⟩

theorem Up.fewer {recs : Array Rec} {v : Value} : ∀ {n b : Nat}, Up recs n v b → ∀ j, j ≤ n → ∃ a, Up recs j v a
  | 0, b, u, j, l => by obtain rfl : j = 0 := by omega
                        exact ⟨b, u⟩
  | n + 1, b, u, j, l => by
    rcases Nat.lt_or_ge j (n + 1) with h | h
    · obtain ⟨a, _, u', _⟩ := u.last
      exact u'.fewer j (by omega)
    · obtain rfl : j = n + 1 := by omega
      exact ⟨b, u⟩

theorem Up.is {recs : Array Rec} {n : Nat} {v : Value} {b : Nat} (u : Up recs n v b) : ∃ x, recs[b]? = some x := by
  induction u with
  | here e => exact ⟨_, e⟩
  | out _ _ _ ih => exact ih

open Classical in
/-- The value of the symbol for the record `j` out from `v` -/
noncomputable def upOf (recs : Array Rec) (v : Value) (j : Nat) : Value :=
  if h : ∃ b, Up recs j v b then .record (choose h) else v

theorem upOf_ok {recs : Array Rec} {v : Value} {j b : Nat} (u : Up recs j v b) : upOf recs v j = .record b := by
  have h : ∃ b, Up recs j v b := ⟨b, u⟩
  unfold upOf
  rw [dite_eq_left h, (Classical.choose_spec h).unique u]

theorem upOf_zero (recs : Array Rec) (v : Value) : upOf recs v 0 = v := by
  unfold upOf
  split
  · next h =>
    have := Classical.choose_spec h
    generalize Classical.choose h = b at this
    cases this; rfl
  · rfl

open Classical in
/-- The value of the symbol for the record a name is found in -/
noncomputable def foundOf (recs : Array Rec) (v : Value) (x : String) : Value :=
  if h : ∃ a, Finds recs (.name x) v (some a) then .record (choose h) else .undef

theorem foundOf_ok {recs : Array Rec} {v : Value} {x : String} {a : Nat} (f : Finds recs (.name x) v (some a)) : foundOf recs v x = .record a := by
  have h : ∃ a, Finds recs (.name x) v (some a) := ⟨a, f⟩
  unfold foundOf
  rw [dite_eq_left h]
  have := (Classical.choose_spec h).unique f
  simp only [Option.some.injEq] at this
  rw [this]

/-- What the symbols stand for when a call begins -/
noncomputable def atStart (f : Fn) (s : Around) (r₁ r₂ : Array Rec) (v e m this : Value) (args : List Value) : Valuation := fun i =>
  let k := marks f s
  if i < f.params.length then args.getD i .undef else if i = f.params.length then this else if i = k.scope then v
  else if i < k.module then upOf r₂ e (i - k.env) else if i < k.records then upOf r₂ m (i - k.module)
  else match s.outers[i - k.records]? with
    | some o => foundOf r₁ v o.name
    | none => .undef

section
variable {f : Fn} {s : Around} {r₁ r₂ : Array Rec} {v e m this : Value} {args : List Value}

theorem atStart_arg {i : Nat} (l : i < f.params.length) : atStart f s r₁ r₂ v e m this args i = args.getD i .undef := by
  simp only [atStart, l, ite_true]
theorem atStart_this : atStart f s r₁ r₂ v e m this args f.params.length = this := by simp [atStart]
theorem atStart_scope : atStart f s r₁ r₂ v e m this args (marks f s).scope = v := by
  have a : ¬ f.params.length + 1 < f.params.length := by omega
  have b : ¬ f.params.length + 1 = f.params.length := by omega
  simp only [atStart, marks, a, b, ite_true, ite_false]
theorem atStart_env {j : Nat} (l : j < reachOf s.depth) : atStart f s r₁ r₂ v e m this args ((marks f s).env + j) = upOf r₂ e j := by
  have a : ¬ f.params.length + 2 + j < f.params.length := by omega
  have b : ¬ f.params.length + 2 + j = f.params.length := by omega
  have c : ¬ f.params.length + 2 + j = f.params.length + 1 := by omega
  have d : f.params.length + 2 + j < f.params.length + 2 + reachOf s.depth := by omega
  simp only [atStart, marks, a, b, c, d, ite_true, ite_false]
  congr 1; omega
theorem atStart_module {j : Nat} (l : j < reachOf s.ofModule) : atStart f s r₁ r₂ v e m this args ((marks f s).module + j) = upOf r₂ m j := by
  have a : ¬ f.params.length + 2 + reachOf s.depth + j < f.params.length := by omega
  have b : ¬ f.params.length + 2 + reachOf s.depth + j = f.params.length := by omega
  have c : ¬ f.params.length + 2 + reachOf s.depth + j = f.params.length + 1 := by omega
  have d : ¬ f.params.length + 2 + reachOf s.depth + j < f.params.length + 2 + reachOf s.depth := by omega
  have g : f.params.length + 2 + reachOf s.depth + j < f.params.length + 2 + reachOf s.depth + reachOf s.ofModule := by omega
  simp only [atStart, marks, a, b, c, d, g, ite_true, ite_false]
  congr 1; omega
theorem atStart_record {i : Nat} {o : Outer} (h : s.outers[i]? = some o) :
    atStart f s r₁ r₂ v e m this args ((marks f s).records + i) = foundOf r₁ v o.name := by
  generalize hd : reachOf s.depth = D
  generalize hm : reachOf s.ofModule = M'
  have a : ¬ f.params.length + 2 + D + M' + i < f.params.length := by omega
  have b : ¬ f.params.length + 2 + D + M' + i = f.params.length := by omega
  have c : ¬ f.params.length + 2 + D + M' + i = f.params.length + 1 := by omega
  have d : ¬ f.params.length + 2 + D + M' + i < f.params.length + 2 + D := by omega
  have g : ¬ f.params.length + 2 + D + M' + i < f.params.length + 2 + D + M' := by omega
  have t : f.params.length + 2 + D + M' + i - (f.params.length + 2 + D + M') = i := by omega
  simp only [atStart, marks, hd, hm, a, b, c, d, g, t, ite_false, h]
end

theorem unseen_ok {ρ : Valuation} {recs : Array Rec} {id a : Nat} {x : Rec} {parent : Option T} {finds : List (Key × Option Nat)}
    (e : ρ id = .record a) (h : recs[a]? = some x) (p : ∀ t, parent = some t → x.parent = t.eval ρ ∧ ∀ b, t.eval ρ = .record b → b < a)
    (f : ∀ p ∈ finds, ∃ u, Finds recs p.1 (.record a) u ∧ Leads ρ p.2 u) : RecordOk ρ recs (unseen id parent finds) a x :=
  ⟨e, h, (fun _ _ e => nomatch e), (fun e => nomatch e), p, f⟩

/-- Records of which nothing is known may be the same. -/
theorem unseen_store {ρ : Valuation} {recs : Array Rec} {store : List SRec} (h : ∀ r ∈ store, r.cells = [] ∧ r.whole = false ∧ ∃ a x, RecordOk ρ recs r a x) :
    StoreOk ρ store recs :=
  ⟨fun r m => (h r m).2.2, fun r m q m' _ _ => ⟨(h r m).2.1, (h q m').2.1, fun k kn => by rw [(h r m).1] at kn; cases kn⟩⟩

theorem chain_ok {ρ : Valuation} {recs : Array Rec} {v : Value} {base : Nat} {d : Option Nat} (is_ : ∀ j, j < reachOf d → ρ (base + j) = upOf recs v j)
    (up : ∀ n, d = some n → ∃ b, Up recs n v b) : ∀ r ∈ chain base d, r.cells = [] ∧ r.whole = false ∧ ∃ a x, RecordOk ρ recs r a x := by
  intro r mr
  unfold chain at mr
  split at mr
  · cases mr
  · next n =>
    obtain ⟨j, mj, rfl⟩ := List.mem_map.1 mr
    have lj := List.mem_range.1 mj
    obtain ⟨b, u⟩ := up n rfl
    obtain ⟨a, ua⟩ := u.fewer j (by omega)
    obtain ⟨x, ex⟩ := ua.is
    refine ⟨rfl, rfl, a, x, unseen_ok ((is_ j (by simp [reachOf]; omega)).trans (upOf_ok ua)) ex (fun t et => ?_) fun _ q => nomatch q⟩
    split at et
    · next lt =>
      cases et
      obtain ⟨c, uc⟩ := u.fewer (j + 1) (by omega)
      obtain ⟨a', x', ua', ex', p, l⟩ := uc.last
      cases ua'.unique ua
      rw [ex] at ex'; cases ex'
      have ev : ρ (base + j + 1) = .record c := (is_ (j + 1) (by simp [reachOf]; omega)).trans (upOf_ok uc)
      simp only [T.eval, ev]
      exact ⟨p, fun b e => by cases e; exact l⟩
    · cases et

theorem mine_unseen {ρ : Valuation} {store : List SRec} (h : ∀ r ∈ store, r.cells = []) (l : Loc) : ¬Mine ρ store l := by
  rintro ⟨r, m, _, k⟩
  rw [h r m] at k; cases k

theorem beginning_ok {W : Type} {spec : Nat → Option Around} {β : List Link} {a b : St W} (g : Good spec β a b) (f : Fn) (il : Il.Func) (s : Around)
    (p : il.params.length = if il.this then f.params.length + 3 else f.params.length + 2) (wi : s.within = true) {m₁ m₂ : List Value}
    (cap : Captures s β a.records b.records m₁ m₂) (this : Value) (args : List Value) :
    ∃ ρ, ConfOk spec β a.records b.records ρ (beginning f il s) (J.start f (m₁.headD .undef) (entryCells f this args)) a
      (Il.start il (Il.passed il m₂ this args)) b := by
  obtain ⟨v, rfl, inside, outside, absent, e, m, rfl, de, dm, outers⟩ := cap
  let ρ := atStart f s a.records b.records v e m this args
  let k := marks f s
  have size : k.size = f.params.length + 2 + reachOf s.depth + reachOf s.ofModule + s.outers.length := rfl
  have kr : k.records = f.params.length + 2 + reachOf s.depth + reachOf s.ofModule := rfl
  have km : k.module = f.params.length + 2 + reachOf s.depth := rfl
  have ke : k.env = f.params.length + 2 := rfl
  have ks : k.scope = f.params.length + 1 := rfl
  have kr' : (marks f s).records = k.records := rfl
  have km' : (marks f s).module = k.module := rfl
  have ke' : (marks f s).env = k.env := rfl
  have ks' : (marks f s).scope = k.scope := rfl
  have pos : ∀ d, 1 ≤ reachOf d := fun d => Nat.succ_pos _
  have pd := pos s.depth
  have pm := pos s.ofModule
  have lowO : ∀ {o : Outer} {i : Nat}, (o, i) ∈ s.outers.zipIdx → s.outers[i]? = some o ∧ i < s.outers.length := by
    intro o i h
    have h := List.mem_zipIdx_iff_getElem?.1 h
    refine ⟨h, ?_⟩
    rcases Nat.lt_or_ge i s.outers.length with l | l
    · exact l
    · rw [List.getElem?_eq_none l] at h; cases h
  have Ksize : (beginning f il s).K.size = k.size := by simp [beginning, k]
  have found : ∀ (o : Outer) (i : Nat), s.outers[i]? = some o → ∀ x, Finds a.records (.name o.name) v (some x) → ρ (k.records + i) = .record x :=
    fun o i h x fx => (atStart_record h).trans (foundOf_ok fx)
  have cellsA : ∀ r ∈ (beginning f il s).a.store, r.cells = [] := by
    intro r mr
    simp only [beginning, List.mem_append] at mr
    rcases mr with mr | mr
    · split at mr
      · cases List.mem_singleton.1 mr; rfl
      · cases mr
    · obtain ⟨_, _, rfl⟩ := List.mem_map.1 mr; rfl
  have cellsChain : ∀ base d, ∀ r ∈ chain base d, r.cells = [] ∧ ∃ j, r.id = base + j ∧ j < reachOf d := by
    intro base d r mr
    unfold chain at mr
    split at mr
    · cases mr
    · obtain ⟨j, mj, rfl⟩ := List.mem_map.1 mr
      exact ⟨rfl, j, rfl, List.mem_range.1 mj⟩
  have cellsB : ∀ r ∈ (beginning f il s).b.store, r.cells = [] := by
    intro r mr
    simp only [beginning, List.mem_append] at mr
    rcases mr with mr | mr <;> exact (cellsChain _ _ r mr).1
  have storeA : ∀ ρ', Agree k.size ρ ρ' → StoreOk ρ' (beginning f il s).a.store a.records := by
    intro ρ' ag
    refine unseen_store fun r mr => ?_
    simp only [beginning, List.mem_append] at mr
    rcases mr with mr | mr
    · split at mr
      · next t =>
        cases List.mem_singleton.1 mr
        obtain ⟨x, y, rfl, ey⟩ := inside t
        refine ⟨rfl, rfl, x, y, unseen_ok ((ag _ (by omega)).trans atStart_scope) ey (fun _ h => nomatch h) fun q mq => ?_⟩
        rcases List.mem_append.1 mq with mq | mq
        · obtain ⟨⟨o, i⟩, mo, rfl⟩ := List.mem_map.1 mq
          obtain ⟨h, l⟩ := lowO mo
          obtain ⟨x', fx, _⟩ := outers o (List.mem_of_getElem? h)
          exact ⟨some x', fx, (ag _ (by omega)).trans (found o i h x' fx)⟩
        · obtain ⟨n, mn, rfl⟩ := List.mem_map.1 mq
          exact ⟨none, absent n mn, trivial⟩
      · cases mr
    · obtain ⟨⟨o, i⟩, mo, rfl⟩ := List.mem_map.1 mr
      obtain ⟨h, l⟩ := lowO mo
      obtain ⟨x, fx, _⟩ := outers o (List.mem_of_getElem? h)
      obtain ⟨c, ec⟩ := fx.there
      unfold cellAt at ec
      cases er : a.records[x]? with
      | none => simp only [er] at ec; cases ec
      | some y => exact ⟨rfl, rfl, x, y, unseen_ok ((ag _ (by omega)).trans (found o i h x fx)) er (fun _ h => nomatch h) fun _ h => nomatch h⟩
  have storeB : ∀ ρ', Agree k.size ρ ρ' → StoreOk ρ' (beginning f il s).b.store b.records := by
    intro ρ' ag
    refine unseen_store fun r mr => ?_
    simp only [beginning, List.mem_append] at mr
    rcases mr with mr | mr
    · exact chain_ok (v := e) (fun j l => (ag _ (by omega)).trans (atStart_env l)) de r mr
    · exact chain_ok (v := m) (fun j l => (ag _ (by omega)).trans (atStart_module l)) dm r mr
  have low : ∀ (o : Outer) (i : Nat), s.outers[i]? = some o → i < s.outers.length → ∀ q, (entryAt k o i).right = some q → q.1 < k.size ∧
      ∃ pl, o.place = some pl ∧ q.2 = .slot pl.slot ∧ ∀ x, Up b.records pl.up (if pl.ofModule then m else e) x → ρ q.1 = .record x := by
    intro o i h _ q eq
    simp only [entryAt, Option.map_eq_some_iff] at eq
    obtain ⟨pl, ep, rfl⟩ := eq
    simp only [Around.within, List.all_eq_true] at wi
    have w := wi o (List.mem_of_getElem? h)
    rw [ep] at w
    simp only [Option.all_some] at w
    cases im : pl.ofModule with
    | true =>
      simp only [im, ite_true] at w ⊢
      cases dd : s.ofModule with
      | none => rw [dd] at w; cases w
      | some d =>
        rw [dd] at w
        simp only [decide_eq_true_eq] at w
        have l : pl.up < reachOf s.ofModule := by rw [dd]; simp only [reachOf, Option.getD_some]; omega
        exact ⟨by omega, pl, ep, rfl, fun x u => (atStart_module l).trans (upOf_ok (by simpa [im] using u))⟩
    | false =>
      simp only [im, Bool.false_eq_true, ite_false] at w ⊢
      cases dd : s.depth with
      | none => rw [dd] at w; cases w
      | some d =>
        rw [dd] at w
        simp only [decide_eq_true_eq] at w
        have l : pl.up < reachOf s.depth := by rw [dd]; simp only [reachOf, Option.getD_some]; omega
        exact ⟨by omega, pl, ep, rfl, fun x u => (atStart_env l).trans (upOf_ok (by simpa [im] using u))⟩
  have ids : IdsOk (beginning f il s) := by
    refine ⟨fun r mr => ?_, fun r mr => ?_, fun _ h => (nomatch h), fun q mq => ?_⟩ <;> rw [Ksize]
    · simp only [beginning, List.mem_append] at mr
      rcases mr with mr | mr
      · split at mr
        · cases List.mem_singleton.1 mr; show k.scope < _; omega
        · cases mr
      · obtain ⟨⟨o, i⟩, mo, rfl⟩ := List.mem_map.1 mr
        have := (lowO mo).2
        show k.records + i < _; omega
    · simp only [beginning, List.mem_append] at mr
      rcases mr with mr | mr
      · obtain ⟨_, j, ej, lj⟩ := cellsChain _ _ r mr
        rw [ej]; show k.env + j < _; omega
      · obtain ⟨_, j, ej, lj⟩ := cellsChain _ _ r mr
        rw [ej]; show k.module + j < _; omega
    · obtain ⟨⟨o, i⟩, mo, rfl⟩ := List.mem_map.1 mq
      obtain ⟨h, l⟩ := lowO mo
      exact ⟨by show k.records + i < _; omega, fun q eq => (low o i h l q eq).1⟩
  have syms : ∀ ρ', Agree k.size ρ ρ' → ((List.range f.params.length).map T.sym).map (T.eval ρ') = given f.params.length args ∧ ρ' f.params.length = this := by
    intro ρ' ag
    refine ⟨?_, (ag _ (by omega)).trans atStart_this⟩
    simp only [given, List.map_map]
    apply List.map_congr_left
    intro i mi
    have l := List.mem_range.1 mi
    simp only [Function.comp, T.eval]
    exact (ag i (by omega)).trans (atStart_arg l)
  refine ⟨ρ, ?_, (fun _ _ f h => nomatch h), fun ρ' ag => ?_, fun ρ' ag => ?_, ids, held_new rfl g (.refl _ _ _) ids ?_ ?_ (fun _ h => nomatch h) fun q mq => ?_⟩
  · intro i t h
    simp only [beginning, Array.getElem?_replicate] at h
    split at h
    · cases h; exact mem_anyTag _
    · cases h
  · rw [Ksize] at ag
    refine ⟨?_, storeA ρ' ag⟩
    obtain ⟨sy, self⟩ := syms ρ' ag
    have sc : (if s.inside then T.sym k.scope else T.val .undef).eval ρ' = v := by
      cases t : s.inside with
      | true => exact (ag _ (by omega)).trans atStart_scope
      | false => exact (outside t).symm
    simp only [beginning, J.start, J.map, Ctl.map, List.map_nil, entryOf_map (T.eval_lit ρ'), sy, T.eval, self, entryOf_value, entry_given]
    simp only [k] at sc
    rw [sc]; rfl
  · rw [Ksize] at ag
    refine ⟨?_, storeB ρ' ag⟩
    obtain ⟨sy, self⟩ := syms ρ' ag
    have each : ∀ (sc : List T) (x : T) (xs : List T), (Il.passed il sc x xs).map (T.eval ρ') = Il.passed il (sc.map (T.eval ρ')) (x.eval ρ') (xs.map (T.eval ρ')) := by
      intro sc x xs; unfold Il.passed; split <;> simp
    have ee : ρ' k.env = e := (ag _ (by omega)).trans ((atStart_env (j := 0) (by omega)).trans (upOf_zero _ _))
    have em : ρ' k.module = m := (ag _ (by omega)).trans ((atStart_module (j := 0) (by omega)).trans (upOf_zero _ _))
    simp only [beginning]
    rw [start_map (T.eval_lit ρ'), each, sy]
    simp only [List.map_cons, List.map_nil, T.eval, self]
    rw [show ρ' (marks f s).env = e from ee, show ρ' (marks f s).module = m from em]
    exact start_given il _ p e m this args
  · exact fun l h => absurd h (mine_unseen cellsA l)
  · exact fun l h => absurd h (mine_unseen cellsB l)
  · obtain ⟨⟨o, i⟩, mo, rfl⟩ := List.mem_map.1 mq
    obtain ⟨h, l⟩ := lowO mo
    obtain ⟨x, fx, lk, ml, el, fl, pl⟩ := outers o (List.mem_of_getElem? h)
    refine ⟨lk, ml, ⟨(found o i h x fx).trans (by rw [el]), by rw [el]; rfl, fl.symm, ?_⟩, mine_unseen cellsA _, fun _ _ => mine_unseen cellsB _⟩
    cases op : o.place with
    | none =>
      rw [op] at pl
      simp only at pl
      rw [pl]
      simp only [entryAt, op, Option.map_none]
    | some q =>
      rw [op] at pl
      obtain ⟨y, uy, er⟩ := pl
      rw [er]
      have : (entryAt k o i).right = some ((if q.ofModule then k.module else k.env) + q.up, .slot q.slot) := by simp only [entryAt, op, Option.map_some]
      obtain ⟨_, q', eq', _, lead⟩ := low o i h l _ this
      rw [op] at eq'; cases eq'
      show match (entryAt k o i).right, some (y, Key.slot q.slot) with
        | none, none => True
        | some p, some q => ρ p.1 = .record q.1 ∧ p.2 = q.2
        | _, _ => False
      rw [this]
      exact ⟨lead y uy, rfl⟩

/-! ## What it comes to -/

/-- Any host: what a silent step does is so of all, and there is one. -/
def anyHost (W : Type) : Host W where
  toPrimitive _ _ := pure .undef
  primitive v h w r w' e := by cases e; exact fun h => nomatch h
  error _ _ w := (.undef, w)
  instanceOf _ _ := pure false
  has _ _ := pure false
  perform _ _ := pure .undef

/-- The function and the compiled one do the same, made wherever `s` says, called on whatever: from every pair of states there is a game that
leads to one again, or to the end of both, with one result. -/
def Agrees (W : Type) (spec : Nat → Option Around) (f : Fn) (il : Il.Func) (s : Around) : Prop :=
  ∀ (β : List Link) (a b : St W), Good spec β a b → ∀ m₁ m₂, Captures s β a.records b.records m₁ m₂ → ∀ (this : Value) (args : List Value),
    ∃ Again : J Value → St W → Il.I Value → St W → Prop,
      (∀ s₁ x s₂ y, Again s₁ x s₂ y → Game (shares W spec) (J.machine f.strict) (Il.machine il) Again
        (fun a' b' => ∃ β', Good spec β' a' b' ∧ Frame' β a.records b.records β' a'.records b'.records) false false s₁ x s₂ y) ∧
      Again (J.start f (m₁.headD .undef) (entryCells f this args)) a (Il.start il (Il.passed il m₂ this args)) b

theorem accepted {spec : Nat → Option Around} {f : Fn} {il : Il.Func} {s : Around} {tab : Array Conf} {policy : Policy} {fuel : Nat}
    (ok : accept spec f il s tab policy fuel = true) (W : Type) : Agrees W spec f il s := by
  intro β a b g m₁ m₂ cap this args
  simp only [accept, Bool.and_eq_true, decide_eq_true_eq, Array.all_eq_true_iff_forall_mem] at ok
  obtain ⟨⟨⟨p, wi⟩, first⟩, all⟩ := ok
  have hz : ∀ k ∈ β, k.left.1 < a.records.size := fun k m => by obtain ⟨_, e, _⟩ := g.holds k m; exact cellAt_lt e
  have table : Table spec (Js₁ f.strict) (Il₂ il) tab policy fuel := fun e m => all e m
  refine ⟨InTable spec β a.records b.records tab, fun s₁ x s₂ y q => table_ok hz (anyHost _) (carries_js f.strict) (carries_il il) table s₁ x s₂ y q, ?_⟩
  split at first
  · next e q =>
    have m := Array.mem_of_getElem? q
    obtain ⟨ρ, o⟩ := beginning_ok g f il s p wi cap this args
    exact ⟨e, m, _, conf_covers hz (table e m).1 first o⟩
  · cases first

/-- Of a program each function of which agrees with what it was compiled to: they are linked. -/
theorem linked {W : Type} {spec : Nat → Option Around} {fns : Nat → Option Fn} {ils : Nat → Option Il.Func}
    (each : ∀ i s, spec i = some s → match fns i, ils i with
      | some f, some il => Agrees W spec f il s
      | none, none => True
      | _, _ => False) : Linked (shares W spec) (sourceCode fns) (compiledCode ils) := by
  intro β a b g i
  have size := g.size
  cases ea : a.world.made[i]? with
  | none =>
    cases eb : b.world.made[i]? with
    | none => trivial
    | some y => have := got_lt eb; rw [Array.getElem?_eq_none_iff] at ea; omega
  | some x =>
    cases eb : b.world.made[i]? with
    | none => have := got_lt ea; rw [Array.getElem?_eq_none_iff] at eb; omega
    | some y =>
      obtain ⟨code, s, sp, cap⟩ := g.made i x y ea eb
      have h := each x.code s sp
      simp only [sourceCode, compiledCode, ← code]
      cases ef : fns x.code with
      | none =>
        cases ei : ils x.code with
        | none => trivial
        | some il => rw [ef, ei] at h; exact h
      | some f =>
        cases ei : ils x.code with
        | none => rw [ef, ei] at h; exact h
        | some il => rw [ef, ei] at h; exact fun this args => h β a b g _ _ cap this args

/-- A program and what it was compiled to. If each of its functions is accepted, or is known otherwise to agree with what it was compiled to,
then on every platform, called on whatever in states that are alike, a function of the source comes to a result and to a state of the platform
exactly where the compiled one does. -/
theorem program_same {W : Type} (P : Platform W) {spec : Nat → Option Around} {fns : Nat → Option Fn} {ils : Nat → Option Il.Func}
    (each : ∀ i s, spec i = some s → match fns i, ils i with
      | some f, some il => (∃ tab policy fuel, accept spec f il s tab policy fuel = true) ∨ Agrees W spec f il s
      | none, none => True
      | _, _ => False)
    {β : List Link} {a b : St W} (g : Good spec β a b) (i : Nat) (this : Value) (args : List Value) (r : Res Value) (w : W) :
    (∃ n a', P.defined fns n i this args a = some (r, a') ∧ a'.world.rest = w) ↔
      ∃ n b', P.callOf (compiledCode ils) n i this args b = some (r, b') ∧ b'.world.rest = w := by
  refine linked_same P fns (linked fun i s sp => ?_) (R := shares W spec) g i this args r w
  have h := each i s sp
  split at h
  · next f il ef ei =>
    rcases h with ⟨tab, policy, fuel, ok⟩ | h
    · exact accepted ok W
    · exact h
  · trivial
  · exact h.elim

end Js

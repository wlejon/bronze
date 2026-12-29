/-
When a pair of states over terms is a case of another (`covers`), and that what
the one stands for the other does too (`conf_covers`). The other may know less:
of the records around the function, of which shared bindings have a value, and of
records that are of no more use to it.
-/
import Js.Reach
namespace Js

namespace T

/-- The term with each symbol replaced -/
def subst (θ : Array T) : T → T
  | .sym n => (θ[n]?).getD (.val .undef)
  | .val v => .val v
  | .app1 o a => .app1 o (a.subst θ)
  | .app2 o a b => .app2 o (a.subst θ) (b.subst θ)

/-- The term without the symbols that are not among the first `n` -/
def clip (n : Nat) : T → T
  | .sym i => if i < n then .sym i else .val .undef
  | .val v => .val v
  | .app1 o a => .app1 o (a.clip n)
  | .app2 o a b => .app2 o (a.clip n) (b.clip n)

/-- What the symbols of a pair of the table are, in one that is a case of it -/
def through (θ : Array T) (ρ : Valuation) : Valuation := fun i => ((θ[i]?).getD (.val .undef)).eval ρ

theorem eval_subst {θ : Array T} {ρ ρ' : Valuation} (a : Agree θ.size (through θ ρ) ρ') : ∀ t : T, (t.subst θ).eval ρ = (t.clip θ.size).eval ρ'
  | .sym n => by
    simp only [subst, clip]
    by_cases l : n < θ.size
    · rw [ite_eq_left l]; exact (a n l).symm
    · rw [ite_eq_right l, Array.getElem?_eq_none (Nat.le_of_not_lt l)]; rfl
  | .val _ => rfl
  | .app1 o x => by simp only [subst, clip, eval, eval_subst a x]
  | .app2 o x y => by simp only [subst, clip, eval, eval_subst a x, eval_subst a y]
end T

/-- What a side's states can be carried over by, to values and to other terms -/
structure Mapped {S S' : Type} (mapV : (T → Value) → S → S') (mapT : (T → T) → S → S) : Prop where
  comp : ∀ g f s, mapV g (mapT f s) = mapV (g ∘ f) s

/-! ## Of one side -/

def SRec.closed (n : Nat) (r : SRec) : Bool :=
  r.id < n && r.parent.map (T.clip n) = r.parent && mapCells (T.clip n) r.cells = r.cells && r.finds.all fun p => p.2.all (· < n)

/-- It speaks of no symbol but the first `n`. -/
def Side.closed {S : Type} [DecidableEq S] (mapT : (T → T) → S → S) (n : Nat) (s : Side S) : Bool :=
  mapT (T.clip n) s.state = s.state && s.store.all (SRec.closed n)

/-- The symbol `i` stands for the record that `j` does in the case. -/
def names (θ : Array T) (i j : Nat) : Bool := θ[i]? = some (.sym j)

/-- `q` is what `r` says, with the symbols replaced. -/
def SRec.covers (θ : Array T) (r q : SRec) : Bool :=
  names θ r.id q.id &&
  (match r.parent with
    | none => true
    | some p => q.parent = some (p.subst θ)) &&
  (r.cells.all fun x => cellOf q.cells x.1 = (cellOf r.cells x.1).map (Cell.map (T.subst θ))) &&
  (!r.whole || (q.whole && q.cells.all fun x => (cellOf r.cells x.1).isSome)) &&
  r.finds.all fun p => q.finds.any fun x => x.1 = p.1 && match p.2, x.2 with
    | none, none => true
    | some i, some j => names θ i j
    | _, _ => false

/-- `c` is `e` with the symbols replaced; records that are of no more use to `e` may be there besides. -/
def Side.covers {S : Type} [DecidableEq S] (mapT : (T → T) → S → S) (θ : Array T) (e c : Side S) : Bool :=
  mapT (T.subst θ) e.state = c.state &&
  (e.store.all fun r => c.store.any fun q => r.covers θ q) &&
  e.store.all fun r => e.store.all fun q => r.id = q.id || θ[r.id]? ≠ θ[q.id]?

theorem cellOf_in {V : Type} {k : Key} {c : Cell V} : ∀ {cells : List (Key × Cell V)}, cellOf cells k = some c → (k, c) ∈ cells
  | [], e => by cases e
  | (k', c') :: rest, e => by
    simp only [cellOf] at e
    split at e
    · next q => cases e; subst q; exact List.mem_cons_self ..
    · exact List.mem_cons_of_mem _ (cellOf_in e)

theorem names_ok {θ : Array T} {i j : Nat} (h : names θ i j = true) {ρ ρ' : Valuation} (ag : Agree θ.size (T.through θ ρ) ρ') : ρ' i = ρ j := by
  simp only [names, decide_eq_true_eq] at h
  rw [ag i (got_lt h)]
  simp only [T.through, h]; rfl

/-- What it says of the symbols: the record of the case, and that its bindings are known there -/
theorem record_covers {θ : Array T} {r q : SRec} (cl : r.closed θ.size = true) (co : r.covers θ q = true) {ρ ρ' : Valuation}
    (ag : Agree θ.size (T.through θ ρ) ρ') : ρ' r.id = ρ q.id ∧ (∀ k, (cellOf r.cells k).isSome = true → (cellOf q.cells k).isSome = true) ∧
      ∀ {recs a x}, RecordOk ρ recs q a x → RecordOk ρ' recs r a x := by
  simp only [SRec.closed, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at cl
  simp only [SRec.covers, Bool.and_eq_true, List.all_eq_true, Bool.or_eq_true, Bool.not_eq_true', decide_eq_true_eq, List.any_eq_true] at co
  obtain ⟨⟨⟨_, cp⟩, cc⟩, cf⟩ := cl
  obtain ⟨⟨⟨⟨hn, hp⟩, hc⟩, hw⟩, hf⟩ := co
  have same := names_ok hn ag
  have term : ∀ t : T, t.clip θ.size = t → t.eval ρ' = (t.subst θ).eval ρ := fun t q => by rw [T.eval_subst ag, q]
  have cell : ∀ k c, cellOf r.cells k = some c → cellOf q.cells k = some (c.map (T.subst θ)) := fun k c e => by
    rw [hc _ (cellOf_in e), e]; rfl
  refine ⟨same, fun k h => ?_, fun {recs a x} o => ⟨by rw [same]; exact o.id, o.is, fun k c e => ?_, fun w k e => ?_, fun t e => ?_, fun p m => ?_⟩⟩
  · obtain ⟨c, e⟩ := Option.isSome_iff_exists.1 h
    rw [cell k c e]; rfl
  · rw [o.cells k _ (cell k c e)]
    have cl : c.map (T.clip θ.size) = c := by
      have := cellOf_map (T.clip θ.size) k r.cells
      rw [cc, e] at this
      simpa using this.symm
    congr 1
    conv => rhs; rw [← cl]
    cases c with
    | mk v k => cases v <;> simp [Cell.map, T.eval_subst ag]
  · rcases hw with h | ⟨qw, h⟩
    · rw [w] at h; cases h
    · refine o.whole qw k ?_
      cases ek : cellOf q.cells k with
      | none => rfl
      | some c => have := h _ (cellOf_in ek); simp only [e] at this; cases this
  · rw [e] at hp cp
    simp only [decide_eq_true_eq, Option.map_some, Option.some.injEq] at hp cp
    rw [term t cp]
    exact o.parent _ hp
  · obtain ⟨y, my, ek, hy⟩ := hf p m
    obtain ⟨u, f, l⟩ := o.finds y my
    refine ⟨u, by rw [← ek]; exact f, ?_⟩
    revert hy l
    cases p.2 <;> cases y.2 <;> intro hy l
    · cases u <;> exact l
    · cases hy
    · cases hy
    · cases u with
      | none => exact l
      | some b => exact (names_ok hy ag).trans l

theorem covers_ok {S S' : Type} [DecidableEq S] {mapV : (T → Value) → S → S'} {mapT : (T → T) → S → S} (M : Mapped mapV mapT) {θ : Array T}
    {e c : Side S} (cl : e.closed mapT θ.size = true) (co : e.covers mapT θ c = true) {ρ : Valuation} {n : Nat} {s : S'} {recs : Array Rec}
    (ok : SideOk mapV n ρ c s recs) : SideOk mapV θ.size (T.through θ ρ) e s recs := by
  intro ρ' ag
  obtain ⟨es, st⟩ := ok ρ (.refl _ _)
  simp only [Side.closed, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at cl
  simp only [Side.covers, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true, List.any_eq_true, Bool.or_eq_true, ne_eq] at co
  obtain ⟨cs, cr⟩ := cl
  obtain ⟨⟨os, or_⟩, apart⟩ := co
  have fn : T.eval ρ' ∘ T.clip θ.size = T.eval ρ ∘ T.subst θ := funext fun t => (T.eval_subst ag t).symm
  refine ⟨by rw [← es, ← os, M.comp, ← fn, ← M.comp, cs], ⟨fun r m => ?_, fun r m r' m' ne same => ?_⟩⟩
  · obtain ⟨q, mq, h⟩ := or_ r m
    obtain ⟨a, x, o⟩ := st.each q mq
    exact ⟨a, x, (record_covers (cr r m) h ag).2.2 o⟩
  · obtain ⟨q, mq, h⟩ := or_ r m
    obtain ⟨q', mq', h'⟩ := or_ r' m'
    obtain ⟨e₁, k₁, _⟩ := record_covers (cr r m) h ag
    obtain ⟨e₂, k₂, _⟩ := record_covers (cr r' m') h' ag
    have ne' : q.id ≠ q'.id := by
      intro i
      rcases apart r m r' m' with x | x
      · exact ne x
      · simp only [SRec.covers, names, Bool.and_eq_true, decide_eq_true_eq] at h h'
        exact x (by rw [h.1.1.1.1, h'.1.1.1.1, i])
    obtain ⟨w, w', d⟩ := st.apart q mq q' mq' ne' (by rw [← e₁, ← e₂]; exact same)
    have part : ∀ {r q : SRec}, r.covers θ q = true → q.whole = false → r.whole = false := by
      intro r q h w
      simp only [SRec.covers, Bool.and_eq_true, Bool.or_eq_true, Bool.not_eq_true'] at h
      rcases h.1.2 with x | ⟨x, _⟩
      · exact x
      · rw [w] at x; cases x
    refine ⟨part h w, part h' w', fun k kn => ?_⟩
    have := d k (k₁ k kn)
    cases z : cellOf r'.cells k with
    | none => rfl
    | some c => have y := k₂ k (by rw [z]; rfl); rw [this] at y; cases y

/-! ## Shared bindings -/

def Entry.closed (n : Nat) (e : Entry) : Bool :=
  e.left.1 < n && (e.right.all fun q => q.1 < n) && e.was.map (T.clip n) = e.was

/-- They are the same binding. -/
def Entry.alike (θ : Array T) (x y : Entry) : Bool :=
  names θ x.left.1 y.left.1 && x.left.2 = y.left.2 && x.flags = y.flags && match x.right, y.right with
    | none, none => true
    | some p, some q => names θ p.1 q.1 && p.2 = q.2
    | _, _ => false

/-- Whether a store knows a binding of the case -/
def knownIn (θ : Array T) (store : List SRec) (p : Nat × Key) : Bool := store.any fun r => names θ r.id p.1 && (cellOf r.cells p.2).isSome

/-- Neither side of the binding is known to `e`. -/
def Conf.lacks (θ : Array T) (e : Conf) (y : Entry) : Bool :=
  !knownIn θ e.a.store y.left && y.right.all fun q => !knownIn θ e.b.store q

def Conf.closed (e : Conf) : Bool :=
  e.a.closed J.map e.K.size && e.b.closed Il.I.map e.K.size && (e.facts.all fun f => f.1.map (T.clip e.K.size) = f.1) &&
  e.shared.all (Entry.closed e.K.size) && e.unsure.all (Entry.closed e.K.size)

def Conf.covers (θ : Array T) (e c : Conf) : Bool :=
  θ.size = e.K.size && c.pending = [] && e.pending = [] &&
  ((List.range e.K.size).all fun i => match θ[i]?, e.K[i]? with
    | some t, some ts => within (t.tags c.K) ts
    | _, _ => false) &&
  (e.facts.all fun f => known c.K c.facts (f.1.map (T.subst θ)) = some f.2) &&
  e.a.covers J.map θ c.a && e.b.covers Il.I.map θ c.b &&
  c.synced &&
  (c.shared.all fun y => e.lacks θ y ||e.shared.any fun x => x.alike θ y) &&
  (e.shared.all fun x => c.shared.any fun y => x.alike θ y && x.outer = y.outer &&
    (!x.outer || x.was.map (T.subst θ) = (valueOf c.a.store y.left).bind (·.value))) &&
  e.unsure.all fun x => (c.unsure.any fun y => x.alike θ y) || c.shared.any fun y => y.outer && x.alike θ y && e.lacks θ y

theorem alike_ok {θ : Array T} {x y : Entry} (h : x.alike θ y = true) {ρ ρ' : Valuation} (ag : Agree θ.size (T.through θ ρ) ρ') {k : Link}
    (i : y.Is ρ k) : x.Is ρ' k := by
  simp only [Entry.alike, Bool.and_eq_true, decide_eq_true_eq] at h
  obtain ⟨⟨⟨hn, hk⟩, hf⟩, hr⟩ := h
  refine ⟨(names_ok hn ag).trans i.1, hk.trans i.2.1, hf.trans i.2.2.1, ?_⟩
  have r := i.2.2.2
  cases ex : x.right <;> cases ey : y.right <;> rw [ex, ey] at hr <;> cases ek : k.right <;> rw [ey, ek] at r <;>
    first | trivial | (cases hr; done) | (exact r.elim) | skip
  simp only [Bool.and_eq_true, decide_eq_true_eq] at hr
  exact ⟨(names_ok hr.1 ag).trans r.1, hr.2.trans r.2⟩

theorem knownIn_ok {S : Type} {θ : Array T} {e c : Side S} (cl : ∀ r ∈ e.store, r.closed θ.size = true)
    (co : ∀ r ∈ e.store, ∃ q ∈ c.store, r.covers θ q = true) {ρ ρ' : Valuation}
    (ag : Agree θ.size (T.through θ ρ) ρ') {recs : Array Rec} (ok : StoreOk ρ c.store recs) {l : Loc} (m : Mine ρ' e.store l) :
    Mine ρ c.store l ∧ ∀ p d, valueOf c.store p = some d → ρ p.1 = .record l.1 → p.2 = l.2 → knownIn θ e.store p = true := by
  obtain ⟨r, mr, er, kr⟩ := m
  obtain ⟨q, mq, h⟩ := co r mr
  obtain ⟨e₁, k₁, _⟩ := record_covers (cl r mr) h ag
  refine ⟨⟨q, mq, by rw [← e₁]; exact er, k₁ _ kr⟩, fun p d ed ep kp => ?_⟩
  have i := known_apart ok mq (k₁ _ kr) ed kp (by rw [← e₁, er, ep])
  simp only [knownIn, List.any_eq_true, Bool.and_eq_true]
  refine ⟨r, mr, ?_, by rw [kp]; exact kr⟩
  simp only [SRec.covers, Bool.and_eq_true] at h
  rw [← i]; exact h.1.1.1.1

section
variable {W : Type} {spec : Nat → Option Around} {β₀ : List Link} {z₁ z₂ : Array Rec}

theorem conf_covers (hz : ∀ k ∈ β₀, k.left.1 < z₁.size) {θ : Array T} {e c : Conf} (cl : e.closed = true) (co : e.covers θ c = true)
    {ρ : Valuation} {s₁ s₂} {w₁ w₂ : St W} (ok : ConfOk spec β₀ z₁ z₂ ρ c s₁ w₁ s₂ w₂) :
    ConfOk spec β₀ z₁ z₂ (T.through θ ρ) e s₁ w₁ s₂ w₂ := by
  have cl₀ := cl
  simp only [Conf.closed, Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq] at cl
  simp only [Conf.covers, Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq] at co
  obtain ⟨⟨⟨⟨ca, cb⟩, cf⟩, cs⟩, cu⟩ := cl
  obtain ⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨size, np⟩, np'⟩, ks⟩, fs⟩, oa⟩, ob⟩, syn⟩, gone⟩, sh⟩, un⟩ := co
  rw [← size] at ca cb cf cs cu
  have a := covers_ok ⟨fun g f s => J.map_map f g s⟩ ca oa ok.a
  have b := covers_ok ⟨fun g f s => Il.I.map_map f g s⟩ cb ob ok.b
  have closedA := ca
  have closedB := cb
  have coverA := oa
  have coverB := ob
  simp only [Side.closed, Bool.and_eq_true, List.all_eq_true] at closedA closedB
  simp only [Side.covers, Bool.and_eq_true, List.all_eq_true, List.any_eq_true] at coverA coverB
  have here := Agree.refl θ.size (T.through θ ρ)
  have sa := (ok.a ρ (.refl _ _)).2
  have sb := (ok.b ρ (.refl _ _)).2
  have ids : IdsOk e := by
    have low : ∀ {r : SRec}, r.closed θ.size = true → r.id < e.K.size := by
      intro r h; simp only [SRec.closed, Bool.and_eq_true, decide_eq_true_eq] at h; rw [← size]; exact h.1.1.1
    have lowE : ∀ {x : Entry}, x.closed θ.size = true → x.Low e.K.size := by
      intro x h
      simp only [Entry.closed, Bool.and_eq_true, decide_eq_true_eq] at h
      rw [← size]
      refine ⟨h.1.1, fun q eq => ?_⟩
      have := h.1.2; rw [eq] at this; simpa using this
    exact ⟨fun r m => low (closedA.2 r m), fun r m => low (closedB.2 r m), fun x m => lowE (cs x m), fun x m => lowE (cu x m)⟩
  obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
  have h := held ρ (.refl _ _)
  obtain ⟨g, f⟩ := synced_ok hz h np sa sb syn
  have agree := syn
  simp only [Conf.synced, List.all_eq_true] at agree
  have mineA := fun {l : Loc} (m : Mine (T.through θ ρ) e.a.store l) => knownIn_ok (e := e.a) (c := c.a) closedA.2 (fun r m => by
    obtain ⟨q, x, y⟩ := coverA.1.2 r m; exact ⟨q, x, y⟩) here sa m
  have mineB := fun {l : Loc} (m : Mine (T.through θ ρ) e.b.store l) => knownIn_ok (e := e.b) (c := c.b) closedB.2 (fun r m => by
    obtain ⟨q, x, y⟩ := coverB.1.2 r m; exact ⟨q, x, y⟩) here sb m
  -- what is lacking is so on both sides
  have lacking : ∀ y ∈ c.shared, e.lacks θ y = true → ∀ k, y.Is ρ k → ¬Mine (T.through θ ρ) e.a.store k.left ∧
      ∀ q, k.right = some q → ¬Mine (T.through θ ρ) e.b.store q := by
    intro y my lack k i
    simp only [Conf.lacks, Bool.and_eq_true, Bool.not_eq_true'] at lack
    refine ⟨fun m => ?_, fun q eq m => ?_⟩
    · obtain ⟨d, ed⟩ := agrees_known (agree y my)
      have := (mineA m).2 _ d ed i.1 i.2.1
      rw [lack.1] at this; cases this
    · obtain ⟨p, ep, hp, kp⟩ := i.right eq
      obtain ⟨d, ed⟩ := agrees_right (agree y my) ep
      have := (mineB m).2 _ d ed hp kp
      have no := lack.2
      rw [ep] at no
      simp only [Option.all_some, Bool.not_eq_true'] at no
      rw [no] at this; cases this
  refine ⟨?_, ?_, size ▸ a, size ▸ b, ids, held_new np' g f ids (fun l m => ?_) (fun l m => ?_) (fun x m => ?_) fun x m => ?_⟩
  · intro i ts q
    have l : i < e.K.size := got_lt q
    have k := ks i (List.mem_range.2 l)
    rw [q] at k
    cases t : θ[i]? with
    | none => rw [t] at k; cases k
    | some t' =>
      rw [t] at k
      simp only [T.through, t]
      exact within_mem k (T.tags_ok ok.fits t')
  · rw [← size]
    intro ρ' ag f m
    have k := known_ok ok.fits (ok.facts ρ (.refl _ _)) (fs f m)
    have fn : T.eval ρ' ∘ T.clip θ.size = T.eval ρ ∘ T.subst θ := funext fun t => (T.eval_subst ag t).symm
    rw [Cond.map_map, ← fn, ← Cond.map_map, cf f m] at k
    exact k
  · have mc := (mineA m).1
    refine ⟨h.old₁ l (h.mine₁ l mc), fun k mk el => ?_⟩
    obtain ⟨y, my, i⟩ := h.shared₁ k mk (h.mine₁ _ (by rw [el]; exact mc))
    have := gone y my
    rw [Bool.or_eq_true] at this
    rcases this with lack | this
    · exact absurd (by rw [el]; exact m) (lacking y my lack k i).1
    · obtain ⟨x, mx, al⟩ := List.any_eq_true.1 this
      exact ⟨x, mx, alike_ok al here i⟩
  · have mc := (mineB m).1
    refine ⟨h.old₂ l (h.mine₂ l mc), fun k mk el => ?_⟩
    obtain ⟨y, my, i⟩ := h.shared₂ k mk l el (h.mine₂ _ mc)
    have := gone y my
    rw [Bool.or_eq_true] at this
    rcases this with lack | this
    · exact absurd m ((lacking y my lack k i).2 l el)
    · obtain ⟨x, mx, al⟩ := List.any_eq_true.1 this
      exact ⟨x, mx, alike_ok al here i⟩
  · obtain ⟨y, my, hy⟩ := List.any_eq_true.1 (sh x m)
    simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true, Bool.not_eq_true'] at hy
    obtain ⟨⟨al, outer⟩, was⟩ := hy
    obtain ⟨k, mk, i, no, yes⟩ := h.listed y my
    refine ⟨k, mk, alike_ok al here i, fun o => no (outer ▸ o), fun o => ⟨(yes (outer ▸ o)).1, ?_⟩⟩
    obtain ⟨v, ev, _⟩ := g.holds k mk
    refine ⟨v, ev, fun ρ' ag => ?_⟩
    rcases was with was | was
    · rw [o] at was; cases was
    · obtain ⟨d, ed⟩ := agrees_known (agree y my)
      have at_ := valueOf_ok sa ed i.1
      rw [i.2.1, show (k.left.1, k.left.2) = k.left from rfl, ev] at at_
      cases at_
      rw [ed] at was
      rw [← size] at ag
      have cw := cs x m
      simp only [Entry.closed, Bool.and_eq_true, decide_eq_true_eq] at cw
      have cw := cw.2
      show d.value.map _ = _
      rw [show d.value = x.was.map (T.subst θ) from was.symm]
      conv => rhs; rw [← cw]
      cases x.was with
      | none => rfl
      | some t => simp [T.eval_subst ag]
  · have := un x m
    rw [Bool.or_eq_true] at this
    rcases this with this | this
    · obtain ⟨y, my, al⟩ := List.any_eq_true.1 this
      obtain ⟨k, mk, i, n₁, n₂⟩ := h.unsure y my
      exact ⟨k, mk, alike_ok al here i, fun m => n₁ (h.mine₁ _ (mineA m).1), fun q eq m => n₂ q eq (h.mine₂ _ (mineB m).1)⟩
    · obtain ⟨y, my, hy⟩ := List.any_eq_true.1 this
      simp only [Bool.and_eq_true] at hy
      obtain ⟨⟨outer, al⟩, lack⟩ := hy
      obtain ⟨k, mk, i, _, yes⟩ := h.listed y my
      exact ⟨k, (yes outer).1, alike_ok al here i, lacking y my lack k i⟩
end

end Js

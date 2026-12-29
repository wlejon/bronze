/-
The checker. It is given a table of pairs of states, over terms, one of the
source's machine and one of the compiled function's, and sees that from each of
them the two do the same until they are at a pair of the table again (`explore`).

Who made the table, and who says what to look at next (`Policy`), does not
matter: `table_ok` holds whatever they are.
-/
import Js.Lifted
import Js.Meets
namespace Js

structure Conf where
  K : T.Kinds
  facts : List Fact
  a : Side (J T)
  b : Side (Il.I T)

abbrev Js₁ (strict : Bool) : Machine T (J T) := J.machine strict
abbrev Il₂ (f : Il.Func) : Machine T (Il.I T) := Il.machine f

/-! ## A pair that is a case of one of the table -/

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

def SRec.map (f : T → T) (r : SRec) : SRec := { r with parent := f r.parent, cells := mapCells f r.cells }

/-- It speaks of no symbol but the first `n`. -/
def Side.closed {S : Type} [DecidableEq S] (mapT : (T → T) → S → S) (n : Nat) (s : Side S) : Bool :=
  mapT (T.clip n) s.state = s.state && s.store.all fun r => r.id < n && r.map (T.clip n) = r

/-- `c` is `e` with the symbols replaced; records that are of no more use to `e` may be there besides. -/
def Side.covers {S : Type} [DecidableEq S] (mapT : (T → T) → S → S) (θ : Array T) (e c : Side S) : Bool :=
  mapT (T.subst θ) e.state = c.state &&
  (e.store.all fun r => c.store.any fun q => θ[r.id]? = some (.sym q.id) && q.parent = r.parent.subst θ && q.cells = mapCells (T.subst θ) r.cells) &&
  e.store.all fun r => e.store.all fun q => r.id = q.id || θ[r.id]? ≠ θ[q.id]?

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
  have term : ∀ t : T, t.clip θ.size = t → t.eval ρ' = (t.subst θ).eval ρ := fun t q => by rw [T.eval_subst ag, q]
  -- the record of `c` that one of `e` is
  have found : ∀ r ∈ e.store, ∃ q ∈ c.store, ρ' r.id = ρ q.id ∧ θ[r.id]? = some (.sym q.id) ∧ r.parent.eval ρ' = q.parent.eval ρ ∧
      mapCells (T.eval ρ') r.cells = mapCells (T.eval ρ) q.cells := by
    intro r m
    obtain ⟨q, mq, ⟨ei, ep⟩, ec⟩ := or_ r m
    obtain ⟨l, rm⟩ := cr r m
    have rp : r.parent.clip θ.size = r.parent := congrArg SRec.parent rm
    have rc : mapCells (T.clip θ.size) r.cells = r.cells := congrArg SRec.cells rm
    refine ⟨q, mq, ?_, ei, by rw [ep, term _ rp], ?_⟩
    · rw [ag r.id l]; simp only [T.through, ei]; rfl
    · rw [ec, mapCells_mapCells, ← fn, ← mapCells_mapCells, rc]
  constructor
  · rw [← es, ← os, M.comp, ← fn, ← M.comp, cs]
  · constructor
    · intro r m
      obtain ⟨q, mq, ei, _, ep, ec⟩ := found r m
      obtain ⟨a, ea, er, below⟩ := st.each q mq
      exact ⟨a, by rw [ei, ea], by rw [ep, ec, er], by rw [ep]; exact below⟩
    · intro r m r' m' ne
      obtain ⟨q, mq, ei, eθ, _⟩ := found r m
      obtain ⟨q', mq', ei', eθ', _⟩ := found r' m'
      rw [ei, ei']
      refine st.apart q mq q' mq' fun same => ?_
      rcases apart r m r' m' with x | x
      · exact ne x
      · exact x (by rw [eθ, eθ', same])

def Conf.closed (e : Conf) : Bool :=
  e.a.closed J.map e.K.size && e.b.closed Il.I.map e.K.size && e.facts.all fun f => f.1.map (T.clip e.K.size) = f.1

def Conf.covers (θ : Array T) (e c : Conf) : Bool :=
  θ.size = e.K.size &&
  ((List.range e.K.size).all fun i => match θ[i]?, e.K[i]? with
    | some t, some ts => within (t.tags c.K) ts
    | _, _ => false) &&
  (e.facts.all fun f => known c.K c.facts (f.1.map (T.subst θ)) = some f.2) &&
  e.a.covers J.map θ c.a && e.b.covers Il.I.map θ c.b

/-- The pair of states on values is one that the pair on terms stands for, with `ρ` for the symbols. -/
structure ConfOk (ρ : Valuation) (c : Conf) (s₁ : J Value) (r₁ : Array Rec) (s₂ : Il.I Value) (r₂ : Array Rec) : Prop where
  fits : T.Fits c.K ρ
  facts : FactsOk c.K.size ρ c.facts
  a : SideOk J.map c.K.size ρ c.a s₁ r₁
  b : SideOk Il.I.map c.K.size ρ c.b s₂ r₂

theorem conf_covers {θ : Array T} {e c : Conf} (cl : e.closed = true) (co : e.covers θ c = true) {ρ : Valuation} {s₁ r₁ s₂ r₂}
    (ok : ConfOk ρ c s₁ r₁ s₂ r₂) : ConfOk (T.through θ ρ) e s₁ r₁ s₂ r₂ := by
  simp only [Conf.closed, Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq] at cl
  simp only [Conf.covers, Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq] at co
  obtain ⟨⟨ca, cb⟩, cf⟩ := cl
  obtain ⟨⟨⟨⟨size, ks⟩, fs⟩, oa⟩, ob⟩ := co
  rw [← size] at ca cb cf
  refine ⟨?_, ?_, ?_, ?_⟩
  · intro i ts q
    have l : i < e.K.size := lt_size q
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
  · rw [← size]; exact covers_ok ⟨fun g f s => J.map_map f g s⟩ ca oa ok.a
  · rw [← size]; exact covers_ok ⟨fun g f s => Il.I.map_map f g s⟩ cb ob ok.b

/-! ## From a pair on -/

inductive Act where
  | left | right                          -- a step of one side that needs nothing of the world
  | splitLeft | splitRight                -- a condition of one side, both ways
  | both                                  -- an operation both ask for, or the end
  | cover (i : Nat) (θ : Array T)         -- a pair of the table
  | stop

/-- What to do next, told whether each side has taken a step -/
abbrev Policy := Bool → Bool → Conf → Act

/-- An operation as it is asked for, in one form where two say the same -/
structure Asked where
  op : Op
  args : List T
  negates : Bool := false      -- what the side is given is the opposite of what the operation gives
  deriving DecidableEq

def termKey : T → Option Str
  | .val v => keyText v
  | _ => none

/-- `!=` is the opposite of `==`, and `a[0]` is `a["0"]`. -/
def asked (o : Op) (args : List T) : Asked :=
  match o, args with
  | .bin .ne, [a, b] => ⟨.bin .eq, [a, b], true⟩
  | .host op, args => ⟨.host (op.named termKey args).1, (op.named termKey args).2, false⟩
  | o, args => ⟨o, args, false⟩

def Op.stores : Op → Bool
  | .host op => op.stores
  | _ => false

/-- What is delivered of what was asked for, if that gives `t` -/
def answer (q : Asked) (t : T) : T :=
  if q.op.stores then q.args.getLastD (.val .undef) else if q.negates then T.not t else t

def isRaise : Op → Bool
  | .raise _ _ => true
  | _ => false

def explore (m₁ : Machine T (J T)) (m₂ : Machine T (Il.I T)) (tab : Array Conf) (policy : Policy) : Nat → Bool → Bool → Conf → Bool
  | 0, _, _, _ => false
  | n + 1, p₁, p₂, c => match policy p₁ p₂ c with
    | .left => match silent m₁ c.K c.facts c.a with
      | some (K, a) => explore m₁ m₂ tab policy n true p₂ ⟨K, c.facts, a, c.b⟩
      | none => false
    | .right => match silent m₂ c.K c.facts c.b with
      | some (K, b) => explore m₁ m₂ tab policy n p₁ true ⟨K, c.facts, c.a, b⟩
      | none => false
    | .splitLeft => match m₁.step c.a.state with
      | .test q yes no =>
        explore m₁ m₂ tab policy n true p₂ ⟨c.K, learnt q true :: c.facts, { c.a with state := yes }, c.b⟩ &&
        explore m₁ m₂ tab policy n true p₂ ⟨c.K, learnt q false :: c.facts, { c.a with state := no }, c.b⟩
      | _ => false
    | .splitRight => match m₂.step c.b.state with
      | .test q yes no =>
        explore m₁ m₂ tab policy n p₁ true ⟨c.K, learnt q true :: c.facts, c.a, { c.b with state := yes }⟩ &&
        explore m₁ m₂ tab policy n p₁ true ⟨c.K, learnt q false :: c.facts, c.a, { c.b with state := no }⟩
      | _ => false
    | .both => match m₁.step c.a.state, m₂.step c.b.state with
      | .op o args s, .op o' args' s' =>
        (asked o args).op = (asked o' args').op && (asked o args).args = (asked o' args').args &&
        (isRaise o || explore m₁ m₂ tab policy n true true
          ⟨c.K.push (givesTags (asked o args).op ((asked o args).args.map (T.tags c.K))), c.facts,
            { c.a with state := m₁.deliver s (answer (asked o args) (.sym c.K.size)) },
            { c.b with state := m₂.deliver s' (answer (asked o' args') (.sym c.K.size)) }⟩) &&
        explore m₁ m₂ tab policy n true true
          ⟨c.K.push anyTag, c.facts, { c.a with state := m₁.raise s (.sym c.K.size) }, { c.b with state := m₂.raise s' (.sym c.K.size) }⟩
      | .ret v, .ret v' => v = v'
      | .thr v, .thr v' => v = v'
      | _, _ => false
    | .cover i θ => p₁ && p₂ && match tab[i]? with
      | some e => e.covers θ c
      | none => false
    | .stop => false

/-- What is shown of a table that is accepted -/
def Table (m₁ : Machine T (J T)) (m₂ : Machine T (Il.I T)) (tab : Array Conf) (policy : Policy) (fuel : Nat) : Prop :=
  ∀ e ∈ tab, e.closed = true ∧ explore m₁ m₂ tab policy fuel false false e = true

/-- The pairs of states that one of the table stands for -/
def InTable (tab : Array Conf) : Pairs (J Value) (Il.I Value) := fun s₁ r₁ s₂ r₂ => ∃ e ∈ tab, ∃ ρ, ConfOk ρ e s₁ r₁ s₂ r₂

/-- An access by a key that is told is the one by its text, with whatever the terms stand for. -/
theorem named_eval (ρ : Valuation) (op : HostOp) (args : List T) :
    (op.named termKey args).1.named keyText ((op.named termKey args).2.map (T.eval ρ)) = op.named keyText (args.map (T.eval ρ)) := by
  have told : ∀ {k : T} {s : Str}, termKey k = some s → keyText (k.eval ρ) = some s := by
    intro k s e
    cases k <;> first | exact e | cases e
  cases op
  case getAt =>
    match args with
    | [a, k] =>
      cases q : termKey k with
      | none => simp only [HostOp.named, q]
      | some s => simp only [HostOp.named, q, List.map_cons, List.map_nil, told q]
    | [] | [_] | _ :: _ :: _ :: _ => rfl
  case setAt st =>
    match args with
    | [a, k, v] =>
      cases q : termKey k with
      | none => simp only [HostOp.named, q]
      | some s => simp only [HostOp.named, q, List.map_cons, List.map_nil, told q]
    | [] | [_] | [_, _] | _ :: _ :: _ :: _ :: _ => rfl
  all_goals rfl

theorem named_stores {V : Type} (key : V → Option Str) (d : V) (op : HostOp) (args : List V) :
    (op.named key args).1.stores = op.stores ∧ (op.stores = true → (op.named key args).2.getLastD d = args.getLastD d) := by
  unfold HostOp.named
  split
  · split <;> exact ⟨rfl, fun e => by cases e⟩
  · split <;> exact ⟨rfl, fun _ => rfl⟩
  · exact ⟨rfl, fun _ => rfl⟩

theorem stores_ok {o : Op} {args : List Value} {W : Type} {h : Host W} {w u : W} {v : Value} (s : o.stores = true)
    (e : perform h o args w = some (.ok v, u)) : v = args.getLastD .undef := by
  cases o <;> first | (cases s; done) | skip
  next op =>
  obtain ⟨a, b⟩ := named_stores keyText .undef op args
  simp only [perform, bind, M.bind, a, show op.stores = true from s, ite_true, b s, Pure.pure, M.pure] at e
  split at e <;> cases e
  rfl

theorem asked_ok {o : Op} {args : List T} {ρ : Valuation} {W : Type} (h : Host W) (w : W) :
    perform h o (args.map (T.eval ρ)) w = match perform h (asked o args).op ((asked o args).args.map (T.eval ρ)) w with
      | none => none
      | some (.ok v, w) => some (.ok (if (asked o args).negates then quiet (.un .not) [v] else v), w)
      | some (.thr v, w) => some (.thr v, w) := by
  have same : ∀ x : Option (Res Value × W), x = match x with
      | none => none
      | some (.ok v, w) => some (.ok v, w)
      | some (.thr v, w) => some (.thr v, w) := by
    intro x
    match x with
    | none => rfl
    | some (.ok _, _) => rfl
    | some (.thr _, _) => rfl
  have either : asked o args = ⟨o, args, false⟩ ∨ (∃ a b, o = .bin .ne ∧ args = [a, b]) ∨ ∃ op, o = .host op := by
    unfold asked
    split
    · next a b => exact .inr (.inl ⟨a, b, rfl, rfl⟩)
    · exact .inr (.inr ⟨_, rfl⟩)
    · exact .inl rfl
  rcases either with e | ⟨a, b, rfl, rfl⟩ | ⟨op, rfl⟩
  · rw [e]; exact same _
  rotate_left
  · have e : perform h (.host op) (args.map (T.eval ρ)) = perform h (asked (.host op) args).op ((asked (.host op) args).args.map (T.eval ρ)) := by
      simp only [asked, perform, named_eval]
    rw [e]; exact same _
  · simp only [asked, List.map_cons, List.map_nil, perform, binary, bind, M.bind, ite_true]
    cases isLooselyEqual h (a.eval ρ) (b.eval ρ) w with
    | none => rfl
    | some r => obtain ⟨r, w⟩ := r; cases r <;> rfl

/-- What is delivered stands for what the side is given. -/
theorem answer_ok {q : Asked} {t : T} {ρ : Valuation} {W : Type} {h : Host W} {w u : W} (n : q.negates = true → q.op.stores = false)
    (e : perform h q.op (q.args.map (T.eval ρ)) w = some (.ok (t.eval ρ), u)) :
    (answer q t).eval ρ = if q.negates then quiet (.un .not) [t.eval ρ] else t.eval ρ := by
  unfold answer
  split
  · next s =>
    have : q.negates = false := by
      cases x : q.negates
      · rfl
      · rw [n x] at s; cases s
    rw [this, stores_ok s e]
    simp only [Bool.false_eq_true, ite_false, List.getLastD_eq_getLast?, List.getLast?_map]
    cases q.args.getLast? <;> rfl
  · split
    · exact T.eval_not ρ t
    · rfl

theorem asked_negates (o : Op) (args : List T) : (asked o args).negates = true → (asked o args).op.stores = false := by
  unfold asked
  split
  · exact fun _ => rfl
  · exact fun e => by cases e
  · exact fun e => by cases e

/-- Operands that are the same are so in the one form. -/
theorem asked_same {o : Op} {args : List T} {ρ ρ' : Valuation} (e : args.map (T.eval ρ') = args.map (T.eval ρ)) :
    (asked o args).args.map (T.eval ρ') = (asked o args).args.map (T.eval ρ) := by
  unfold asked
  split
  · exact e
  · next op args =>
    simp only [HostOp.named]
    split
    · split
      · simp only [List.map_cons, List.map_nil, List.cons.injEq] at e ⊢; exact ⟨e.1, trivial⟩
      · exact e
    · split
      · simp only [List.map_cons, List.map_nil, List.cons.injEq] at e ⊢; exact ⟨e.1, e.2.2.1, trivial⟩
      · exact e
    · exact e
  · exact e

section
variable {W : Type} {m₁ : Machine T (J T)} {m₂ : Machine T (Il.I T)} {v₁ : Machine Value (J Value)} {v₂ : Machine Value (Il.I Value)}

theorem facts_later {n m : Nat} {ρ ρ₁ : Valuation} {facts : List Fact} (h : FactsOk n ρ facts) (l : n ≤ m) (a : Agree n ρ ρ₁) : FactsOk m ρ₁ facts :=
  fun ρ' b => h ρ' (a.trans l b)

/-- A condition of a side is what it is, and the way taken is learnt. -/
theorem test_ok {S S' : Type} {mt : Machine T S} {mv : Machine Value S'} {map : (T → Value) → S → S'} (C : Carries mt mv map) (h : Host (State W))
    {K : T.Kinds} {facts : List Fact} {side : Side S} {ρ : Valuation} {s : S'} {w : State W} {q : Cond T} {yes no : S}
    (hf : FactsOk K.size ρ facts) (ok : SideOk map K.size ρ side s w.records) (e : mt.step side.state = .test q yes no) :
    ∃ (b : Bool) (s' : S'), mv.run1 h s w = .on s' w ∧ FactsOk K.size ρ (learnt q b :: facts) ∧
      SideOk map K.size ρ { side with state := if b then yes else no } s' w.records := by
  have at_ : ∀ ρ', Agree K.size ρ ρ' → mv.step s = .test (q.map (T.eval ρ')) (map (T.eval ρ') yes) (map (T.eval ρ') no) := by
    intro ρ' a
    have := C.step ρ' side.state
    rw [(ok ρ' a).1, e] at this
    exact this
  have here := at_ ρ (.refl _ _)
  have same : ∀ ρ', Agree K.size ρ ρ' → q.map (T.eval ρ') = q.map (T.eval ρ) ∧ map (T.eval ρ') yes = map (T.eval ρ) yes ∧
      map (T.eval ρ') no = map (T.eval ρ) no := by
    intro ρ' a
    have := (at_ ρ' a).symm.trans here
    simp only [Req.test.injEq] at this
    exact this
  refine ⟨(q.map (T.eval ρ)).holds, map (T.eval ρ) (if (q.map (T.eval ρ)).holds then yes else no), ?_, ?_, ?_⟩
  · simp only [Machine.run1, here]
    cases (q.map (T.eval ρ)).holds <;> rfl
  · intro ρ' a f m
    cases m with
    | head => exact learnt_ok (by rw [(same ρ' a).1])
    | tail _ m => exact hf ρ' a f m
  · intro ρ' a
    refine ⟨?_, (ok ρ' a).2⟩
    simp only
    cases (q.map (T.eval ρ)).holds
    · exact (same ρ' a).2.2
    · exact (same ρ' a).2.1

/-- What a side asks the world for, and where it goes on with what it is given -/
theorem op_ok {S S' : Type} {mt : Machine T S} {mv : Machine Value S'} {map : (T → Value) → S → S'} (C : Carries mt mv map) (h : Host (State W))
    {K : T.Kinds} {side : Side S} {ρ : Valuation} {s : S'} {w : State W} {o : Op} {args : List T} {s₁ : S}
    (ok : SideOk map K.size ρ side s w.records) (e : mt.step side.state = .op o args s₁) :
    (perform h (asked o args).op ((asked o args).args.map (T.eval ρ)) w = none → mv.run1 h s w = .hangs) ∧
    (∀ v u ts, u.records = w.records → perform h (asked o args).op ((asked o args).args.map (T.eval ρ)) w = some (.ok v, u) →
      ∃ s', mv.run1 h s w = .on s' u ∧
        SideOk map (K.push ts).size (set ρ K.size v) { side with state := mt.deliver s₁ (answer (asked o args) (.sym K.size)) } s' u.records) ∧
    (∀ v u ts, u.records = w.records → perform h (asked o args).op ((asked o args).args.map (T.eval ρ)) w = some (.thr v, u) →
      ∃ s', mv.run1 h s w = .on s' u ∧
        SideOk map (K.push ts).size (set ρ K.size v) { side with state := mt.raise s₁ (.sym K.size) } s' u.records) := by
  have at_ : ∀ ρ', Agree K.size ρ ρ' → mv.step s = .op o (args.map (T.eval ρ')) (map (T.eval ρ') s₁) := by
    intro ρ' a
    have := C.step ρ' side.state
    rw [(ok ρ' a).1, e] at this
    exact this
  have here := at_ ρ (.refl _ _)
  have same : ∀ ρ', Agree K.size ρ ρ' → map (T.eval ρ') s₁ = map (T.eval ρ) s₁ := by
    intro ρ' a
    have := (at_ ρ' a).symm.trans here
    simp only [Req.op.injEq] at this
    exact this.2.2
  have sameArgs : ∀ ρ', Agree K.size ρ ρ' → args.map (T.eval ρ') = args.map (T.eval ρ) := by
    intro ρ' a
    have := (at_ ρ' a).symm.trans here
    simp only [Req.op.injEq] at this
    exact this.2.1
  have later : ∀ {v : Value} {ts : Tags} {ρ' : Valuation}, Agree (K.push ts).size (set ρ K.size v) ρ' → Agree K.size ρ ρ' ∧ ρ' K.size = v := by
    intro v ts ρ' a
    refine ⟨(set_agree ρ K.size v).trans (by simp) a, ?_⟩
    rw [a K.size (by simp), set_same]
  have p := asked_ok (o := o) (args := args) (ρ := ρ) h w
  refine ⟨fun q => ?_, fun v u ts er q => ?_, fun v u ts er q => ?_⟩
  · rw [q] at p
    simp only [Machine.run1, here, p]
  · rw [q] at p
    refine ⟨_, by simp only [Machine.run1, here, p]; rfl, fun ρ' a => ?_⟩
    obtain ⟨a, ev⟩ := later a
    refine ⟨?_, by rw [er]; exact (ok ρ' a).2⟩
    have given : perform h (asked o args).op ((asked o args).args.map (T.eval ρ')) w = some (.ok ((T.sym K.size).eval ρ'), u) := by
      rw [asked_same (sameArgs ρ' a), q]; simp only [T.eval, ev]
    simp only [C.deliver, same ρ' a, answer_ok (asked_negates o args) given, T.eval, ev]
  · rw [q] at p
    refine ⟨_, by simp only [Machine.run1, here, p]; rfl, fun ρ' a => ?_⟩
    obtain ⟨a, ev⟩ := later a
    refine ⟨?_, by rw [er]; exact (ok ρ' a).2⟩
    simp only [C.raise, same ρ' a, T.eval, ev]

theorem explore_ok (C₁ : Carries m₁ v₁ J.map) (C₂ : Carries m₂ v₂ Il.I.map) (h : Host W) {tab : Array Conf} {policy : Policy}
    (cl : ∀ e ∈ tab, e.closed = true) : ∀ (n : Nat) (p₁ p₂ : Bool) (c : Conf), explore m₁ m₂ tab policy n p₁ p₂ c = true →
      ∀ ρ s₁ (w₁ : State W) s₂ (w₂ : State W), ConfOk ρ c s₁ w₁.records s₂ w₂.records → w₁.world = w₂.world →
        Meets v₁ v₂ h.lift (InTable tab) p₁ p₂ s₁ w₁ s₂ w₂ := by
  intro n
  induction n with
  | zero => intro p₁ p₂ c e; cases e
  | succ n ih =>
    intro p₁ p₂ c e ρ s₁ w₁ s₂ w₂ ok ew
    unfold explore at e
    split at e
    · -- a silent step of the source
      split at e
      · next K a q =>
        obtain ⟨grows, ρ₁, s', w', ag, fits, run, eww, ok'⟩ := silent_ok C₁ h.lift ok.fits ok.facts ok.a q
        exact .left run (ih _ _ _ e ρ₁ s' w' s₂ w₂ ⟨fits, facts_later ok.facts grows ag, ok', ok.b.later grows ag⟩ (eww.trans ew))
      · cases e
    · -- a silent step of the compiled function
      split at e
      · next K b q =>
        obtain ⟨grows, ρ₁, s', w', ag, fits, run, eww, ok'⟩ := silent_ok C₂ h.lift ok.fits ok.facts ok.b q
        exact .right run (ih _ _ _ e ρ₁ s₁ w₁ s' w' ⟨fits, facts_later ok.facts grows ag, ok.a.later grows ag, ok'⟩ (ew.trans eww.symm))
      · cases e
    · split at e
      · next q yes no st =>
        rw [Bool.and_eq_true] at e
        obtain ⟨b, s', run, hf, ok'⟩ := test_ok C₁ h.lift ok.facts ok.a st
        cases b
        · exact .left run (ih _ _ _ e.2 ρ s' w₁ s₂ w₂ ⟨ok.fits, hf, ok', ok.b⟩ ew)
        · exact .left run (ih _ _ _ e.1 ρ s' w₁ s₂ w₂ ⟨ok.fits, hf, ok', ok.b⟩ ew)
      · cases e
    · split at e
      · next q yes no st =>
        rw [Bool.and_eq_true] at e
        obtain ⟨b, s', run, hf, ok'⟩ := test_ok C₂ h.lift ok.facts ok.b st
        cases b
        · exact .right run (ih _ _ _ e.2 ρ s₁ w₁ s' w₂ ⟨ok.fits, hf, ok.a, ok'⟩ ew)
        · exact .right run (ih _ _ _ e.1 ρ s₁ w₁ s' w₂ ⟨ok.fits, hf, ok.a, ok'⟩ ew)
      · cases e
    · -- what both ask for
      split at e
      · next o args s o' args' s' e₁ e₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true] at e
        obtain ⟨⟨⟨same, ea⟩, value⟩, thrown⟩ := e
        obtain ⟨none₁, ok₁, thr₁⟩ := op_ok C₁ h.lift ok.a e₁
        obtain ⟨none₂, ok₂, thr₂⟩ := op_ok C₂ h.lift ok.b e₂
        rw [← same, ← ea] at none₂ ok₂ thr₂
        rcases perform_twice h (asked o args).op ((asked o args).args.map (T.eval ρ)) w₁ w₂ ew with ⟨x, y⟩ | ⟨r, u, x, y⟩
        · exact .hang (none₁ x) (none₂ y)
        · have grow : ∀ v, ∀ ts : Tags, c.K.size ≤ (c.K.push ts).size ∧ Agree c.K.size ρ (set ρ c.K.size v) := fun v ts =>
            ⟨by simp, set_agree _ _ _⟩
          cases r with
          | ok v =>
            rcases value with bad | value
            · exfalso
              cases o <;> first | (cases bad; done) | skip
              simp only [asked, perform, fail] at x
              cases x
            · have tag := gives_tag h.lift (asked o args).op (T.tagged ok.fits (asked o args).args) _ _ _ x
              obtain ⟨t₁, run₁, ok₁⟩ := ok₁ v ⟨w₁.records, u⟩ (givesTags (asked o args).op ((asked o args).args.map (T.tags c.K))) rfl x
              obtain ⟨t₂, run₂, ok₂⟩ := ok₂ v ⟨w₂.records, u⟩ (givesTags (asked o args).op ((asked o args).args.map (T.tags c.K))) rfl y
              exact .left run₁ (.right run₂ (ih _ _ _ value _ _ _ _ _
                ⟨fits_push ok.fits tag, facts_later ok.facts (grow v _).1 (grow v (givesTags (asked o args).op ((asked o args).args.map (T.tags c.K)))).2, ok₁, ok₂⟩ rfl))
          | thr v =>
            obtain ⟨t₁, run₁, ok₁⟩ := thr₁ v ⟨w₁.records, u⟩ anyTag rfl x
            obtain ⟨t₂, run₂, ok₂⟩ := thr₂ v ⟨w₂.records, u⟩ anyTag rfl y
            exact .left run₁ (.right run₂ (ih _ _ _ thrown _ _ _ _ _
              ⟨fits_push ok.fits (mem_anyTag _), facts_later ok.facts (grow v _).1 (grow v anyTag).2, ok₁, ok₂⟩ rfl))
      · next v v' e₁ e₂ =>
        simp only [decide_eq_true_eq] at e
        subst e
        have x := C₁.step ρ c.a.state
        have y := C₂.step ρ c.b.state
        rw [(ok.a ρ (.refl _ _)).1, e₁] at x
        rw [(ok.b ρ (.refl _ _)).1, e₂] at y
        exact .end (.ok (v.eval ρ)) (by simp only [Machine.run1, x, Req.map]) (by simp only [Machine.run1, y, Req.map]) ew
      · next v v' e₁ e₂ =>
        simp only [decide_eq_true_eq] at e
        subst e
        have x := C₁.step ρ c.a.state
        have y := C₂.step ρ c.b.state
        rw [(ok.a ρ (.refl _ _)).1, e₁] at x
        rw [(ok.b ρ (.refl _ _)).1, e₂] at y
        exact .end (.thr (v.eval ρ)) (by simp only [Machine.run1, x, Req.map]) (by simp only [Machine.run1, y, Req.map]) ew
      · cases e
    · -- a pair of the table
      next i θ _ =>
      simp only [Bool.and_eq_true] at e
      obtain ⟨⟨h₁, h₂⟩, e⟩ := e
      split at e
      · next t q =>
        have m : t ∈ tab := Array.mem_of_getElem? q
        exact .on 0 0 s₁ w₁ s₂ w₂ .refl .refl (.inl h₁) (.inl h₂) ew ⟨t, m, _, conf_covers (cl t m) e ok⟩
      · cases e
    · cases e

/-- From every pair of states that one of an accepted table stands for, the two end alike, or neither ends. -/
theorem table_ok (C₁ : Carries m₁ v₁ J.map) (C₂ : Carries m₂ v₂ Il.I.map) (h : Host W) {tab : Array Conf} {policy : Policy} {fuel : Nat}
    (ok : Table m₁ m₂ tab policy fuel) {s₁ : J Value} {w₁ : State W} {s₂ : Il.I Value} {w₂ : State W} (q : InTable tab s₁ w₁.records s₂ w₂.records)
    (e : w₁.world = w₂.world) (r : Res Value) (w : W) :
    (∃ n recs, v₁.run h.lift n s₁ w₁ = some (r, ⟨recs, w⟩)) ↔ ∃ n recs, v₂.run h.lift n s₂ w₂ = some (r, ⟨recs, w⟩) :=
  meets_ends (R := InTable tab) (fun s₁ w₁ s₂ w₂ ⟨c, m, ρ, o⟩ e =>
    explore_ok C₁ C₂ h (fun e m => (ok e m).1) fuel false false c (ok c m).2 ρ s₁ w₁ s₂ w₂ o e) q e r w
end

end Js

/-
The checker. It is given a table of pairs of states, over terms, one of the
source's machine and one of the compiled function's, and sees that from each of
them the two do the same until they are at a pair of the table again (`explore`).

Who made the table, and who says what to look at next (`Policy`), does not
matter: `table_ok` holds whatever they are.
-/
import Js.Asked
import Js.Cover
namespace Js

abbrev Js₁ (strict : Bool) : Machine T (J T) := J.machine strict
abbrev Il₂ (f : Il.Func) : Machine T (Il.I T) := Il.machine f

inductive Act where
  | left | right                          -- a step of one side that needs nothing of the world
  | splitLeft | splitRight                -- a condition of one side, both ways
  | both                                  -- an operation both ask for, or the end
  | made                                  -- a function both make
  | plain                                 -- what both have done at once, so that no function that was made runs meanwhile
  | publish (more : List Entry)           -- the functions that were made are out in the world from here on, and these bindings are shared
  | reveal (i : Nat)                      -- whether the binding, of those of which it is not known, has a value, both ways
  | cover (i : Nat) (θ : Array T)         -- a pair of the table
  | stop

/-- What to do next, told whether each side has taken a step -/
abbrev Policy := Bool → Bool → Conf → Act

/-- The pair after both asked for something, and were given what is the new symbol -/
def Conf.on (c : Conf) (ts : Tags) (a : J T) (b : Il.I T) : Conf :=
  let d := c.renewed ts
  { d with a := ⟨a, d.a.store⟩, b := ⟨b, d.b.store⟩ }

/-- The pair with this one the first of those not known -/
def Conf.front (c : Conf) (i : Nat) : Conf := { c with unsure := match c.unsure[i]? with
  | some e => e :: c.unsure.eraseIdx i
  | none => c.unsure }

def explore (spec : Nat → Option Around) (m₁ : Machine T (J T)) (m₂ : Machine T (Il.I T)) (tab : Array Conf) (policy : Policy) :
    Nat → Bool → Bool → Conf → Bool
  | 0, _, _, _ => false
  | n + 1, p₁, p₂, c => match policy p₁ p₂ c with
    | .left => match silent m₁ c.K c.facts c.a with
      | some (K, a) => explore spec m₁ m₂ tab policy n true p₂ { c with K, a }
      | none => false
    | .right => match silent m₂ c.K c.facts c.b with
      | some (K, b) => explore spec m₁ m₂ tab policy n p₁ true { c with K, b }
      | none => false
    | .splitLeft => match m₁.step c.a.state with
      | .test q yes no =>
        explore spec m₁ m₂ tab policy n true p₂ { c with facts := learnt q true :: c.facts, a := { c.a with state := yes } } &&
        explore spec m₁ m₂ tab policy n true p₂ { c with facts := learnt q false :: c.facts, a := { c.a with state := no } }
      | _ => false
    | .splitRight => match m₂.step c.b.state with
      | .test q yes no =>
        explore spec m₁ m₂ tab policy n p₁ true { c with facts := learnt q true :: c.facts, b := { c.b with state := yes } } &&
        explore spec m₁ m₂ tab policy n p₁ true { c with facts := learnt q false :: c.facts, b := { c.b with state := no } }
      | _ => false
    | .both => c.pending = [] && c.synced && match m₁.step c.a.state, m₂.step c.b.state with
      | .op o args s, .op o' args' s' =>
        (asked o args).op = (asked o' args').op && (asked o args).args = (asked o' args').args && (asked o args).op.makes = none &&
        ((asked o args).op.isRaise || explore spec m₁ m₂ tab policy n true true
          (c.on (givesTags (asked o args).op ((asked o args).args.map (T.tags c.K)))
            (m₁.deliver s (answer (asked o args) (.sym c.K.size))) (m₂.deliver s' (answer (asked o' args') (.sym c.K.size))))) &&
        explore spec m₁ m₂ tab policy n true true (c.on anyTag (m₁.raise s (.sym c.K.size)) (m₂.raise s' (.sym c.K.size)))
      | .ret v, .ret v' => v = v'
      | .thr v, .thr v' => v = v'
      | _, _ => false
    | .made => match m₁.step c.a.state, m₂.step c.b.state with
      | .op o [v] s, .op o' [e, m] s' => match o.makes, o'.makes with
        | some i, some j => i = j && explore spec m₁ m₂ tab policy n true true
          { c with K := c.K.push [.obj], pending := c.pending ++ [⟨i, v, e, m⟩]
                   a := ⟨m₁.deliver s (.sym c.K.size), c.a.store⟩, b := ⟨m₂.deliver s' (.sym c.K.size), c.b.store⟩ }
        | _, _ => false
      | _, _ => false
    | .plain => match m₁.step c.a.state, m₂.step c.b.state with
      | .op (.host (.plain x)) args s, .op (.host (.plain x')) args' s' => decide (x = x') && decide (args = args') &&
        explore spec m₁ m₂ tab policy n true true
          { c with K := c.K.push anyTag, a := ⟨m₁.deliver s (.sym c.K.size), c.a.store⟩, b := ⟨m₂.deliver s' (.sym c.K.size), c.b.store⟩ }
      | _, _ => false
    | .publish more => match c.published spec more with
      | some d => explore spec m₁ m₂ tab policy n p₁ p₂ d
      | none => false
    | .reveal i => match (c.front i).revealed with
      | some (d, none) => explore spec m₁ m₂ tab policy n p₁ p₂ d
      | some (d, some d') => explore spec m₁ m₂ tab policy n p₁ p₂ d && explore spec m₁ m₂ tab policy n p₁ p₂ d'
      | none => false
    | .cover i θ => p₁ && p₂ && match tab[i]? with
      | some e => e.covers θ c
      | none => false
    | .stop => false

/-- What is shown of a table that is accepted -/
def Table (spec : Nat → Option Around) (m₁ : Machine T (J T)) (m₂ : Machine T (Il.I T)) (tab : Array Conf) (policy : Policy) (fuel : Nat) : Prop :=
  ∀ e ∈ tab, e.closed = true ∧ explore spec m₁ m₂ tab policy fuel false false e = true

section
variable {W : Type} {spec : Nat → Option Around} {β₀ : List Link} {z₁ z₂ : Array Rec}
  {m₁ : Machine T (J T)} {m₂ : Machine T (Il.I T)} {v₁ : Machine Value (J Value)} {v₂ : Machine Value (Il.I Value)}

/-- The pairs of states that one of the table stands for -/
def InTable (spec : Nat → Option Around) (β₀ : List Link) (z₁ z₂ : Array Rec) (tab : Array Conf) (s₁ : J Value) (w₁ : St W) (s₂ : Il.I Value)
    (w₂ : St W) : Prop := ∃ e ∈ tab, ∃ ρ, ConfOk spec β₀ z₁ z₂ ρ e s₁ w₁ s₂ w₂

theorem facts_later {n m : Nat} {ρ ρ₁ : Valuation} {facts : List Fact} (h : FactsOk n ρ facts) (l : n ≤ m) (a : Agree n ρ ρ₁) : FactsOk m ρ₁ facts :=
  fun ρ' b => h ρ' (a.trans l b)

/-! ## What is held goes on -/

/-- It speaks of the records and the shared bindings only. -/
theorem Held.like {ρ : Valuation} {c d : Conf} {w₁ w₂ : St W} {β : List Link} {u₁ u₂ : St W} {own₁ own₂ : Loc → Prop}
    (h : Held spec β₀ z₁ z₂ ρ c w₁ w₂ β u₁ u₂ own₁ own₂) (a : d.a.store = c.a.store) (b : d.b.store = c.b.store) (s : d.shared = c.shared)
    (u : ∀ e ∈ d.unsure, e ∈ c.unsure) (p : d.pending = c.pending) : Held spec β₀ z₁ z₂ ρ d w₁ w₂ β u₁ u₂ own₁ own₂ where
  good := h.good
  frame := h.frame
  world₁ := by rw [p]; exact h.world₁
  world₂ := by rw [p]; exact h.world₂
  rest := h.rest
  touch₁ := h.touch₁
  touch₂ := h.touch₂
  mine₁ := by rw [a]; exact h.mine₁
  mine₂ := by rw [b]; exact h.mine₂
  late₁ := h.late₁
  late₂ := h.late₂
  old₁ := h.old₁
  old₂ := h.old₂
  shared₁ := by rw [s]; exact h.shared₁
  shared₂ := by rw [s]; exact h.shared₂
  listed := by rw [s]; exact h.listed
  unsure e m := h.unsure e (u e m)

theorem held_left {ρ : Valuation} {c : Conf} {w₁ w₂ w : St W} {β : List Link} {u₁ u₂ : St W} {own₁ own₂ : Loc → Prop} {K : T.Kinds} {a : Side (J T)}
    (h : Held spec β₀ z₁ z₂ ρ c w₁ w₂ β u₁ u₂ own₁ own₂) (e : w.world = w₁.world) (t : Touches (Mine ρ c.a.store) w₁.records w.records)
    (n : ∀ l, Mine ρ a.store l → Mine ρ c.a.store l ∨ w₁.records.size ≤ l.1) : Held spec β₀ z₁ z₂ ρ { c with K, a } w w₂ β u₁ u₂ own₁ own₂ :=
  { h with
    world₁ := by rw [e]; exact h.world₁
    world₂ := h.world₂
    rest := by rw [e]; exact h.rest
    touch₁ := h.touch₁.trans (t.imp h.mine₁)
    mine₁ := fun l m => (n l m).elim (h.mine₁ l) fun x => h.late₁ l (Nat.le_trans h.touch₁.grown.size x)
    mine₂ := h.mine₂, shared₁ := h.shared₁, shared₂ := h.shared₂, listed := h.listed, unsure := h.unsure }

theorem held_right {ρ : Valuation} {c : Conf} {w₁ w₂ w : St W} {β : List Link} {u₁ u₂ : St W} {own₁ own₂ : Loc → Prop} {K : T.Kinds} {b : Side (Il.I T)}
    (h : Held spec β₀ z₁ z₂ ρ c w₁ w₂ β u₁ u₂ own₁ own₂) (e : w.world = w₂.world) (t : Touches (Mine ρ c.b.store) w₂.records w.records)
    (n : ∀ l, Mine ρ b.store l → Mine ρ c.b.store l ∨ w₂.records.size ≤ l.1) : Held spec β₀ z₁ z₂ ρ { c with K, b } w₁ w β u₁ u₂ own₁ own₂ :=
  { h with
    world₂ := by rw [e]; exact h.world₂
    world₁ := h.world₁
    rest := by rw [e]; exact h.rest
    touch₂ := h.touch₂.trans (t.imp h.mine₂)
    mine₂ := fun l m => (n l m).elim (h.mine₂ l) fun x => h.late₂ l (Nat.le_trans h.touch₂.grown.size x)
    mine₁ := h.mine₁, shared₁ := h.shared₁, shared₂ := h.shared₂, listed := h.listed, unsure := h.unsure }

theorem IdsOk.later {c d : Conf} (i : IdsOk c) (l : c.K.size ≤ d.K.size) (a : Below d.K.size d.a.store) (b : Below d.K.size d.b.store)
    (s : d.shared = c.shared) (u : ∀ e ∈ d.unsure, e ∈ c.unsure) : IdsOk d := by
  have low : ∀ {e : Entry}, e.Low c.K.size → e.Low d.K.size := fun h => ⟨Nat.lt_of_lt_of_le h.1 l, fun q eq => Nat.lt_of_lt_of_le (h.2 q eq) l⟩
  exact ⟨a, b, fun e m => low (i.shared e (s ▸ m)), fun e m => low (i.unsure e (u e m))⟩

/-! ## The steps -/

/-- A condition of a side is what it is, and the way taken is learnt. -/
theorem test_ok {S S' : Type} {mt : Machine T S} {mv : Machine Value S'} {map : (T → Value) → S → S'} (C : Carries mt mv map)
    {K : T.Kinds} {facts : List Fact} {side : Side S} {ρ : Valuation} {s : S'} {w : St W} {q : Cond T} {yes no : S}
    (hf : FactsOk K.size ρ facts) (ok : SideOk map K.size ρ side s w.records) (e : mt.step side.state = .test q yes no) :
    ∃ (b : Bool) (s' : S'), (∀ h : Host (St W), mv.run1 h s w = .on s' w) ∧ FactsOk K.size ρ (learnt q b :: facts) ∧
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
  refine ⟨(q.map (T.eval ρ)).holds, map (T.eval ρ) (if (q.map (T.eval ρ)).holds then yes else no), fun h => ?_, ?_, ?_⟩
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

/-- What a side asks for, on values -/
theorem op_ok {S S' : Type} {mt : Machine T S} {mv : Machine Value S'} {map : (T → Value) → S → S'} (C : Carries mt mv map)
    {n : Nat} {side : Side S} {ρ : Valuation} {s : S'} {recs : Array Rec} {o : Op} {args : List T} {s₁ : S}
    (ok : SideOk map n ρ side s recs) (e : mt.step side.state = .op o args s₁) :
    mv.step s = .op o (args.map (T.eval ρ)) (map (T.eval ρ) s₁) ∧
      ∀ ρ', Agree n ρ ρ' → args.map (T.eval ρ') = args.map (T.eval ρ) ∧ map (T.eval ρ') s₁ = map (T.eval ρ) s₁ := by
  have at_ : ∀ ρ', Agree n ρ ρ' → mv.step s = .op o (args.map (T.eval ρ')) (map (T.eval ρ') s₁) := by
    intro ρ' a
    have := C.step ρ' side.state
    rw [(ok ρ' a).1, e] at this
    exact this
  refine ⟨at_ ρ (.refl _ _), fun ρ' a => ?_⟩
  have := (at_ ρ' a).symm.trans (at_ ρ (.refl _ _))
  simp only [Req.op.injEq] at this
  exact this.2

/-- What a side is given, on terms and on values -/
theorem given_ok {S S' : Type} {mt : Machine T S} {mv : Machine Value S'} {map : (T → Value) → S → S'} (C : Carries mt mv map)
    {n : Nat} {ρ ρ' : Valuation} {o : Op} {args : List T} {s₁ : S} {t : S'} (same : args.map (T.eval ρ') = args.map (T.eval ρ) ∧ map (T.eval ρ') s₁ = t)
    {v : Value} (ev : ρ' n = v) :
    (May (asked o args).op ((asked o args).args.map (T.eval ρ)) (.ok v) →
      map (T.eval ρ') (mt.deliver s₁ (answer (asked o args) (.sym n))) = after_ mv t ((Res.ok v).through (asked o args).given)) ∧
    map (T.eval ρ') (mt.raise s₁ (.sym n)) = after_ mv t ((Res.thr v).through (asked o args).given) := by
  refine ⟨fun may => ?_, by simp only [C.raise, same.2, T.eval, ev, Res.through, after_]⟩
  have : May (asked o args).op ((asked o args).args.map (T.eval ρ')) (.ok ((T.sym n).eval ρ')) := by
    rw [asked_same same.1]; simp only [T.eval, ev]; exact may
  simp only [C.deliver, same.2, answer_ok (asked_negates o args) this, T.eval, ev, Res.through, after_]

theorem on_ok (hz : ∀ k ∈ β₀, k.left.1 < z₁.size) {ρ : Valuation} {c : Conf} {s₁ : J Value} {w₁ : St W} {s₂ : Il.I Value} {w₂ : St W}
    (ok : ConfOk spec β₀ z₁ z₂ ρ c s₁ w₁ s₂ w₂) (np : c.pending = []) (s : c.synced = true) :
    ∃ β, Good spec β w₁ w₂ ∧ Frame' β₀ z₁ z₂ β w₁.records w₂.records ∧
      ∀ (ts : Tags) (v : Value) (β' : List Link) (x₁ x₂ : St W) (a : J T) (b : Il.I T) (t₁ : J Value) (t₂ : Il.I Value), v.tag ∈ ts → Good spec β' x₁ x₂ →
        Frame' β w₁.records w₂.records β' x₁.records x₂.records →
        (∀ ρ', Agree c.K.size ρ ρ' → ρ' c.K.size = v → a.map (T.eval ρ') = t₁ ∧ b.map (T.eval ρ') = t₂) →
        ∃ ρ₁, ConfOk spec β₀ z₁ z₂ ρ₁ (c.on ts a b) t₁ x₁ t₂ x₂ := by
  obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
  have h := held ρ (.refl _ _)
  obtain ⟨g, f⟩ := synced_ok hz h np (ok.a ρ (.refl _ _)).2 (ok.b ρ (.refl _ _)).2 s
  refine ⟨β, g, f, fun ts v β' x₁ x₂ a b t₁ t₂ tag g' f' states => ?_⟩
  obtain ⟨sa, sb, ids, β'', u₁', u₂', o₁, o₂, held'⟩ := renewed_ok hz held ok.ids (fun ρ' x => (ok.a ρ' x).2) (fun ρ' x => (ok.b ρ' x).2) np s g' f' v ts
  have ag := after_agree c ρ v x₁.records
  have grow : c.K.size + 1 ≤ (c.renewed ts).K.size := by rw [renewed_size]; omega
  have st := fun ρ' (x : Agree (c.renewed ts).K.size (after c ρ v x₁.records) ρ') =>
    states ρ' (ag.trans (by omega) x) (by rw [x _ (by omega), after_value])
  exact ⟨after c ρ v x₁.records, after_fits ok.fits tag _, facts_later ok.facts (by show _ ≤ (c.renewed ts).K.size; omega) ag, fun ρ' x => ⟨(st ρ' x).1, sa ρ' x⟩,
    fun ρ' x => ⟨(st ρ' x).2, sb ρ' x⟩, ⟨ids.a, ids.b, ids.shared, ids.unsure⟩, β'', u₁', u₂', o₁, o₂, fun ρ' x => (held' ρ' x).like rfl rfl rfl (fun _ m => m) rfl⟩

theorem front_ok {ρ : Valuation} {c : Conf} {s₁ : J Value} {w₁ : St W} {s₂ : Il.I Value} {w₂ : St W}
    (ok : ConfOk spec β₀ z₁ z₂ ρ c s₁ w₁ s₂ w₂) (i : Nat) : ConfOk spec β₀ z₁ z₂ ρ (c.front i) s₁ w₁ s₂ w₂ := by
  have sub : ∀ e ∈ (c.front i).unsure, e ∈ c.unsure := by
    intro e m
    simp only [Conf.front] at m
    split at m
    · next q => exact (List.mem_cons.1 m).elim (fun x => x ▸ List.mem_of_getElem? q) List.mem_of_mem_eraseIdx
    · exact m
  obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
  exact ⟨ok.fits, ok.facts, ok.a, ok.b, ok.ids.later (Nat.le_refl _) ok.ids.a ok.ids.b rfl sub, β, u₁, u₂, own₁, own₂,
    fun ρ' x => (held ρ' x).like rfl rfl rfl sub rfl⟩

/-- The binding has a value, or it has none, which cannot be if there is no such pair. -/
theorem revealed_ok {ρ : Valuation} {c d : Conf} {d' : Option Conf} {s₁ : J Value} {w₁ : St W} {s₂ : Il.I Value} {w₂ : St W}
    (ok : ConfOk spec β₀ z₁ z₂ ρ c s₁ w₁ s₂ w₂) (e : c.revealed = some (d, d')) :
    (∃ ρ₁, ConfOk spec β₀ z₁ z₂ ρ₁ d s₁ w₁ s₂ w₂) ∨ ∃ x, d' = some x ∧ ∃ ρ₁, ConfOk spec β₀ z₁ z₂ ρ₁ x s₁ w₁ s₂ w₂ := by
  unfold Conf.revealed at e
  split at e
  · cases e
  · next en rest un =>
    split at e
    · next h =>
      simp only [Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq] at h
      obtain ⟨⟨⟨outer, ta⟩, tb⟩, others⟩ := h
      have tb' : ∀ q, en.right = some q → canTell c.b.store (c.others en) q = true := fun q eq => by rw [eq] at tb; exact tb
      simp only [Option.some.injEq, Prod.mk.injEq] at e
      obtain ⟨rfl, rfl⟩ := e
      obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
      have h₀ := held ρ (.refl _ _)
      obtain ⟨k, mk, ik, _⟩ := h₀.unsure en (by rw [un]; exact List.mem_cons_self ..)
      obtain ⟨u, eu, _, _, iu, nu⟩ := h₀.good.holds k (h₀.frame.sub k mk)
      -- it is this binding and no other
      have only : ∀ k' ∈ β₀, en.Is ρ k' → k' = k := fun k' mk' ik' =>
        h₀.good.apart k' (h₀.frame.sub k' mk') k (h₀.frame.sub k mk) (.inl (Prod.ext (by
          have := ik'.1; rw [ik.1] at this; injection this with this; exact this.symm) (ik'.2.1.symm.trans ik.2.1)))
      cases ev : u.value with
      | none =>
        right
        have : en.flags.init = false := by
          cases x : en.flags.init
          · rfl
          · have := iu (by rw [← ik.2.2.1]; exact x); rw [ev] at this; cases this
        rw [this]
        refine ⟨_, rfl, ρ, ?_⟩
        obtain ⟨sa, sb, ids, hd⟩ := told_ok held ok.ids (fun ρ' x => (ok.a ρ' x).2) (fun ρ' x => (ok.b ρ' x).2) un outer ta tb' others
          (K := c.K) (Nat.le_refl _) (.refl _ _) (v := none) (fun k' mk' ik' u' eu' ρ' _ => by
            rw [only k' mk' ik', eu] at eu'; cases eu'; rw [ev]; rfl)
        exact ⟨ok.fits, ok.facts, fun ρ' x => ⟨(ok.a ρ' x).1, sa ρ' x⟩, fun ρ' x => ⟨(ok.b ρ' x).1, sb ρ' x⟩, ids, hd⟩
      | some v =>
        left
        have ag := set_agree ρ c.K.size v
        have grow : c.K.size ≤ (c.K.push anyTag).size := by simp
        refine ⟨set ρ c.K.size v, ?_⟩
        obtain ⟨sa, sb, ids, hd⟩ := told_ok held ok.ids (fun ρ' x => (ok.a ρ' x).2) (fun ρ' x => (ok.b ρ' x).2) un outer ta tb' others
          grow ag (v := some (match en.flags.number with
            | some n => .val (.num n)
            | none => .sym c.K.size)) (fun k' mk' ik' u' eu' ρ' x => by
            rw [only k' mk' ik', eu] at eu'; cases eu'; rw [ev]
            simp only [Option.map_some, Option.some.injEq]
            split
            · next n en' => exact nu n (by rw [← ik.2.2.1]; exact en') v ev
            · simp only [T.eval]; rw [x _ (by simp), set_same])
        exact ⟨fits_push ok.fits (mem_anyTag _), facts_later ok.facts grow ag, fun ρ' x => ⟨(ok.a ρ' (ag.trans grow x)).1, sa ρ' x⟩,
          fun ρ' x => ⟨(ok.b ρ' (ag.trans grow x)).1, sb ρ' x⟩, ids, hd⟩
    · cases e

theorem explore_ok (hz : ∀ k ∈ β₀, k.left.1 < z₁.size) (some_host : Host (St W)) (C₁ : Carries m₁ v₁ J.map) (C₂ : Carries m₂ v₂ Il.I.map)
    {tab : Array Conf} {policy : Policy} (cl : ∀ e ∈ tab, e.closed = true) :
    ∀ (n : Nat) (p₁ p₂ : Bool) (c : Conf), explore spec m₁ m₂ tab policy n p₁ p₂ c = true →
      ∀ ρ s₁ (w₁ : St W) s₂ (w₂ : St W), ConfOk spec β₀ z₁ z₂ ρ c s₁ w₁ s₂ w₂ →
        Game (shares W spec) v₁ v₂ (InTable spec β₀ z₁ z₂ tab) (fun x₁ x₂ => ∃ β, Good spec β x₁ x₂ ∧ Frame' β₀ z₁ z₂ β x₁.records x₂.records)
          p₁ p₂ s₁ w₁ s₂ w₂ := by
  intro n
  induction n with
  | zero => intro p₁ p₂ c e; cases e
  | succ n ih =>
    intro p₁ p₂ c e ρ s₁ w₁ s₂ w₂ ok
    unfold explore at e
    split at e
    · -- a silent step of the source
      split at e
      · next K a q =>
        obtain ⟨grows, ρ₁, s', w', ag, fits, run, eww, ok', more⟩ := silent_ok C₁ some_host ok.fits ok.facts ok.a q
        obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
        refine .left run (ih _ _ _ e ρ₁ s' w' s₂ w₂ ⟨fits, facts_later ok.facts grows ag, ok', ok.b.later grows ag,
          ok.ids.later grows ((silent_kinds q).2 ok.ids.a) (fun r m => Nat.lt_of_lt_of_le (ok.ids.b r m) grows) rfl fun _ m => m,
          β, u₁, u₂, own₁, own₂, fun ρ' x => ?_⟩)
        exact held_left (held ρ' (ag.trans grows x)) eww (more ρ' x).1 (more ρ' x).2
      · cases e
    · -- a silent step of the compiled function
      split at e
      · next K b q =>
        obtain ⟨grows, ρ₁, s', w', ag, fits, run, eww, ok', more⟩ := silent_ok C₂ some_host ok.fits ok.facts ok.b q
        obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
        refine .right run (ih _ _ _ e ρ₁ s₁ w₁ s' w' ⟨fits, facts_later ok.facts grows ag, ok.a.later grows ag, ok',
          ok.ids.later grows (fun r m => Nat.lt_of_lt_of_le (ok.ids.a r m) grows) ((silent_kinds q).2 ok.ids.b) rfl fun _ m => m,
          β, u₁, u₂, own₁, own₂, fun ρ' x => ?_⟩)
        exact held_right (held ρ' (ag.trans grows x)) eww (more ρ' x).1 (more ρ' x).2
      · cases e
    · split at e
      · next q yes no st =>
        rw [Bool.and_eq_true] at e
        obtain ⟨b, s', run, hf, ok'⟩ := test_ok C₁ ok.facts ok.a st
        have go : ∀ side : Side (J T), side.store = c.a.store → SideOk J.map c.K.size ρ side s' w₁.records → ∀ f, FactsOk c.K.size ρ f →
            ConfOk spec β₀ z₁ z₂ ρ { c with facts := f, a := side } s' w₁ s₂ w₂ := by
          intro side es so f hf
          obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
          exact ⟨ok.fits, hf, so, ok.b, ok.ids.later (Nat.le_refl _) (by show Below _ side.store; rw [es]; exact ok.ids.a) ok.ids.b rfl fun _ m => m,
            β, u₁, u₂, own₁, own₂, fun ρ' x => (held ρ' x).like es rfl rfl (fun _ m => m) rfl⟩
        cases b
        · exact .left run (ih _ _ _ e.2 ρ s' w₁ s₂ w₂ (go { c.a with state := no } rfl ok' _ hf))
        · exact .left run (ih _ _ _ e.1 ρ s' w₁ s₂ w₂ (go { c.a with state := yes } rfl ok' _ hf))
      · cases e
    · split at e
      · next q yes no st =>
        rw [Bool.and_eq_true] at e
        obtain ⟨b, s', run, hf, ok'⟩ := test_ok C₂ ok.facts ok.b st
        have go : ∀ side : Side (Il.I T), side.store = c.b.store → SideOk Il.I.map c.K.size ρ side s' w₂.records → ∀ f, FactsOk c.K.size ρ f →
            ConfOk spec β₀ z₁ z₂ ρ { c with facts := f, b := side } s₁ w₁ s' w₂ := by
          intro side es so f hf
          obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
          exact ⟨ok.fits, hf, ok.a, so, ok.ids.later (Nat.le_refl _) ok.ids.a (by show Below _ side.store; rw [es]; exact ok.ids.b) rfl fun _ m => m,
            β, u₁, u₂, own₁, own₂, fun ρ' x => (held ρ' x).like rfl es rfl (fun _ m => m) rfl⟩
        cases b
        · exact .right run (ih _ _ _ e.2 ρ s₁ w₁ s' w₂ (go { c.b with state := no } rfl ok' _ hf))
        · exact .right run (ih _ _ _ e.1 ρ s₁ w₁ s' w₂ (go { c.b with state := yes } rfl ok' _ hf))
      · cases e
    · -- what both ask for
      rw [Bool.and_eq_true, Bool.and_eq_true, decide_eq_true_eq] at e
      obtain ⟨⟨np, syn⟩, e⟩ := e
      obtain ⟨β, g, f, on⟩ := on_ok hz ok np syn
      split at e
      · next o args s o' args' s' e₁ e₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true] at e
        obtain ⟨⟨⟨⟨same, ea⟩, none_⟩, value⟩, thrown⟩ := e
        obtain ⟨st₁, sm₁⟩ := op_ok C₁ ok.a e₁
        obtain ⟨st₂, sm₂⟩ := op_ok C₂ ok.b e₂
        refine .ask β (asked o args).op ((asked o args).args.map (T.eval ρ)) (asked o args).given (asked o' args').given g st₁ st₂ (fun x e => ?_)
          (asked_ok o args ρ) (by rw [same, ea]; exact asked_ok o' args' ρ) fun r β' x₁ x₂ may g' f' => ?_
        · rw [e] at none_; cases none_
        cases r with
        | ok v =>
          rcases value with bad | value
          · exfalso
            generalize (asked o args).op = q at bad may
            cases q <;> first | (cases bad; done) | exact may_raise may
          · have tag : v.tag ∈ givesTags (asked o args).op ((asked o args).args.map (T.tags c.K)) := by
              obtain ⟨_, h, _, _, x⟩ := may
              exact gives_tag h (asked o args).op (T.tagged ok.fits (asked o args).args) _ _ _ x
            obtain ⟨ρ₁, ok₁⟩ := on _ v β' x₁ x₂ _ _ _ _ tag g' f' fun ρ' x ev =>
              ⟨(given_ok C₁ (sm₁ ρ' x) ev).1 may, (given_ok C₂ (sm₂ ρ' x) ev).1 (by rw [← same, ← ea]; exact may)⟩
            exact ih _ _ _ value ρ₁ _ _ _ _ ok₁
        | thr v =>
          obtain ⟨ρ₁, ok₁⟩ := on anyTag v β' x₁ x₂ _ _ _ _ (mem_anyTag _) g' f' fun ρ' x ev =>
            ⟨(given_ok (o := o) C₁ (sm₁ ρ' x) ev).2, (given_ok (o := o') C₂ (sm₂ ρ' x) ev).2⟩
          exact ih _ _ _ thrown ρ₁ _ _ _ _ ok₁
      · next v v' e₁ e₂ =>
        simp only [decide_eq_true_eq] at e
        subst e
        have x := C₁.step ρ c.a.state
        have y := C₂.step ρ c.b.state
        rw [(ok.a ρ (.refl _ _)).1, e₁] at x
        rw [(ok.b ρ (.refl _ _)).1, e₂] at y
        exact .stop (.ok (v.eval ρ)) (fun h => by simp only [Machine.run1, x, Req.map]) (fun h => by simp only [Machine.run1, y, Req.map]) ⟨β, g, f⟩
      · next v v' e₁ e₂ =>
        simp only [decide_eq_true_eq] at e
        subst e
        have x := C₁.step ρ c.a.state
        have y := C₂.step ρ c.b.state
        rw [(ok.a ρ (.refl _ _)).1, e₁] at x
        rw [(ok.b ρ (.refl _ _)).1, e₂] at y
        exact .stop (.thr (v.eval ρ)) (fun h => by simp only [Machine.run1, x, Req.map]) (fun h => by simp only [Machine.run1, y, Req.map]) ⟨β, g, f⟩
      · cases e
    · -- a function both make
      split at e
      · next o v s o' ev m s' e₁ e₂ =>
        split at e
        · next i j mi mj =>
          rw [Bool.and_eq_true, decide_eq_true_eq] at e
          obtain ⟨rfl, e⟩ := e
          obtain rfl := Op.makes_ok mi
          obtain rfl := Op.makes_ok mj
          obtain ⟨st₁, sm₁⟩ := op_ok C₁ ok.a e₁
          obtain ⟨st₂, sm₂⟩ := op_ok C₂ ok.b e₂
          obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
          have h₀ := held ρ (.refl _ _)
          refine .made ⟨h₀.rest, by rw [h₀.world₁, h₀.world₂]; simp [h₀.good.size]⟩ st₁ st₂ fun x w => ?_
          have ag := set_agree ρ c.K.size (.obj x true)
          have grow : c.K.size ≤ (c.K.push [.obj]).size := by simp
          have new : ∀ ρ', Agree (c.K.push [.obj]).size (set ρ c.K.size (.obj x true)) ρ' → ρ' c.K.size = .obj x true := fun ρ' a => by
            rw [a _ (by simp), set_same]
          refine ih _ _ _ e (set ρ c.K.size (.obj x true)) _ _ _ _ ⟨fits_push ok.fits (by simp [Value.tag]), facts_later ok.facts grow ag,
            fun ρ' a => ⟨?_, (ok.a ρ' (ag.trans grow a)).2⟩, fun ρ' a => ⟨?_, (ok.b ρ' (ag.trans grow a)).2⟩,
            ok.ids.later grow (fun r m => Nat.lt_of_lt_of_le (ok.ids.a r m) grow) (fun r m => Nat.lt_of_lt_of_le (ok.ids.b r m) grow) rfl fun _ m => m,
            β, u₁, u₂, own₁, own₂, fun ρ' a => ?_⟩
          · simp only [C₁.deliver, T.eval, new ρ' a, (sm₁ ρ' (ag.trans grow a)).2]
          · simp only [C₂.deliver, T.eval, new ρ' a, (sm₂ ρ' (ag.trans grow a)).2]
          · have h := held ρ' (ag.trans grow a)
            have q₁ := (sm₁ ρ' (ag.trans grow a)).1
            have q₂ := (sm₂ ρ' (ag.trans grow a)).1
            simp only [List.map_cons, List.map_nil, List.cons.injEq, and_true] at q₁ q₂
            exact { h with
              world₁ := by simp [h.world₁, Pending.left, q₁]
              world₂ := by simp [h.world₂, Pending.right, q₂.1, q₂.2]
              rest := rfl, touch₁ := h.touch₁, touch₂ := h.touch₂, mine₁ := h.mine₁, mine₂ := h.mine₂, shared₁ := h.shared₁, shared₂ := h.shared₂
              listed := h.listed, unsure := h.unsure }
        · cases e
      · cases e
    · -- what both have done at once
      split at e
      · next x args s x' args' s' e₁ e₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq] at e
        obtain ⟨⟨rfl, rfl⟩, e⟩ := e
        obtain ⟨st₁, sm₁⟩ := op_ok C₁ ok.a e₁
        obtain ⟨st₂, sm₂⟩ := op_ok C₂ ok.b e₂
        obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
        refine .plain (held ρ (.refl _ _)).rest st₁ st₂ fun v w => ?_
        have ag := set_agree ρ c.K.size v
        have grow : c.K.size ≤ (c.K.push anyTag).size := by simp
        have new : ∀ ρ', Agree (c.K.push anyTag).size (set ρ c.K.size v) ρ' → ρ' c.K.size = v := fun ρ' a => by
          rw [a _ (by simp), set_same]
        refine ih _ _ _ e (set ρ c.K.size v) _ _ _ _ ⟨fits_push ok.fits (mem_anyTag _), facts_later ok.facts grow ag,
          fun ρ' a => ⟨?_, (ok.a ρ' (ag.trans grow a)).2⟩, fun ρ' a => ⟨?_, (ok.b ρ' (ag.trans grow a)).2⟩,
          ok.ids.later grow (fun r m => Nat.lt_of_lt_of_le (ok.ids.a r m) grow) (fun r m => Nat.lt_of_lt_of_le (ok.ids.b r m) grow) rfl fun _ m => m,
          β, u₁, u₂, own₁, own₂, fun ρ' a => ?_⟩
        · simp only [C₁.deliver, T.eval, new ρ' a, (sm₁ ρ' (ag.trans grow a)).2]
        · simp only [C₂.deliver, T.eval, new ρ' a, (sm₂ ρ' (ag.trans grow a)).2]
        · have h := held ρ' (ag.trans grow a)
          exact { h with
            world₁ := h.world₁, world₂ := h.world₂, rest := rfl, touch₁ := h.touch₁, touch₂ := h.touch₂, mine₁ := h.mine₁, mine₂ := h.mine₂
            shared₁ := h.shared₁, shared₂ := h.shared₂, listed := h.listed, unsure := h.unsure }
      · cases e
    · -- what was made is out in the world
      split at e
      · next d pd =>
        obtain ⟨β, u₁, u₂, own₁, own₂, held⟩ := ok.held
        obtain ⟨⟨dK, df, da, db⟩, ids, hd⟩ := published_ok hz (held ρ (.refl _ _)) ok.ids (fun ρ' x => (ok.a ρ' x).2) (ok.b ρ (.refl _ _)).2 pd
        exact ih _ _ _ e ρ _ _ _ _ ⟨by rw [dK]; exact ok.fits, by rw [dK, df]; exact ok.facts, by rw [dK, da]; exact ok.a, by rw [dK, db]; exact ok.b, ids, hd⟩
      · cases e
    · -- whether a binding has a value
      next i _ =>
      split at e
      · next d q =>
        rcases revealed_ok (front_ok ok i) q with ⟨ρ₁, o⟩ | ⟨_, x, _⟩
        · exact ih _ _ _ e ρ₁ _ _ _ _ o
        · cases x
      · next d d' q =>
        rw [Bool.and_eq_true] at e
        rcases revealed_ok (front_ok ok i) q with ⟨ρ₁, o⟩ | ⟨_, x, ρ₁, o⟩
        · exact ih _ _ _ e.1 ρ₁ _ _ _ _ o
        · cases x; exact ih _ _ _ e.2 ρ₁ _ _ _ _ o
      · cases e
    · -- a pair of the table
      next i θ _ =>
      simp only [Bool.and_eq_true] at e
      obtain ⟨⟨h₁, h₂⟩, e⟩ := e
      split at e
      · next t q =>
        have m : t ∈ tab := Array.mem_of_getElem? q
        exact .again h₁ h₂ ⟨t, m, _, conf_covers hz (cl t m) e ok⟩
      · cases e
    · cases e

/-- From every pair of states that one of an accepted table stands for, there is a game. -/
theorem table_ok (hz : ∀ k ∈ β₀, k.left.1 < z₁.size) (some_host : Host (St W)) (C₁ : Carries m₁ v₁ J.map) (C₂ : Carries m₂ v₂ Il.I.map)
    {tab : Array Conf} {policy : Policy} {fuel : Nat} (ok : Table spec m₁ m₂ tab policy fuel) (s₁ : J Value) (w₁ : St W) (s₂ : Il.I Value) (w₂ : St W)
    (q : InTable spec β₀ z₁ z₂ tab s₁ w₁ s₂ w₂) :
    Game (shares W spec) v₁ v₂ (InTable spec β₀ z₁ z₂ tab) (fun x₁ x₂ => ∃ β, Good spec β x₁ x₂ ∧ Frame' β₀ z₁ z₂ β x₁.records x₂.records)
      false false s₁ w₁ s₂ w₂ := by
  obtain ⟨c, m, ρ, o⟩ := q
  exact explore_ok hz some_host C₁ C₂ (fun e m => (ok e m).1) fuel false false c (ok c m).2 ρ s₁ w₁ s₂ w₂ o
end

end Js

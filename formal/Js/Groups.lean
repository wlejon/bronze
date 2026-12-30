/-
The instructions that the two readings of a function have otherwise: the record
of the functions it keeps, a function that is made and kept, or only kept, the
module's record, and a call by a name.
-/
import Js.Follow
namespace Js.Erase
open Il

section
variable {W : Type} {P : Platform W} {lay : Nat → Option Layout} {U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true}

/-! ## What the checks say of the registers -/

section
variable {x : Known} {g₀ : Nat} {l : Layout} {made : Bool} {known : List Nat} {vals vals' : Array Value} {exc exc' : Value}

theorem inScope_eq {g : Nat} {k : Layout} (h : lay g = some k) : inScope lay g = k.hasScope := by simp [inScope, h]

theorem not_given (t : Sound l) {d : Nat} (f : l.free d = true) (h : l.own.isSome = true ∨ l.needs ≠ []) : d ≠ l.given := by
  obtain ⟨_, a, b, _⟩ := free_ok f
  intro e
  subst e
  rcases h with h | h
  · obtain ⟨o, h⟩ := Option.isSome_iff_exists.1 h
    rw [stable_given h] at b; cases b
  · exact h (t.top (top_of_shown a)).2

/-- What a function that is made in the scope `v`, `u` out from what is in `e`, needs is there. -/
theorem fits_ok (R : Regs lay x g₀ l made known vals vals' exc exc') (hl : lay g₀ = some l) (hm : made = true) {g e u : Nat} {k : Layout} (hk : lay g = some k)
    (h : fits lay l known g e u = true) {v : Value} (hv : (∀ q ∈ k.needs, inScope lay q.fn = false) ∨ Walk x.par u (val vals e) v) :
    k.top = false ∧ Fits lay x k v (val vals (l.own.getD l.given)) ∧
      ∃ M, Walk x.par k.level (val vals (l.own.getD l.given)) M ∧ x.names.ren.same M (val vals' l.given) := by
  have out : ∀ q ∈ k.needs, inScope lay q.fn = true → ∀ {n b w}, l.upTo known e b n = true → ∀ {m}, Walk x.par m (val vals b) w → n + m = q.up + u → Walk x.par q.up v w := by
    intro q hq hs n b w hu m hw e
    rcases hv with hv | hv
    · rw [hv q hq] at hs; cases hs
    · have := (R.upTo hu).trans hw
      rw [e, Nat.add_comm] at this
      exact hv.rest this
  have further : ∀ q ∈ k.needs, ∀ o, (l.needs.any fun p => decide (p.fn = q.fn) && decide (p.out = o) && decide (p.slot = q.slot) && decide (p.home = q.home) &&
      (!inScope lay q.fn || (decide (p.up ≤ q.up + u) && l.upTo known e l.env (q.up + u - p.up)))) = true →
      ∃ ω m E k' h, Walk x.par o (val vals l.given) (.record ω) ∧ x.home ω = some (m, E) ∧ lay m = some k' ∧ k'.homes[q.slot]? = some h ∧ h.fn = q.fn ∧ h.up = q.home ∧
        (inScope lay q.fn = true → Walk x.par q.up v (E q.slot)) := by
    intro q hq o ho
    obtain ⟨p, hp, c⟩ := List.any_eq_true.1 ho
    simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true, Bool.not_eq_true'] at c
    obtain ⟨⟨⟨⟨c₁, c₂⟩, c₃⟩, c₄⟩, c₅⟩ := c
    obtain ⟨ω, m, E, k', h, w, o', e', s, n, z, y⟩ := R.fits p hp
    rw [c₁] at n y; rw [c₂] at w; rw [c₃] at s y; rw [c₄] at z
    refine ⟨ω, m, E, k', h, w, o', e', s, n, z, fun hs => ?_⟩
    rcases c₅ with c₅ | ⟨c₅, c₆⟩
    · rw [hs] at c₅; cases c₅
    · exact out q hq hs c₆ (y hs) (by omega)
  simp only [fits, hk, Bool.and_eq_true, Bool.not_eq_true', decide_eq_true_eq, List.all_eq_true] at h
  obtain ⟨⟨top, lev⟩, al⟩ := h
  obtain ⟨M, wM, sM⟩ := R.around
  cases ho : l.own with
  | none =>
    simp only [ho, Option.isSome_none, Option.isNone_none, Bool.false_eq_true, ite_false, ite_true, Nat.add_zero] at al lev
    exact ⟨top, fun q hq => further q hq _ (al q hq), M, by rw [lev]; exact wM, sM⟩
  | some o =>
    simp only [ho, Option.isSome_some, Option.isNone_some, Bool.false_eq_true, ite_false, ite_true] at al lev
    obtain ⟨ω, E, e₁, e₂, e₃, e₄⟩ := R.own hm o ho
    refine ⟨top, fun q hq => ?_, M, ?_, sM⟩
    · have c := al q hq
      simp only [Option.getD_some, e₁]
      split at c
      · next z =>
        split at c
        · next h hh =>
          simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true, Bool.not_eq_true'] at c
          refine ⟨ω, g₀, E, l, h, by rw [z]; rfl, e₃, hl, hh, c.1.1, c.1.2, fun hs => ?_⟩
          rcases c.2 with c | c
          · rw [hs] at c; cases c
          · rw [e₄ _ _ hh]; exact out q hq hs c (m := 0) rfl (by omega)
        · cases c
      · next z =>
        obtain ⟨ω', m, E', k', h, w, r⟩ := further q hq _ c
        obtain ⟨n, hn⟩ : ∃ n, q.out = n + 1 := ⟨q.out - 1, by omega⟩
        rw [hn] at w ⊢
        exact ⟨ω', m, E', k', h, ⟨_, e₂, w⟩, r⟩
    · simp only [Option.getD_some, e₁, lev]
      exact ⟨_, e₂, wM⟩

/-- Where a call finds the function: the record it is kept in, and that the scope the second gives it is the one it was made in -/
theorem finds_ok (R : Regs lay x g₀ l made known vals vals' exc exc') (hl : lay g₀ = some l) {g at_ out slot e u : Nat} {k : Layout} (hk : lay g = some k)
    (h : finds lay l made known g at_ out slot e u = true) :
    k.top = false ∧ (l.own.isSome = true ∨ l.needs ≠ []) ∧ ∃ ω m E lm h M, Walk x.par out (val vals at_) (.record ω) ∧ x.home ω = some (m, E) ∧ lay m = some lm ∧
      lm.homes[slot]? = some h ∧ h.fn = g ∧ Walk x.par k.level (.record ω) M ∧ x.names.ren.same M (val vals' l.given) ∧
      (k.hasScope = true → ∀ w, Walk x.par h.up (E slot) w → Walk x.par u (val vals e) w) := by
  obtain ⟨M, wM, sM⟩ := R.around
  simp only [finds, hk, Bool.and_eq_true, Bool.not_eq_true'] at h
  obtain ⟨top, h⟩ := h
  refine ⟨top, ?_⟩
  split at h
  · next ho =>
    simp only [Bool.and_eq_true, decide_eq_true_eq] at h
    obtain ⟨⟨⟨hm, z⟩, lev⟩, h⟩ := h
    obtain ⟨ω, E, e₁, e₂, e₃, e₄⟩ := R.own hm at_ ho
    refine ⟨.inl (by rw [ho]; rfl), ?_⟩
    split at h
    · next h' hh =>
      simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true, Bool.not_eq_true'] at h
      refine ⟨ω, g₀, E, l, h', M, by rw [z]; exact e₁, e₃, hl, hh, h.1, by rw [lev]; exact ⟨_, e₂, wM⟩, sM, fun hs w hw => ?_⟩
      rcases h.2 with c | ⟨c, d⟩
      · rw [hs] at c; cases c
      · rw [e₄ _ _ hh] at hw
        have := (R.upTo d).trans hw
        rwa [Nat.sub_add_cancel c] at this
    · cases h
  · simp only [Bool.and_eq_true, decide_eq_true_eq] at h
    obtain ⟨rfl, h⟩ := h
    obtain ⟨p, hp, c⟩ := List.any_eq_true.1 h
    simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true, Bool.not_eq_true'] at c
    obtain ⟨⟨⟨⟨c₁, c₂⟩, c₃⟩, c₄⟩, c₅⟩ := c
    obtain ⟨ω, m, E, k', h, w, o', e', s, n, z, y⟩ := R.fits p hp
    rw [c₁] at n y; rw [c₂] at w; rw [c₃] at s y
    refine ⟨.inr (fun e => by rw [e] at hp; cases hp), ω, m, E, k', h, M, w, o', e', s, n, w.rest (by rw [Nat.add_comm, c₄]; exact wM), sM, fun hs v hv => ?_⟩
    rcases c₅ with c₅ | ⟨c₅, c₆⟩
    · rw [hs] at c₅; cases c₅
    · rw [z] at hv
      have := ((R.upTo c₆).trans (y (by rw [inScope_eq hk]; exact hs))).trans hv
      rwa [Nat.add_assoc, Nat.sub_add_cancel c₅] at this

end

/-! ## Instructions of a block, by what is left of it -/

def At (B : Block) (i : Nat) (as : List Ins) : Prop := B.body.toList.drop i = as

theorem At.head {B : Block} {i : Nat} {q : Ins} {as : List Ins} (h : At B i (q :: as)) : B.body[i]? = some q := by
  have : (B.body.toList.drop i)[0]? = some q := by rw [h]; rfl
  rwa [List.getElem?_drop, Nat.add_zero, Array.getElem?_toList] at this

theorem At.more {B : Block} {i : Nat} {as : List Ins} (h : At B i as) (n : Nat) : At B (i + n) (as.drop n) := by
  unfold At at h ⊢; rw [← h, List.drop_drop]

theorem At.tail {B : Block} {i : Nat} {q : Ins} {as : List Ins} (h : At B i (q :: as)) : At B (i + 1) as := h.more 1

variable (lay U) (h₁ : Host (St W)) (h₂ : Nat → Host (St W))

/-- What is asked of the hosts of the two: what is no call by a name they do alike, and what is, the second does as the first does the call of the
object. -/
structure Hosts : Prop where
  like : HostLike (between lay U).likeness h₁ h₂
  makes₁ : Makes P h₁
  makes₂ : ∀ n, Makes P (h₂ n)
  calls : ∀ x a b g l v γ v' μ o i this args this' args', Good lay U x a b → lay g = some l → x.made i = some ⟨g, [v, γ]⟩ → U.Is a.world.rest o i →
    Scopes lay x l v γ v' μ → x.names.ren.same this this' → x.names.ren.all args args' →
    Does lay U x (perform h₁ (.host .call) (.obj o true :: this :: args)) a (fun n => perform (h₂ n) (.host (.direct g)) (v' :: μ :: this' :: args')) b

variable {lay U h₁ h₂} {f f' : Func} {k : Nat} {x : Known} {a b : St W} {g₀ : Nat} {l : Layout} {c i i' : Nat} {made : Bool} {known : List Nat} {exc exc' : Value}
  {vals vals' : Array Value} {B B' : Block} {as bs : List Ins} {made₂ : Bool} {known₂ : List Nat} {n m : Nat} {s s' : I Value}

theorem Go.ins₁ (hb : f.blocks[c]? = some B) {q : Ins} (hq : B.body[i]? = some q) {t : I Value} (e : Il.ins ⟨.run i, c, vals, exc⟩ (i + 1) q = .next t)
    (h : ∀ j, j < k → Go lay U f f' h₁ h₂ j x t a s' b) : Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a s' b :=
  .left (run_next ((step_ins hb hq).trans e)) h

theorem Go.ins₂ (hb : f'.blocks[c]? = some B) {q : Ins} (hq : B.body[i]? = some q) {t : I Value} (e : Il.ins ⟨.run i, c, vals, exc⟩ (i + 1) q = .next t)
    (h : Go lay U f f' h₁ h₂ k x s a t b) : Go lay U f f' h₁ h₂ k x s a ⟨.run i, c, vals, exc⟩ b :=
  .right (N := 0) (fun _ _ => run_next ((step_ins hb hq).trans e)) h

theorem Go.makes₁ (H : Hosts lay U h₁ h₂) {g : Nat} {args : List Value} {t : I Value} {v : Value} {a' : St W} (e : Il.step f s = .op (.host (.closure g)) args t)
    (p : P.makes g args a = some (.ok v, a')) (h : ∀ j, j < k → Go lay U f f' h₁ h₂ j x ((machine f).deliver t v) a' s' b) : Go lay U f f' h₁ h₂ k x s a s' b :=
  .left (by rw [run_perform e, perform_closure H.makes₁, p]) h

theorem Go.makes₂ (H : Hosts lay U h₁ h₂) {g : Nat} {args : List Value} {t : I Value} {v : Value} {b' : St W} (e : Il.step f' s' = .op (.host (.closure g)) args t)
    (p : P.makes g args b = some (.ok v, b')) (h : Go lay U f f' h₁ h₂ k x s a ((machine f').deliver t v) b') : Go lay U f f' h₁ h₂ k x s a s' b :=
  .right (N := 0) (fun n _ => by rw [run_perform e, perform_closure (H.makes₂ n), p]) h

/-- The first goes out as many records, to wherever that is. -/
theorem Go.walk₀ (g : Good lay U x a b) {slot : Nat} {u : Use Value} : ∀ (n : Nat) {k : Nat} {v : Value},
    (∀ w, Walk x.par n v w → ∀ j, j ≤ k → Go lay U f f' h₁ h₂ j x ⟨.walk w 0 slot u i, c, vals, exc⟩ a s' b) → Go lay U f f' h₁ h₂ k x ⟨.walk v n slot u i, c, vals, exc⟩ a s' b
  | 0, k, v, h => h v rfl k (Nat.le_refl k)
  | n + 1, k, v, h => by
    cases v with
    | record q =>
      cases e : a.records[q]? with
      | none => exact .stuck (by simp only [Machine.run1, machine, Il.step, e])
      | some r =>
        refine .left (t := ⟨.walk r.parent n slot u i, c, vals, exc⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, e]) fun j hj => ?_
        exact Go.walk₀ g n fun w hw i hi => h w ⟨r.parent, by rw [g.par, e]; rfl, hw⟩ i (by omega)
    | _ => exact .stuck rfl

/-- The module's record is found by the first, and given to the second. -/
theorem module_ok (t : Sound l) (gd : Good lay U x a b) (R : Regs lay x g₀ l made known vals vals' exc exc') (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B')
    (ha : At B i as) (ha' : At B' i' bs) (h : module l made known as bs = some (made₂, known₂, n, m))
    (K : On lay U f f' h₁ h₂ k g₀ l c (i + n) (i' + m) made known x exc exc' made₂ known₂) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold module at h
  split at h
  · obtain ⟨ok, e⟩ := of_if h
    cases e
    simp only [Bool.and_eq_true, decide_eq_true_eq] at ok
    obtain ⟨⟨⟨⟨rfl, rfl⟩, rfl⟩, rfl⟩, fr⟩ := ok
    obtain ⟨M, w, s⟩ := R.around
    refine .ins₁ hb ha.head rfl fun j hj => .ins₂ hb' ha'.head rfl (.walk₁ gd _ w fun j' hj' => .left rfl fun j₂ hj₂ => .values fun j₃ hj₃ => ?_)
    exact K.goes j₃ (by omega) x _ _ _ _ (.refl _) gd (R.write t fr s)
  · cases h

/-- The first writes a function to the record of those it keeps. -/
theorem Go.stores (hb : f.blocks[c]? = some B) {o s₀ d ω : Nat} {w : Value} (hq : B.body[i]? = some (.envSet o 0 s₀ d)) (ho : val vals o = .record ω) (hd : val vals d = w)
    (h : ∀ j, j < k → Go lay U f f' h₁ h₂ j x ⟨.run (i + 1), c, vals, exc⟩ { a with records := written a.records ω (.slot s₀) (some w) } s' b) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a s' b := by
  subst hd
  refine .ins₁ hb hq (t := ⟨.walk (.record ω) 0 s₀ (.set (val vals d)) (i + 1), c, vals, exc⟩) (by rw [← ho]; rfl) fun j hj => .left rfl fun j' hj' => h j' (by omega)

/-- It is one of those that the record keeps. -/
theorem kept_ok (gd : Good lay U x a b) (hl : lay g₀ = some l) {g e u s₀ : Nat} {q : Layout} (hq : lay g = some q)
    (h : atHome lay l g e u s₀ = true) {ω : Nat} {E : Nat → Value} (e₃ : x.home ω = some (g₀, E)) (e₄ : ∀ (k : Nat) (h : Home), l.homes[k]? = some h → E k = val vals h.base)
    {v : Value} {o j : Nat} (hm : x.made j = some ⟨g, [v, .record ω]⟩) (is : (∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true) → U.Is a.world.rest o j)
    (ft : Fits lay x q v (.record ω)) (hv : inScope lay g = false ∨ Walk x.par u (val vals e) v) :
    Good lay U x { a with records := written a.records ω (.slot s₀) (some (.obj o true)) } b := by
  unfold atHome at h
  split at h
  · next h' hh =>
    simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true, Bool.not_eq_true'] at h
    obtain ⟨rfl, h⟩ := h
    refine gd.keep e₃ s₀ _ fun v' e => ?_
    cases e
    refine ⟨o, j, v, l, h', q, rfl, hl, hh, hq, is ⟨g₀, l, hl, List.any_eq_true.2 ⟨h', List.mem_of_getElem? hh, by simp⟩⟩, hm, ft, fun hs => ?_⟩
    rw [← inScope_eq hq] at hs
    rcases hv with hv | hv
    · rw [hs] at hv; cases hv
    rcases h with h | ⟨rfl, rfl⟩
    · rw [hs] at h; cases h
    · rw [e₄ _ _ hh]; exact hv
  · cases h

/-- Both make a function, and the first may keep it. -/
theorem closure_ok (H : Hosts lay U h₁ h₂) (t : Sound l) (hl : lay g₀ = some l) (gd : Good lay U x a b) (R : Regs lay x g₀ l made known vals vals' exc exc')
    (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') (ha : At B i as) (ha' : At B' i' bs)
    (h : closure lay l made known as bs = some (made₂, known₂, n, m)) (K : On lay U f f' h₁ h₂ k g₀ l c (i + n) (i' + m) made known x exc exc' made₂ known₂) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold closure at h
  split at h
  · next d g e o rest d' g' e' m' _ =>
    split at h
    · cases h
    next ok =>
    simp only [Bool.not_eq_true', Bool.not_eq_false, Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true] at ok
    obtain ⟨⟨⟨⟨⟨⟨⟨⟨hm, rfl⟩, rfl⟩, rfl⟩, rfl⟩, rfl⟩, fr⟩, he⟩, ft⟩ := ok
    obtain ⟨q, hq⟩ : ∃ q, lay g' = some q := by
      cases hq : lay g' with
      | some q => exact ⟨q, rfl⟩
      | none => simp [fits, hq] at ft
    obtain ⟨top, F, M, wM, sM⟩ := fits_ok R hl hm hq ft (v := val vals e') (.inr rfl)
    have sc : Scopes lay x q (val vals e') (val vals (l.own.getD l.given)) (val vals' e') (val vals' l.given) :=
      ⟨fun hs => he.elim (R.same e') (fun he => by rw [inScope_eq hq, hs] at he; cases he), fun _ => ⟨M, wM, sM⟩, fun e => (by rw [top] at e; cases e), F⟩
    obtain ⟨y, o₁, o₂, a', b', le, p₁, p₂, ob, gd', hp, hh, hr, md, is⟩ := gd.function (U := U) hq sc
    have R' := (R.grows le).write t fr (v := .obj o₁ true) (v' := .obj o₂ true) ⟨ob, rfl⟩
    refine .makes₁ H ((step_ins hb ha.head).trans rfl) p₁ fun j hj => .makes₂ H ((step_ins hb' ha'.head).trans rfl) p₂ (.grow le (.values fun j' hj' => ?_))
    have lt := (free_ok fr).1
    split at h
    · next o' s₀ d₂ _ =>
      split at h
      · next ho =>
        obtain ⟨ok, e⟩ := of_if h
        cases e
        simp only [Bool.and_eq_true, decide_eq_true_eq] at ok
        obtain ⟨rfl, ah⟩ := ok
        obtain ⟨ω, E, e₁, e₂, e₃, e₄⟩ := R'.own hm o' ho
        have e₁' : val vals o' = .record ω := by
          rw [← e₁, val_set_other fun e => by have := own_hidden ho; rw [e, (free_ok fr).2.1] at this; cases this]
        refine .stores hb (ha.more 1).head e₁ (val_set_same (by rw [R.size]; exact lt)) fun j₂ hj₂ => K.goes j₂ (by omega) y _ _ _ _ le ?_ R'
        have base : ∀ (r : Nat), l.stable r = true → val (vals.setIfInBounds d₂ (.obj o₁ true)) r = val vals r := fun r hr =>
          val_set_other fun e => by rw [e, (free_ok fr).2.2.1] at hr; cases hr
        have own : val vals (l.own.getD l.given) = .record ω := by rw [ho]; exact e₁'
        rw [own] at md F
        refine kept_ok gd' hl hq ah e₃ (vals := vals) (fun s h hs => ?_) md is (F.grows lay le) (.inr rfl)
        rw [e₄ s h hs, base _ (stable_base ho hs)]
      · cases h; exact K.goes j' (by omega) y _ _ _ _ le gd' R'
    · cases h; exact K.goes j' (by omega) y _ _ _ _ le gd' R'
  · cases h

/-- Only the first makes a function, and keeps it. `V` has in it what the first had come to. -/
theorem unseen_ok (H : Hosts lay U h₁ h₂) (t : Sound l) (hl : lay g₀ = some l) (gd : Good lay U x a b) {V : Array Value}
    (R : Regs lay x g₀ l made known vals vals' exc exc') (RV : Regs lay x g₀ l made known V vals' exc exc') (same_ : ∀ r, r ≠ l.held → val V r = val vals r)
    (hb : f.blocks[c]? = some B) {g e u d h o s₀ o' d' : Nat} (hq₁ : B.body[i]? = some (.op d (.host (.closure g)) [h, o]))
    (hq₂ : B.body[i + 1]? = some (.envSet o' 0 s₀ d')) (ok : made = true ∧ l.own = some o ∧ o' = o ∧ d = l.held ∧ d' = d ∧ fits lay l known g e u = true ∧ atHome lay l g e u s₀ = true)
    (hv : ((lay g).any (fun k => k.needs.all fun q => !inScope lay q.fn) = true ∧ inScope lay g = false) ∨ Walk x.par u (val vals e) (val V h))
    (K : ∀ j, j < k → ∀ y vals a, x.Le y → Good lay U y a b → Regs lay y g₀ l made known vals vals' exc exc' →
      Go lay U f f' h₁ h₂ j y ⟨.run (i + 2), c, vals, exc⟩ a s' b) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, V, exc⟩ a s' b := by
  obtain ⟨hm, ho, rfl, rfl, rfl, ft, ah⟩ := ok
  obtain ⟨q, hq⟩ : ∃ q, lay g = some q := by
    cases hq : lay g with
    | some q => exact ⟨q, rfl⟩
    | none => simp [fits, hq] at ft
  have hv' : (∀ q' ∈ q.needs, inScope lay q'.fn = false) ∨ Walk x.par u (val vals e) (val V h) := hv.imp (fun c => by
    simpa only [hq, Option.any_some, List.all_eq_true, Bool.not_eq_true'] using c.1) id
  obtain ⟨_, F, _⟩ := fits_ok R hl hm hq ft hv'
  obtain ⟨ω, E, e₁, e₂, e₃, e₄⟩ := R.own hm o' ho
  have F : Fits lay x q (val V h) (.record ω) := by rw [← e₁]; simpa only [ho, Option.getD_some] using F
  have ne : o' ≠ l.held := (t.own _ ho).2.1
  obtain ⟨y, o₁, a', le, p₁, gd', hn, hp, hh, hr, md, is⟩ := gd.unseen (U := U) g [val V h, val V o']
  refine .makes₁ H ((step_ins hb hq₁).trans rfl) p₁ fun j hj => .grow le (.left rfl fun j' hj' => ?_)
  have R' := (RV.grows le).first t (.inl rfl) (.obj o₁ true)
  have v₁ : val (V.setIfInBounds l.held (.obj o₁ true)) o' = .record ω := by rw [val_set_other ne, same_ _ ne]; exact e₁
  have v₂ : val (V.setIfInBounds l.held (.obj o₁ true)) l.held = .obj o₁ true := val_set_same (by rw [RV.size]; exact t.held.lt)
  refine .stores hb hq₂ v₁ v₂ fun j₂ hj₂ => K j₂ (by omega) y _ _ le ?_ R'
  rw [same_ _ ne, e₁] at md
  exact kept_ok gd' hl hq ah (le.home _ _ e₃) e₄ md is (F.grows lay le) (hv.imp (·.2) (Walk.grows le.par))

theorem hidden_ok (H : Hosts lay U h₁ h₂) (t : Sound l) (hl : lay g₀ = some l) (gd : Good lay U x a b) (R : Regs lay x g₀ l made known vals vals' exc exc')
    (hb : f.blocks[c]? = some B) (ha : At B i as) (h : hidden lay l made known as bs = some (made₂, known₂, n, m))
    (K : On lay U f f' h₁ h₂ k g₀ l c (i + n) (i' + m) made known x exc exc' made₂ known₂) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold hidden at h
  split at h
  · obtain ⟨ok, e⟩ := of_if h
    cases e
    simp only [unseen, Bool.and_eq_true, decide_eq_true_eq] at ok
    obtain ⟨_, ⟨⟨⟨⟨⟨⟨hm, ho⟩, eo⟩, ed⟩, _⟩, ed'⟩, ft⟩, ah⟩ := ok
    exact unseen_ok H t hl gd R R (fun _ _ => rfl) hb ha.head ha.tail.head ⟨hm, ho, eo, ed, ed', ft, ah⟩ (.inr rfl)
      fun j hj y V a le g' r => K.goes j hj y _ _ _ _ le g' r
  · obtain ⟨ok, e⟩ := of_if h
    cases e
    simp only [unseen, Bool.and_eq_true, decide_eq_true_eq] at ok
    obtain ⟨rfl, ⟨⟨⟨⟨⟨⟨hm, ho⟩, eo⟩, ed⟩, eh⟩, ed'⟩, ft⟩, ah⟩ := ok
    refine .ins₁ hb ha.head rfl fun j hj => .walk₀ gd _ fun w hw j₁ hj₁ => .left rfl fun j₂ hj₂ => .left rfl fun j₃ hj₃ => ?_
    exact unseen_ok H t hl gd R (R.first t (.inl eh) w) (fun r hr => val_set_other (by rw [eh]; exact hr)) hb ha.tail.head (ha.more 2).head ⟨hm, ho, eo, ed, ed', ft, ah⟩
      (.inr (by rw [val_set_same (by rw [R.size, eh]; exact t.held.lt)]; exact hw)) fun j₄ hj₄ y V a le g' r => K.goes j₄ (by omega) y _ _ _ _ le g' r
  · obtain ⟨ok, e⟩ := of_if h
    cases e
    simp only [unseen, Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at ok
    obtain ⟨⟨⟨rfl, ns⟩, al⟩, ⟨⟨⟨⟨⟨⟨hm, ho⟩, eo⟩, ed⟩, eh⟩, ed'⟩, ft⟩, ah⟩ := ok
    refine .ins₁ hb ha.head rfl fun j hj => .left rfl fun j' hj' => ?_
    exact unseen_ok H t hl gd R (R.first t (.inl eh) _) (fun r hr => val_set_other (by rw [eh]; exact hr)) hb ha.tail.head (ha.more 2).head ⟨hm, ho, eo, ed, ed', ft, ah⟩ (.inl ⟨al, ns⟩)
      fun j₂ hj₂ y V a le g' r => K.goes j₂ (by omega) y _ _ _ _ le g' r
  · cases h

/-! ## The record of the functions that are kept -/

theorem push_modify {α : Type} (xs : Array α) (r : α) (g : α → α) : (xs.push r).modify xs.size g = xs.push (g r) := by
  apply Array.ext_getElem?
  intro i
  rw [Array.getElem?_modify]
  by_cases h : xs.size = i
  · subst h; simp
  · simp only [h, ite_false, Array.getElem?_push]
    have : ¬ i = xs.size := fun e => h e.symm
    simp [this]

/-- The cells of the record, `j` of them made empty -/
def emptied (n : Nat) : Nat → List (Key × Cell Value)
  | 0 => (List.range n).map fun k => (.slot k, ⟨some (lit .undef), false⟩)
  | j + 1 => blankCell (emptied n j) (.slot j)

theorem emptied_ok (n : Nat) : ∀ (j k : Nat) (c : Cell Value), cellOf (emptied n j) (.slot k) = some c → k < n ∧ (k < j → c.value = none)
  | 0, k, c, h => by
    refine ⟨?_, fun l => absurd l (Nat.not_lt_zero _)⟩
    have : ∀ ks : List Nat, cellOf (ks.map fun k => (Key.slot k, (⟨some (lit .undef), false⟩ : Cell Value))) (.slot k) = some c → k ∈ ks := by
      intro ks
      induction ks with
      | nil => intro h; cases h
      | cons i is ih =>
        intro h
        simp only [List.map_cons, cellOf] at h
        split at h
        · next e => cases e; exact List.mem_cons_self
        · exact List.mem_cons_of_mem _ (ih h)
    exact List.mem_range.1 (this _ h)
  | j + 1, k, c, h => by
    have w := cellOf_write (.slot j) none (.slot k) (emptied n j)
    simp only [writeCell] at w
    rw [show emptied n (j + 1) = blankCell (emptied n j) (.slot j) from rfl, w] at h
    split at h
    · next e =>
      cases e
      cases q : cellOf (emptied n j) (.slot j) with
      | none => rw [q] at h; cases h
      | some c₀ => rw [q] at h; cases h; exact ⟨(emptied_ok n j j c₀ q).1, fun _ => rfl⟩
    · next e =>
      obtain ⟨l₁, l₂⟩ := emptied_ok n j k c h
      exact ⟨l₁, fun l => l₂ (Nat.lt_of_le_of_ne (Nat.le_of_lt_succ l) fun q => e (by rw [q]))⟩

/-- The slots are made empty, one after the other. -/
theorem Go.empties (hb : f.blocks[c]? = some B) {d n : Nat} {p : Value} (hd : val vals d = .record a.records.size)
    (hq : ∀ j, j < n → B.body[i + 1 + j]? = some (.envBlank d 0 j)) :
    ∀ (r : Nat) {k : Nat}, r ≤ n → (∀ j, j ≤ k → Go lay U f f' h₁ h₂ j x ⟨.run (i + 1 + n), c, vals, exc⟩ { a with records := a.records.push ⟨p, emptied n n⟩ } s' b) →
      Go lay U f f' h₁ h₂ k x ⟨.run (i + 1 + (n - r)), c, vals, exc⟩ { a with records := a.records.push ⟨p, emptied n (n - r)⟩ } s' b
  | 0, k, _, h => h k (Nat.le_refl k)
  | r + 1, k, l, h => by
    refine .ins₁ hb (hq (n - (r + 1)) (by omega)) (t := ⟨.walk (.record a.records.size) 0 (n - (r + 1)) .blank _, c, vals, exc⟩) (by rw [← hd]; rfl) fun j hj => ?_
    refine .left (t := ⟨.run (i + 1 + (n - r)), c, vals, exc⟩) (w := { a with records := a.records.push ⟨p, emptied n (n - r)⟩ }) ?_ fun j' hj' =>
      Go.empties hb hd hq r (by omega) fun j₂ hj₂ => h j₂ (by omega)
    have e : n - r = n - (r + 1) + 1 := by omega
    rw [e]
    simp only [Machine.run1, machine, Il.step, State.blank, push_modify]
    rfl

/-- The first makes the record of the functions that are kept, without any in it. -/
theorem keeping_ok (t : Sound l) (gd : Good lay U x a b) (R : Regs lay x g₀ l made known vals vals' exc exc') (hb : f.blocks[c]? = some B) (ha : At B i as)
    (h : keeping l made known as bs = some (made₂, known₂, n, m)) (K : On lay U f f' h₁ h₂ k g₀ l c (i + n) (i' + m) made known x exc exc' made₂ known₂) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold keeping at h
  split at h
  · next d p n' rest =>
    obtain ⟨ok, e⟩ := of_if h
    cases e
    simp only [Bool.and_eq_true, decide_eq_true_eq] at ok
    obtain ⟨⟨⟨⟨_, ho⟩, rfl⟩, hn⟩, hr⟩ := ok
    have hq : ∀ j, j < n' → B.body[i + 1 + j]? = some (.envBlank d 0 j) := fun j hj => by
      have e : (B.body.toList.drop (i + 1))[j]? = some (.envBlank d 0 j) := by
        rw [show B.body.toList.drop (i + 1) = rest from ha.tail, ← List.getElem?_take_of_lt hj, hr, List.getElem?_map, List.getElem?_range hj]; rfl
      rwa [List.getElem?_drop, Array.getElem?_toList] at e
    obtain ⟨y, le, _, hp, hh, g'⟩ := gd.keeping (U := U) (val vals l.given) (emptied n' n') g₀ (fun k => match l.homes[k]? with | some h => val vals h.base | none => .undef)
      fun k c h => let ⟨a, b⟩ := emptied_ok n' n' k c h; b a
    have lt := (t.own d ho).1.lt
    refine .left (run_alloc (step_ins hb ha.head)) fun j hj => .left rfl fun j' hj' => ?_
    have E := Go.empties (lay := lay) (U := U) (f := f) (f' := f') (h₁ := h₁) (h₂ := h₂) (x := x) (s' := ⟨.run i', c, vals', exc'⟩) (b := b) (a := a) (exc := exc) (p := val vals l.given)
      (vals := vals.setIfInBounds d (.record a.records.size)) hb (val_set_same (by rw [R.size]; exact lt)) hq n' (k := j') (Nat.le_refl _) fun j₂ hj₂ => by
        have := K.goes j₂ (by omega) y _ _ _ _ le g' ((R.grows le).keeps t ho hp hh)
        rw [show i + (n' + 1) = i + 1 + n' by omega] at this
        exact this.grow le
    rw [Nat.sub_self] at E
    exact E
  · cases h

/-! ## A call by a name -/

/-- What the first calls is an object, the second runs the code. -/
theorem call_ok (H : Hosts lay U h₁ h₂) (t : Sound l) (hl : lay g₀ = some l) (gd : Good lay U x a b) (R : Regs lay x g₀ l made known vals vals' exc exc')
    (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') (ha : At B i as) (ha' : At B' i' bs)
    (h : call lay l made known as bs = some (made₂, known₂, n, m)) (K : On lay U f f' h₁ h₂ k g₀ l c (i + n) (i' + m) made known x exc exc' made₂ known₂) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold call at h
  split at h
  · next f₀ at_ out slot t₁ d f₁ this args rest s₀ t₀ d₁ g s₁ m₁ this₁ args₁ rest₁ =>
    obtain ⟨ok, e⟩ := of_if h
    cases e
    simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at ok
    obtain ⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨rfl, rfl⟩, rfl⟩, rfl⟩, rfl⟩, rfl⟩, rfl⟩, rfl⟩, ft⟩, fd⟩, ht⟩, hargs⟩, find⟩ := ok
    -- What the second gives the code for a scope, where the first finds `u₀`
    obtain ⟨e, u, hf, right⟩ : ∃ e u, finds lay l made known g at_ out slot e u = true ∧ ∀ {s j u₀}, (inScope lay g = true → Walk x.par u (val vals e) u₀) →
        (∀ w', (inScope lay g = true → x.names.ren.same u₀ w') → Go lay U f f' h₁ h₂ j x s a ⟨.run (i' + 1), c, vals'.setIfInBounds l.called w', exc'⟩ b) →
        Go lay U f f' h₁ h₂ j x s a ⟨.run i', c, vals', exc'⟩ b := by
      split at find
      · simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at find
        obtain ⟨⟨rfl, ns⟩, hf⟩ := find
        exact ⟨_, _, hf, fun _ h => .ins₂ hb' ha'.head rfl (.right (N := 0) (fun _ _ => rfl) (h _ fun e => by rw [ns] at e; cases e))⟩
      · simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at find
        obtain ⟨⟨⟨rfl, he⟩, hs⟩, hf⟩ := find
        exact ⟨_, _, hf, fun hw h => .ins₂ hb' ha'.head rfl (.walk₂ gd _ (hw hs) (R.same _ he) fun w' sw =>
          .right (N := 0) (fun _ _ => rfl) (.right (N := 0) (fun _ _ => rfl) (h w' fun _ => sw)))⟩
      · cases find
    obtain ⟨q, hq⟩ : ∃ q, lay g = some q := by
      cases hq : lay g with
      | some q => exact ⟨q, rfl⟩
      | none => simp [finds, hq] at hf
    obtain ⟨top, ng, ω, m, E, lm, h, M, w₁, e₃, hlm, hh, hfn, wM, sM, sc⟩ := finds_ok R hl hq hf
    have ne := not_given t ft ng
    refine .ins₁ hb ha.head rfl fun j hj => .walk₁ gd out w₁ fun j₁ hj₁ => ?_
    obtain ⟨_, r, er, ks⟩ := gd.homes ω m E e₃
    cases c₁ : cellOf r.cells (.slot slot) with
    | none => exact .left (t := ⟨.stuck, c, vals, exc⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, State.cell, er, Option.bind_some, c₁]) fun _ _ => .stuck rfl
    | some z =>
      obtain ⟨zv, zc⟩ := z
      cases zv with
      | none => exact .left (t := ⟨.stuck, c, vals, exc⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, State.cell, er, Option.bind_some, c₁]) fun _ _ => .stuck rfl
      | some v =>
        obtain ⟨o, i₀, u₀, lm', h', q', rfl, hlm', hh', hq', is, md, F, wE⟩ := ks slot _ c₁ v rfl
        rw [hlm] at hlm'; cases hlm'
        rw [hh] at hh'; cases hh'
        rw [hfn] at hq' md
        rw [hq] at hq'; cases hq'
        refine .left (t := ⟨.value (.obj o true) l.called (i + 1), c, vals, exc⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, State.cell, er, Option.bind_some, c₁])
          fun j₂ hj₂ => .left rfl fun j₃ hj₃ => .ins₁ hb ha.tail.head rfl fun j₄ hj₄ => .left rfl fun j₅ hj₅ =>
            right (u₀ := u₀) (fun hs => ?_) fun w' sw => .ins₂ hb' ha'.tail.head rfl (.right (N := 0) (fun _ _ => rfl) ?_)
        · rw [inScope_eq hq] at hs; exact sc hs _ (wE hs)
        have R₂ : Regs lay x g₀ l made known ((vals.setIfInBounds l.called (.obj o true)).setIfInBounds t₀ (lit .undef)) ((vals'.setIfInBounds l.called w').setIfInBounds t₀ (lit .undef))
          exc exc' := ((R.first t (.inr rfl) (.obj o true)).second t w').write t ft rfl
        have tc : l.called ≠ t₀ := fun e => by have := (free_ok ft).2.1; rw [← e] at this; simp [Layout.hidden] at this
        have v₁ : val ((vals.setIfInBounds l.called (.obj o true)).setIfInBounds t₀ (lit .undef)) l.called = .obj o true := by
          rw [val_set_other tc, val_set_same (by rw [R.size]; exact t.called.lt)]
        have v₂ : val ((vals'.setIfInBounds l.called w').setIfInBounds t₀ (lit .undef)) l.called = w' := by
          rw [val_set_other tc, val_set_same (by rw [R.size']; exact t.called.lt)]
        have v₃ : val ((vals'.setIfInBounds l.called w').setIfInBounds t₀ (lit .undef)) l.given = val vals' l.given := by
          rw [val_set_other ne.symm, val_set_other t.called.given.symm]
        refine .op ((step_ins hb (ha.more 2).head).trans rfl) ((step_ins hb' (ha'.more 2).head).trans rfl) ?_ fun j₆ hj₆ y v v' w w₂ le g' s =>
          ⟨.values fun j₇ hj₇ => K.goes j₇ (by omega) y _ _ _ _ le g' ((R₂.grows le).write t fd s), K.throws j₆ (by omega) y _ _ v v' w w₂ le g' (R₂.grows le) s⟩
        simp only [List.map_cons, v₁, v₂, v₃]
        exact H.calls x a b g q u₀ (.record ω) w' (val vals' l.given) o i₀ _ _ _ _ gd hq md is
          ⟨fun hs => sw (by rw [inScope_eq hq]; exact hs), fun _ => ⟨M, wM, sM⟩, fun e => (by rw [top] at e; cases e), F⟩ (R₂.same _ ht) (R₂.args hargs)
  · cases h

end
end Js.Erase

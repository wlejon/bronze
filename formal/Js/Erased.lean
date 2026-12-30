/-
`erases` is right: where the first reading of a function comes to an end, its
second does, and alike; and so for whole programs (`literal_same`).
-/
import Js.Groups
namespace Js.Erase
open Il

section
variable {W : Type} {P : Platform W} {lay : Nat → Option Layout} {U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true}
  {h₁ : Host (St W)} {h₂ : Nat → Host (St W)} {f f' : Func} {k : Nat} {x : Known} {a b : St W} {g₀ : Nat} {l : Layout} {c i i' : Nat} {made : Bool} {known : List Nat}
  {exc exc' : Value} {vals vals' : Array Value} {B B' : Block} {as bs : List Ins} {made₂ : Bool} {known₂ : List Nat} {n m : Nat}

theorem or_some {α : Type} {p q : Option α} {r : α} (h : (p <|> q) = some r) : p = some r ∨ q = some r := by
  cases p with
  | none => exact .inr h
  | some _ => exact .inl h

theorem next_some {r : Bool × List Nat × Nat × Nat} (h : next lay l made known as bs = some r) : call lay l made known as bs = some r ∨ closure lay l made known as bs = some r ∨
    hidden lay l made known as bs = some r ∨ keeping l made known as bs = some r ∨ module l made known as bs = some r ∨ same l made known as bs = some r := by
  unfold next at h
  refine (or_some h).imp id fun h => (or_some h).imp id fun h => (or_some h).imp id fun h => (or_some h).imp id or_some

theorem next_ok (H : Hosts lay U h₁ h₂) (t : Sound l) (hl : lay g₀ = some l) (gd : Good lay U x a b) (R : Regs lay x g₀ l made known vals vals' exc exc')
    (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') (ha : At B i as) (ha' : At B' i' bs)
    (h : next lay l made known as bs = some (made₂, known₂, n, m)) (K : On lay U f f' h₁ h₂ k g₀ l c (i + n) (i' + m) made known x exc exc' made₂ known₂) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  rcases next_some h with h | h | h | h | h | h
  · exact call_ok H t hl gd R hb hb' ha ha' h K
  · exact closure_ok H t hl gd R hb hb' ha ha' h K
  · exact hidden_ok H t hl gd R hb ha h K
  · exact keeping_ok t gd R hb ha h K
  · exact module_ok t gd R hb hb' ha ha' h K
  · cases as with
    | nil => cases h
    | cons q as => cases bs with
      | nil => cases h
      | cons q' bs => exact same_ok H.like t gd R hb hb' ha.head ha'.head h K

/-- What was known still is. -/
theorem next_more (h : next lay l made known as bs = some (made₂, known₂, n, m)) : (made = true → made₂ = true) ∧ ∀ r ∈ known, r ∈ known₂ := by
  have triv : ∀ {made₂ : Bool} {known₂ : List Nat} {n m n' m' : Nat}, some (made, known, n', m') = some (made₂, known₂, n, m) → (made = true → made₂ = true) ∧ ∀ r ∈ known, r ∈ known₂ := by
    intro _ _ _ _ _ _ e; cases e; exact ⟨id, fun _ => id⟩
  rcases next_some h with h | h | h | h | h | h
  · unfold call at h; split at h
    · exact triv (of_if h).2
    · cases h
  · unfold closure at h; split at h
    · split at h
      · cases h
      · split at h
        · split at h
          · exact triv (of_if h).2
          · exact triv h
        · exact triv h
    · cases h
  · unfold hidden at h; split at h
    · exact triv (of_if h).2
    · exact triv (of_if h).2
    · exact triv (of_if h).2
    · cases h
  · unfold keeping at h; split at h
    · have e := (of_if h).2; cases e; exact ⟨fun _ => rfl, fun _ => id⟩
    · cases h
  · unfold module at h; split at h
    · exact triv (of_if h).2
    · cases h
  · unfold same at h; split at h
    · split at h
      · cases h
      · split at h
        · have e := (of_if h).2; cases e; exact ⟨id, fun _ => List.mem_cons_of_mem _⟩
        · split at h
          · exact triv h
          · exact triv (of_if h).2
    · cases h

theorem Regs.fewer (f : Regs lay x g₀ l made₂ known₂ vals vals' exc exc') (hm : made = true → made₂ = true) (hk : ∀ r ∈ known, r ∈ known₂) :
    Regs lay x g₀ l made known vals vals' exc exc' :=
  { f with known := fun r h => f.known r (hk r h), own := fun h => f.own (hm h) }

theorem body_more : ∀ (fuel : Nat) {made known as bs made₂ known₂}, body lay l fuel made known as bs = some (made₂, known₂) → (made = true → made₂ = true) ∧ ∀ r ∈ known, r ∈ known₂
  | 0, _, _, _, _, _, _, h => by cases h
  | fuel + 1, _, _, _, _, _, _, h => by
    simp only [body] at h
    split at h
    · cases h; exact ⟨id, fun _ => id⟩
    · split at h
      · next hn =>
        obtain ⟨a, b⟩ := next_more hn
        obtain ⟨a', b'⟩ := body_more fuel h
        exact ⟨fun e => a' (a e), fun r m => b' r (b r m)⟩
      · cases h

/-- The instructions of a block that are left, what comes after them, and what a throw comes to -/
theorem body_ok (H : Hosts lay U h₁ h₂) (t : Sound l) (hl : lay g₀ = some l) (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') :
    ∀ (fuel : Nat) {made known as bs made₂ known₂} {k : Nat} {x : Known} {a b : St W} {i i' : Nat} {vals vals' : Array Value},
      body lay l fuel made known as bs = some (made₂, known₂) → At B i as → At B' i' bs → Good lay U x a b → Regs lay x g₀ l made known vals vals' exc exc' →
      (∀ j, j ≤ k → ∀ y vals vals' a b i i', x.Le y → Good lay U y a b → Regs lay y g₀ l made₂ known₂ vals vals' exc exc' → B.body[i]? = none → B'.body[i']? = none →
        Go lay U f f' h₁ h₂ j y ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b) →
      (∀ j, j < k → ∀ y vals vals' v v' a b, x.Le y → Good lay U y a b → Regs lay y g₀ l made known vals vals' exc exc' → y.names.ren.same v v' →
        Go lay U f f' h₁ h₂ j y ⟨.thrown v, c, vals, exc⟩ a ⟨.thrown v', c, vals', exc'⟩ b) →
      Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b
  | 0, _, _, _, _, _, _, _, _, _, _, _, _, _, _, h, _, _, _, _, _, _ => by cases h
  | fuel + 1, made, known, as, bs, made₂, known₂, k, x, a, b, i, i', vals, vals', h, ha, ha', gd, R, E, T => by
    simp only [body] at h
    split at h
    · next e =>
      simp only [Bool.and_eq_true, List.isEmpty_iff] at e
      obtain ⟨rfl, rfl⟩ := e
      cases h
      have none_ : ∀ {B : Block} {i : Nat}, At B i [] → B.body[i]? = none := fun {B i} h => by
        have : (B.body.toList.drop i)[0]? = none := by rw [show B.body.toList.drop i = [] from h]; rfl
        rwa [List.getElem?_drop, Nat.add_zero, Array.getElem?_toList] at this
      exact E k (Nat.le_refl k) x _ _ _ _ _ _ (.refl _) gd R (none_ ha) (none_ ha')
    · split at h
      · next made₃ known₃ n m hn =>
        obtain ⟨hm, hk⟩ := next_more hn
        refine next_ok H t hl gd R hb hb' ha ha' hn ⟨fun j hj y vals vals' a b le gd R => ?_, T⟩
        exact body_ok H t hl hb hb' fuel h (ha.more n) (ha'.more m) gd R (fun j' hj' z _ _ _ _ _ _ lz => E j' (by omega) z _ _ _ _ _ _ (le.trans lz))
          fun j' hj' z _ _ _ _ _ _ lz gz Rz => T j' (by omega) z _ _ _ _ _ _ (le.trans lz) gz (Rz.fewer hm hk)
      · cases h

/-- Both write their parameters. -/
theorem Regs.sets (t : Sound l) : ∀ {ps : List Nat} {vs vs' : List Value} {vals vals' : Array Value}, (∀ p ∈ ps, l.free p = true) → x.names.ren.all vs vs' →
    Regs lay x g₀ l made known vals vals' exc exc' → Regs lay x g₀ l made known (setAll vals ps vs) (setAll vals' ps vs') exc exc'
  | [], _, _, _, _, _, _, R => R
  | _ :: _, [], [], _, _, _, _, R => R
  | p :: ps, _ :: vs, _ :: vs', _, _, h, a, R =>
    Regs.sets (ps := ps) (vs := vs) (vs' := vs') t (fun q m => h q (List.mem_cons_of_mem _ m)) a.2 (R.write t (h p List.mem_cons_self) a.1)

variable (lay l f f') in
/-- What `erases` says of the blocks -/
structure Blocks : Prop where
  size : f.blocks.size = f'.blocks.size
  ok : ∀ k x y, f.blocks[k]? = some x → f'.blocks[k]? = some y → block lay l k x y = true

theorem Blocks.other (h : Blocks lay f f' l) {k : Nat} {B : Block} (hb : f.blocks[k]? = some B) : ∃ B', f'.blocks[k]? = some B' :=
  ⟨_, Array.getElem?_eq_getElem (h.size ▸ got hb)⟩

theorem block_ok {q : Nat} (h : block lay l q B B' = true) : B.params = B'.params ∧ B.handler = B'.handler ∧ (∀ p ∈ B.params, l.free p = true) ∧
    (∀ h, B.handler = some h → (decide (q ≠ 0) || l.own.isNone) = true ∧ h ≠ 0 ∧ ∀ r ∈ begins l h, r ∈ begins l q) ∧
    ∃ made known, body lay l (B.body.size + B'.body.size + 1) (decide (q ≠ 0) || l.own.isNone) (begins l q) B.body.toList B'.body.toList = some (made, known) ∧
      made = true ∧ goes l known B.last B'.last = true := by
  simp only [block, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at h
  obtain ⟨⟨⟨⟨h₁, h₂⟩, h₃⟩, h₄⟩, h₅⟩ := h
  refine ⟨h₁, h₂, h₃, fun z e => ?_, ?_⟩
  · rw [e] at h₄
    simp only [Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true, List.contains_eq_mem] at h₄
    exact ⟨h₄.1.1, h₄.1.2, h₄.2⟩
  · split at h₅
    · next made known e =>
      simp only [Bool.and_eq_true] at h₅
      exact ⟨made, known, e, h₅.1, h₅.2⟩
    · cases h₅

/-- Both go on at another block. -/
theorem Go.enters (hs : Blocks lay f f' l) (t : Sound l) {T : Target} (R : Regs lay x g₀ l true known vals vals' exc exc') (h : target l known T = true)
    (on : ∀ V V', Regs lay x g₀ l true (begins l T.block) V V' exc exc' → Go lay U f f' h₁ h₂ k x ⟨.run 0, T.block, V, exc⟩ a ⟨.run 0, T.block, V', exc'⟩ b) :
    Go lay U f f' h₁ h₂ k x (enter f ⟨.run i, c, vals, exc⟩ T) a (enter f' ⟨.run i', c, vals', exc'⟩ T) b := by
  simp only [target, Bool.and_eq_true, Bool.not_eq_true', List.all_eq_true, List.contains_eq_mem, decide_eq_true_eq] at h
  obtain ⟨⟨_, ha⟩, hk⟩ := h
  cases hb : f.blocks[T.block]? with
  | none => exact .stuck (by simp only [Machine.run1, machine, Il.step, enter, hb])
  | some B =>
    obtain ⟨B', hb'⟩ := hs.other hb
    obtain ⟨hp, _, hf, _⟩ := block_ok (hs.ok _ _ _ hb hb')
    simp only [enter, hb, hb', ← hp]
    exact on _ _ ((R.sets t hf (R.args ha)).fewer id hk)

theorem run_test {f : Func} {h : Host (St W)} {s yes no : I Value} {a : St W} {q : Cond Value} (e : Il.step f s = .test q yes no) :
    (machine f).run1 h s a = .on (if q.holds then yes else no) a := by
  have e : (machine f).step s = .test q yes no := e
  simp only [Machine.run1, e]

theorem step_last {f : Func} {B : Block} (hb : f.blocks[c]? = some B) (hq : B.body[i]? = none) :
    Il.step f ⟨.run i, c, vals, exc⟩ = Il.last f ⟨.run i, c, vals, exc⟩ B.last := by simp only [Il.step, hb, hq]

/-- From the beginning of a block, the two come to the same. -/
theorem blocks_ok (H : Hosts lay U h₁ h₂) (t : Sound l) (hl : lay g₀ = some l) (hs : Blocks lay f f' l) (k : Nat) :
    ∀ x a b c vals vals' exc exc', Good lay U x a b → Regs lay x g₀ l (decide (c ≠ 0) || l.own.isNone) (begins l c) vals vals' exc exc' →
      Go lay U f f' h₁ h₂ k x ⟨.run 0, c, vals, exc⟩ a ⟨.run 0, c, vals', exc'⟩ b := by
  induction k using Nat.strongRecOn with
  | _ k ih =>
    intro x a b c vals vals' exc exc' gd R
    cases hb : f.blocks[c]? with
    | none => exact .stuck (by simp only [Machine.run1, machine, Il.step, hb])
    | some B =>
      obtain ⟨B', hb'⟩ := hs.other hb
      obtain ⟨_, hh, _, hc, made, known, e, rfl, hg⟩ := block_ok (hs.ok _ _ _ hb hb')
      -- A throw
      have throws : ∀ j, j < k → ∀ y vals vals' exc exc' v v' a b, Good lay U y a b → Regs lay y g₀ l (decide (c ≠ 0) || l.own.isNone) (begins l c) vals vals' exc exc' →
          y.names.ren.same v v' → Go lay U f f' h₁ h₂ j y ⟨.thrown v, c, vals, exc⟩ a ⟨.thrown v', c, vals', exc'⟩ b := by
        intro j hj y vals vals' exc exc' v v' a b gy Ry sv
        cases hz : B.handler with
        | none =>
          refine .ends (v := .thr v) (v' := .thr v') ?_ (fun n => ?_) sv gy
          · simp only [Machine.run1, machine, Il.step, hb, hz]
          · simp only [Machine.run1, machine, Il.step, hb', ← hh, hz]
        | some z =>
          obtain ⟨hm, z0, hk⟩ := hc z hz
          refine .left (t := ⟨.run 0, z, vals, v⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, hb, hz]) fun j' hj' => ?_
          refine .right (N := 0) (t' := ⟨.run 0, z, vals', v'⟩) (w' := b) (fun _ _ => by simp only [Machine.run1, machine, Il.step, hb', ← hh, hz]) ?_
          refine ih j' (by omega) y a b z _ _ _ _ gy ((Ry.caught sv).fewer (fun _ => hm) hk)
      refine body_ok H t hl hb hb' _ e (i := 0) (i' := 0) rfl rfl gd R (fun j hj y V V' a b i i' le gy Ry n₁ n₂ => ?_)
        fun j hj y V V' v v' a b _ gy Ry sv => throws j hj y _ _ _ _ v v' a b gy Ry sv
      -- What the block ends with
      have on : ∀ (T : Target) V V' j', target l known T = true → j' < j → Regs lay y g₀ l true (begins l T.block) V V' exc exc' →
          Go lay U f f' h₁ h₂ j' y ⟨.run 0, T.block, V, exc⟩ a ⟨.run 0, T.block, V', exc'⟩ b := fun T V V' j' hT hj' R' => by
        have : T.block ≠ 0 := by simp only [target, Bool.and_eq_true, decide_eq_true_eq] at hT; exact hT.1.1
        exact ih j' (by omega) y a b _ _ _ _ _ gy (by simpa only [this, ne_eq, not_false_eq_true, decide_true, Bool.true_or] using R')
      have s₁ := step_last (vals := V) (exc := exc) hb n₁
      have s₂ := step_last (vals := V') (exc := exc') hb' n₂
      have ends : ∀ {q q' : Cond Value} {yes no : Target}, Il.last f ⟨.run i, c, V, exc⟩ B.last = .test q (enter f ⟨.run i, c, V, exc⟩ yes) (enter f ⟨.run i, c, V, exc⟩ no) →
          Il.last f' ⟨.run i', c, V', exc'⟩ B'.last = .test q' (enter f' ⟨.run i', c, V', exc'⟩ yes) (enter f' ⟨.run i', c, V', exc'⟩ no) → q.holds = q'.holds →
          target l known yes = true → target l known no = true → Go lay U f f' h₁ h₂ j y ⟨.run i, c, V, exc⟩ a ⟨.run i', c, V', exc'⟩ b := fun e₁ e₂ eq hy hn => by
        refine .left (run_test (s₁.trans e₁)) fun j' hj' => .right (N := 0) (fun _ _ => run_test (s₂.trans e₂)) ?_
        rw [← eq]
        split
        · exact .enters hs t Ry hy fun W W' R' => on _ _ _ _ hy hj' R'
        · exact .enters hs t Ry hn fun W W' R' => on _ _ _ _ hn hj' R'
      unfold goes at hg
      split at hg
      · next T T' eq₁ eq₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq] at hg
        obtain ⟨rfl, hT⟩ := hg
        refine .left (run_next (s₁.trans (by rw [eq₁]; rfl))) fun j' hj' => .right (N := 0) (fun _ _ => run_next (s₂.trans (by rw [eq₂]; rfl))) ?_
        exact .enters hs t Ry hT fun W W' R' => on _ _ _ _ hT hj' R'
      · next q yes no q' yes' no' eq₁ eq₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at hg
        obtain ⟨⟨⟨⟨⟨rfl, rfl⟩, rfl⟩, hy⟩, hn⟩, hq⟩ := hg
        exact ends (q := .truthy (val V q)) (q' := .truthy (val V' q)) (by rw [eq₁]; rfl) (by rw [eq₂]; rfl) (Renaming.same_boolean (Ry.same _ hq)) hy hn
      · next q yes no q' yes' no' eq₁ eq₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at hg
        obtain ⟨⟨⟨⟨⟨rfl, rfl⟩, rfl⟩, hy⟩, hn⟩, hq⟩ := hg
        exact ends (q := .nullish (val V q)) (q' := .nullish (val V' q)) (by rw [eq₁]; rfl) (by rw [eq₂]; rfl) (Renaming.same_nullish (Ry.same _ hq)) hy hn
      · next q q' eq₁ eq₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at hg
        obtain ⟨rfl, hq⟩ := hg
        rw [eq₁] at s₁; rw [eq₂] at s₂
        refine .ends (v := .ok (val V q)) (v' := .ok (val V' q)) ?_ (fun n => ?_) (Ry.same _ hq) gy
        · have e : (machine f).step ⟨.run i, c, V, exc⟩ = .ret (val V q) := s₁
          simp only [Machine.run1, e]
        · have e : (machine f').step ⟨.run i', c, V', exc'⟩ = .ret (val V' q) := s₂
          simp only [Machine.run1, e]
      · next q q' eq₁ eq₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at hg
        obtain ⟨rfl, hq⟩ := hg
        refine .left (run_next (s₁.trans (by rw [eq₁]; rfl))) fun j' hj' => .right (N := 0) (fun _ _ => run_next (s₂.trans (by rw [eq₂]; rfl))) ?_
        obtain ⟨hm, hk⟩ := body_more _ e
        exact throws j' (by omega) y _ _ _ _ _ _ a b gy (Ry.fewer hm hk) (Ry.same _ hq)
      · cases hg

/-! ## A call -/

theorem all_getD {π : Renaming} : ∀ {vs vs' : List Value}, π.all vs vs' → ∀ i, π.same (vs.getD i (lit .undef)) (vs'.getD i (lit .undef))
  | [], [], _, _ => rfl
  | _ :: _, _ :: _, h, 0 => h.1
  | v :: vs, v' :: vs', h, i + 1 => by simpa only [List.getD_cons_succ] using all_getD h.2 i

theorem all_map {π : Renaming} {g g' : Nat → Value} (h : ∀ i, π.same (g i) (g' i)) : ∀ is : List Nat, π.all (is.map g) (is.map g')
  | [] => trivial
  | i :: is => ⟨h i, all_map h is⟩

theorem val_blank (n r : Nat) : val (Array.replicate n (lit .undef : Value)) r = lit .undef := by
  unfold val
  rw [Array.getElem?_replicate]
  split <;> rfl

theorem two_more (vs : List Value) (v w : Value) (n : Nat) :
    (List.range (n + 2)).map (fun i => (v :: w :: vs).getD i (lit .undef)) = v :: w :: (List.range n).map fun i => vs.getD i (lit .undef) := by
  simp [List.range_succ_eq_map, List.map_map, Function.comp_def]

/-- As a call begins -/
theorem Regs.begin (t : Sound l) {m : Nat} (ne : l.env ≠ m) (le : l.env < l.values) (lm : m < l.values) (hm : l.top = true ∨ m = l.given) (hh : ¬(l.hidden m = true ∧ l.top = true))
    {v γ v' μ : Value} (sc : Scopes lay x l v γ v' μ) :
    Regs lay x g₀ l l.own.isNone [] (((Array.replicate l.values (lit Value.undef)).setIfInBounds l.env v).setIfInBounds m γ)
      (((Array.replicate l.values (lit Value.undef)).setIfInBounds l.env v').setIfInBounds m μ) (lit .undef) (lit .undef) := by
  have at_ : ∀ (v γ : Value) r, val (((Array.replicate l.values (lit Value.undef)).setIfInBounds l.env v).setIfInBounds m γ) r = if r = m then γ else if r = l.env then v else lit .undef := by
    intro v γ r
    rw [val_set, val_set, val_blank]
    simp only [Array.size_setIfInBounds, Array.size_replicate, le, lm, and_true]
  have given : l.top = false → m = l.given := fun h => hm.resolve_left (by rw [h]; exact Bool.false_ne_true)
  refine ⟨by simp, by simp, fun r hr => ?_, rfl, ?_, ?_, fun r h => (by cases h), fun h o ho => (by rw [ho] at h; cases h)⟩
  · rw [at_, at_]
    split
    · next e =>
      subst e
      cases ht : l.top with
      | true => exact (sc.top ht).2
      | false => rw [given ht] at hr; simp [Layout.hidden, ht] at hr
    · split
      · next e =>
        subst e
        cases hs : l.hasScope with
        | true => exact sc.scope hs
        | false => simp [Layout.hidden, hs] at hr
      · exact rfl
  · cases ht : l.top with
    | true =>
      rw [(t.top ht).1]
      refine ⟨_, rfl, ?_⟩
      rw [at_, at_]
      split
      · exact (sc.top ht).2
      · split
        · exact (sc.top ht).1
        · exact rfl
    | false =>
      rw [at_, at_, ite_eq_left (given ht).symm, ite_eq_left (given ht).symm]
      exact sc.around ht
  · cases ht : l.top with
    | true => intro q hq; rw [(t.top ht).2] at hq; cases hq
    | false =>
      rw [at_, at_, ite_eq_left (given ht).symm, ite_eq_right ne, ite_eq_left rfl]
      exact sc.fits

/-- A function that `erases` accepts -/
theorem erases_ok (H : Hosts lay U h₁ h₂) (hl : lay g₀ = some l) (h : erases lay l f f' = true) (k : Nat) (gd : Good lay U x a b)
    {v γ v' μ this this' : Value} {args args' : List Value} (sc : Scopes lay x l v γ v' μ) (st : x.names.ren.same this this') (sa : x.names.ren.all args args') :
    Go lay U f f' h₁ h₂ k x (Il.start f (Il.passed f [v, γ] this args)) a (Il.start f' (Il.passed f' [v', μ] this' args')) b := by
  simp only [erases, Bool.and_eq_true, decide_eq_true_eq, List.isEmpty_iff, List.all_eq_true, List.mem_range] at h
  obtain ⟨⟨⟨⟨⟨⟨⟨⟨⟨hsound, hthis⟩, hv⟩, hv'⟩, hpar⟩, hsz⟩, _⟩, hp⟩, hbeg⟩, hall⟩ := h
  have t := sound_ok hsound
  have hs : Blocks lay f f' l := ⟨hsz, fun k x y ex ey => by have := hall k (got ex); simpa only [ex, ey] using this⟩
  split at hp
  · next e m rest ep =>
    simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.or_eq_true, List.all_eq_true, Bool.not_eq_true', ne_eq] at hp
    obtain ⟨⟨⟨⟨⟨⟨rfl, ne⟩, le⟩, lm⟩, hm⟩, hh⟩, hr⟩ := hp
    refine blocks_ok H t hl hs k x a b 0 _ _ _ _ gd ?_
    rw [hbeg]
    simp only [ne_eq, not_true_eq_false, decide_false, Bool.false_or, Il.passed, ← hthis, ← hpar, ep, hv, hv', List.length_cons, List.cons_append, List.nil_append, two_more, setAll]
    refine Regs.sets t (fun r m => (hr r m).1) (all_map (all_getD ?_) _) (Regs.begin t ne le lm hm (fun h => ?_) sc)
    · split
      · exact ⟨st, sa⟩
      · exact sa
    · rw [Bool.and_eq_false_iff] at hh
      rcases hh with hh | hh
      · rw [h.1] at hh; cases hh
      · rw [h.2] at hh; cases hh
  · cases hp

/-! ## Programs -/

/-- Each function of the program is accepted. -/
def Literal (lay : Nat → Option Layout) (ils₁ ils₂ : Nat → Option Il.Func) : Prop :=
  ∀ g a, ils₁ g = some a → ∃ b l, ils₂ g = some b ∧ lay g = some l ∧ erases lay l a b = true

/-- A call of `g` with the scopes, with calls in it at most `k` deep -/
def ran (P : Platform W) (code : Nat → Option (Platform.Coded (I Value))) (k g : Nat) (scope : List Value) (this : Value) (args : List Value) : M (St W) Value := fun s =>
  match code g with
  | none => none
  | some c => c.machine.run (P.host (P.callOf code k) k) k (c.start scope this args) s

theorem callOf_ran {code : Nat → Option (Platform.Coded (I Value))} {k i : Nat} {this : Value} {args : List Value} {s : St W} {m : Made} (h : s.world.made[i]? = some m) :
    P.callOf code (k + 1) i this args s = ran P code k m.code m.scope this args s := by
  simp only [Platform.callOf, h, ran]
  cases code m.code <;> rfl

theorem host_like (C : (between lay U).Calls call₁ call₂) (code₂ : Nat → Platform.CodeOf W) (k : Nat) :
    HostLike (between lay U).likeness (P.host call₁ k) (fun n => P.realHost (code₂ n) (call₂ n) n) :=
  have h := (between lay U).like_host C (fun _ _ _ _ _ => none) code₂ k
  { toPrimitive := h.toPrimitive, instanceOf := h.instanceOf, has := h.has, fail := h.fail
    perform := fun x op args args' n s => by
      have := h.perform x op args args' n s
      cases op <;> first | exact this | cases n }

theorem runs {ils₁ ils₂ : Nat → Option Il.Func} (D : Literal lay ils₁ ils₂) (k : Nat) :
    ∀ {x a b g l v γ v' μ this this' args args'}, Good lay U x a b → lay g = some l → Scopes lay x l v γ v' μ → x.names.ren.same this this' → x.names.ren.all args args' →
      Does lay U x (ran P (compiledCode ils₁) k g [v, γ] this args) a (fun n => P.codeOf (compiledCode ils₂) n g [v', μ] this' args') b := by
  induction k using Nat.strongRecOn with
  | _ k ih =>
    intro x a b g l v γ v' μ this this' args args' gd hl sc st sa r a' e
    -- The calls in it
    have calls : (between lay U).Calls (P.callOf (compiledCode ils₁) k) (P.realCall (compiledCode ils₂)) := by
      intro y i i' this this' args args' hi st sa a b gy r a' e
      cases k with
      | zero => cases e
      | succ k =>
        obtain ⟨c, l, v, γ, v', μ, e₁, e₂, hl, sc⟩ := gy.fns i i' hi
        rw [callOf_ran e₁] at e
        obtain ⟨z, r', b', N, p, q, g, m⟩ := ih k (Nat.lt_succ_self k) gy hl sc st sa r a' e
        exact ⟨z, r', b', N, fun n hn => by simp only [Platform.realCall, e₂]; exact p n hn, q, g, m⟩
    have H : Hosts lay U (P.host (P.callOf (compiledCode ils₁) k) k) (fun n => P.realHost (P.codeOf (compiledCode ils₂) n) (P.realCall (compiledCode ils₂) n) n) := by
      refine ⟨host_like calls _ k, ⟨fun _ _ => rfl, fun _ _ => rfl⟩, fun n => ⟨fun _ _ => rfl, fun _ _ => rfl⟩, ?_⟩
      intro y a b g l v γ v' μ o i this args this' args' gy hl md is sc st sa r a' e
      have e : P.run (P.callOf (compiledCode ils₁) k) k (P.ask (.perform .call (.obj o true :: this :: args))) a = some (r, a') := by
        have : perform (P.host (P.callOf (compiledCode ils₁) k) k) (.host .call) (.obj o true :: this :: args) =
          P.run (P.callOf (compiledCode ils₁) k) k (P.ask (.perform .call (.obj o true :: this :: args))) := then_pure _
        rwa [this] at e
      obtain ⟨kk, m₁, m₂⟩ := U.call this args is
      cases k with
      | zero => cases e
      | succ k =>
        simp only [Platform.run, m₁] at e
        rw [show a.now a.world.rest = a from rfl, callOf_ran (by rw [← gy.made]; exact md)] at e
        cases q : ran P (compiledCode ils₁) k g [v, γ] this args a with
        | none => rw [q] at e; cases e
        | some z =>
          obtain ⟨r₁, a₁⟩ := z
          rw [q] at e
          cases k with
          | zero => cases e
          | succ k =>
            simp only [Platform.run, m₂] at e
            cases e
            obtain ⟨z, r', b', N, p, q, g', m⟩ := ih (k + 1) (Nat.lt_succ_self _) gy hl sc st sa _ _ q
            refine ⟨z, r', b', N, fun n hn => ?_, q, g', m⟩
            have : perform (P.realHost (P.codeOf (compiledCode ils₂) n) (P.realCall (compiledCode ils₂) n) n) (.host (.direct g)) (v' :: μ :: this' :: args') =
              P.codeOf (compiledCode ils₂) n g [v', μ] this' args' := then_pure _
            simp only [this]
            exact p n hn
    cases hf : ils₁ g with
    | none => simp only [ran, compiledCode, hf] at e; cases e
    | some f =>
      obtain ⟨f', l', hf', hl', he⟩ := D g f hf
      rw [hl] at hl'; cases hl'
      simp only [ran, compiledCode, hf, Option.map_some] at e
      obtain ⟨y, r', b', N, p, q, g', m⟩ := erases_ok H hl he k gd sc st sa r a' e
      refine ⟨y, r', b', N + 1, fun n hn => ?_, q, g', m⟩
      obtain ⟨n, rfl⟩ : ∃ z, n = z + 1 := ⟨n - 1, by omega⟩
      simp only [Platform.codeOf_succ, compiledCode, hf', Option.map_some]
      exact p n (by omega) n (by omega)

end

end Js.Erase

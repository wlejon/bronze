/-
The machines of the two readings of a function, side by side: where the first
comes to an end, so does the second, and alike (`Go`). Here are the ways to
take a step in one or in both, and the instructions that both have the same.
-/
import Js.Registers
namespace Js.Erase
open Il

section
variable {W : Type} {P : Platform W} {lay : Nat → Option Layout} {U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true}

/-- What an operation of the first comes to, one of the second does with enough, alike. -/
def Does (lay : Nat → Option Layout) (U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true) (x : Known) (m₁ : M (St W) Value)
    (a : St W) (m₂ : Nat → M (St W) Value) (b : St W) : Prop :=
  ∀ r a', m₁ a = some (r, a') → ∃ y r' b' N, (∀ n, N ≤ n → m₂ n b = some (r', b')) ∧ LikeRes y.names.ren.same y.names.ren r r' ∧ Good lay U y a' b' ∧ x.Le y

variable (lay U) (f f' : Func) (h₁ : Host (St W)) (h₂ : Nat → Host (St W))

def Go (k : Nat) (x : Known) (s : I Value) (a : St W) (s' : I Value) (b : St W) : Prop :=
  ∀ r a', (machine f).run h₁ k s a = some (r, a') → ∃ y r' b' N, (∀ n, N ≤ n → ∀ m, N ≤ m → (machine f').run (h₂ n) m s' b = some (r', b')) ∧
    LikeRes y.names.ren.same y.names.ren r r' ∧ Good lay U y a' b' ∧ x.Le y

variable {lay U f f' h₁ h₂} {k : Nat} {x y : Known} {s s' t t' : I Value} {a b w w' : St W}

theorem Go.grow (l : x.Le y) (h : Go lay U f f' h₁ h₂ k y s a s' b) : Go lay U f f' h₁ h₂ k x s a s' b := fun r a' e =>
  let ⟨z, r', b', N, p, q, g, m⟩ := h r a' e; ⟨z, r', b', N, p, q, g, l.trans m⟩

theorem Go.left (e : (machine f).run1 h₁ s a = .on t w) (h : ∀ j, j < k → Go lay U f f' h₁ h₂ j x t w s' b) : Go lay U f f' h₁ h₂ k x s a s' b := by
  intro r a' q
  cases k with
  | zero => cases q
  | succ k => simp only [Machine.run, e] at q; exact h k (Nat.lt_succ_self k) r a' q

theorem Go.stuck (e : (machine f).run1 h₁ s a = .hangs) : Go lay U f f' h₁ h₂ k x s a s' b := by
  intro r a' q
  cases k with
  | zero => cases q
  | succ k => simp only [Machine.run, e] at q; cases q

theorem Go.right {N : Nat} (e : ∀ n, N ≤ n → (machine f').run1 (h₂ n) s' b = .on t' w') (h : Go lay U f f' h₁ h₂ k x s a t' w') :
    Go lay U f f' h₁ h₂ k x s a s' b := by
  intro r a' q
  obtain ⟨y, r', b', K, p, l, g, m⟩ := h r a' q
  refine ⟨y, r', b', N + K + 1, fun n i m j => ?_, l, g, m⟩
  obtain ⟨m, rfl⟩ : ∃ z, m = z + 1 := ⟨m - 1, by omega⟩
  simp only [Machine.run, e n (by omega)]
  exact p n (by omega) m (by omega)

theorem Go.ends {v v' : Res Value} (e : (machine f).run1 h₁ s a = .ends v a) (e' : ∀ n, (machine f').run1 (h₂ n) s' b = .ends v' b)
    (l : LikeRes x.names.ren.same x.names.ren v v') (g : Good lay U x a b) : Go lay U f f' h₁ h₂ k x s a s' b := by
  intro r a' q
  cases k with
  | zero => cases q
  | succ k =>
    simp only [Machine.run, e] at q; cases q
    refine ⟨x, v', b, 1, fun n _ m j => ?_, l, g, .refl _⟩
    obtain ⟨m, rfl⟩ : ∃ z, m = z + 1 := ⟨m - 1, by omega⟩
    simp only [Machine.run, e' n]

theorem run_next {f : Func} {h : Host (St W)} {s t : I Value} {a : St W} (e : Il.step f s = .next t) : (machine f).run1 h s a = .on t a := by
  have e : (machine f).step s = .next t := e
  simp only [Machine.run1, e]

theorem run_perform {f : Func} {h : Host (St W)} {s t : I Value} {a : St W} {o : Op} {args : List Value} (e : Il.step f s = .op o args t) :
    (machine f).run1 h s a = match perform h o args a with
      | none => .hangs
      | some (.ok v, w) => .on ((machine f).deliver t v) w
      | some (.thr v, w) => .on ((machine f).raise t v) w := by
  have e : (machine f).step s = .op o args t := e
  simp only [Machine.run1, e]
  cases perform h o args a with
  | none => rfl
  | some q => obtain ⟨r, w⟩ := q; cases r <;> rfl

theorem run_alloc {f : Func} {h : Host (St W)} {s t : I Value} {a : St W} {p : Value} {cells : List (Key × Cell Value)} (e : Il.step f s = .alloc p cells t) :
    (machine f).run1 h s a = .on ((machine f).deliver t (.record a.records.size)) { a with records := a.records.push ⟨p, cells⟩ } := by
  have e : (machine f).step s = .alloc p cells t := e
  simp only [Machine.run1, e]

theorem like_undefs (π : Renaming) (k : Key) : ∀ ks : List Nat,
    CellLike π (cellOf (ks.map fun k => (Key.slot k, (⟨some (lit .undef), false⟩ : Cell Value))) k) (cellOf (ks.map fun k => (Key.slot k, (⟨some (lit .undef), false⟩ : Cell Value))) k)
  | [] => trivial
  | j :: js => by
    simp only [List.map_cons, cellOf]
    split
    · exact ⟨rfl, rfl⟩
    · exact like_undefs π k js

/-- Both do an operation, and go on with what it gives or throws. -/
theorem Go.op {o o' : Op} {args args' : List Value} (e : Il.step f s = .op o args t) (e' : Il.step f' s' = .op o' args' t')
    (d : Does lay U x (perform h₁ o args) a (fun n => perform (h₂ n) o' args') b)
    (on : ∀ j, j < k → ∀ y v v' w w', x.Le y → Good lay U y w w' → y.names.ren.same v v' →
      Go lay U f f' h₁ h₂ j y ((machine f).deliver t v) w ((machine f').deliver t' v') w' ∧
      Go lay U f f' h₁ h₂ j y ((machine f).raise t v) w ((machine f').raise t' v') w') : Go lay U f f' h₁ h₂ k x s a s' b := by
  cases p : perform h₁ o args a with
  | none => exact .stuck (by rw [run_perform e, p])
  | some q =>
    obtain ⟨r, a₁⟩ := q
    obtain ⟨y, r', b₁, N, z, l, g, m⟩ := d r a₁ p
    cases r with
    | ok v => cases r' with
      | thr _ => exact l.elim
      | ok v' =>
        refine .left (t := (machine f).deliver t v) (w := a₁) (by rw [run_perform e, p]) fun j hj => ?_
        refine .right (N := N) (t' := (machine f').deliver t' v') (w' := b₁) (fun n i => by rw [run_perform e']; have := z n i; simp only at this; rw [this]) ?_
        exact (on j hj y v v' a₁ b₁ m g l).1.grow m
    | thr v => cases r' with
      | ok _ => exact l.elim
      | thr v' =>
        refine .left (t := (machine f).raise t v) (w := a₁) (by rw [run_perform e, p]) fun j hj => ?_
        refine .right (N := N) (t' := (machine f').raise t' v') (w' := b₁) (fun n i => by rw [run_perform e']; have := z n i; simp only at this; rw [this]) ?_
        exact (on j hj y v v' a₁ b₁ m g l).2.grow m

/-- An operation that is given no scopes does alike what is alike. -/
theorem does_perform (H : HostLike (between lay U).likeness h₁ h₂) (g : Good lay U x a b) {o : Op} (n : o.ofScopes = false) {args args' : List Value}
    (h : x.names.ren.all args args') : Does lay U x (perform h₁ o args) a (fun n => perform (h₂ n) o args') b := fun r a' e =>
  let ⟨y, r', b', N, p, q, g', m⟩ := like_perform H (x := x) o n h a b g r a' e
  ⟨y, r', b', N, p, q, g', m⟩

/-! ## One step of a machine -/

section
variable {B B' : Block} {c c' i i' : Nat} {vals vals' : Array Value} {exc exc' : Value} (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B')

theorem step_ins {f : Func} {B : Block} (hb : f.blocks[c]? = some B) {q : Ins} (hq : B.body[i]? = some q) :
    Il.step f ⟨.run i, c, vals, exc⟩ = Il.ins ⟨.run i, c, vals, exc⟩ (i + 1) q := by simp only [Il.step, hb, hq]

/-- The value is written, and the next instruction is come to. -/
theorem Go.values {v v' : Value} {d d' : Nat}
    (h : ∀ j, j < k → Go lay U f f' h₁ h₂ j x ⟨.run i, c, vals.setIfInBounds d v, exc⟩ a ⟨.run i', c, vals'.setIfInBounds d' v', exc'⟩ b) :
    Go lay U f f' h₁ h₂ k x ⟨.value v d i, c, vals, exc⟩ a ⟨.value v' d' i', c, vals', exc'⟩ b :=
  .left rfl fun j hj => .right (N := 0) (fun _ _ => rfl) (h j hj)

theorem same_record {π : Renaming} {i : Nat} {v' : Value} (h : π.same (.record i) v') : ∃ j, v' = .record j ∧ π.rec_ i j := by
  cases v' <;> first | exact h.elim | exact ⟨_, rfl, h⟩

theorem Good.parent {π : Known} {a b : St W} (g : Good lay U π a b) {i j : Nat} (h : π.names.ren.rec_ i j) :
    ∃ r r', a.records[i]? = some r ∧ b.records[j]? = some r' ∧ π.names.ren.same r.parent r'.parent ∧ π.par i = some r.parent := by
  obtain ⟨r, r', e, e', l⟩ := g.recs i j h
  exact ⟨r, r', e, e', l.1, by rw [g.par, e]; rfl⟩

/-- Both go out as many records from two that are the same. -/
theorem Go.walks (g : Good lay U x a b) {slot : Nat} {u u' : Use Value} : ∀ (n : Nat) {k : Nat} {v v' : Value}, x.names.ren.same v v' →
    (∀ j, j ≤ k → ∀ v v', x.names.ren.same v v' → Go lay U f f' h₁ h₂ j x ⟨.walk v 0 slot u i, c, vals, exc⟩ a ⟨.walk v' 0 slot u' i', c', vals', exc'⟩ b) →
    Go lay U f f' h₁ h₂ k x ⟨.walk v n slot u i, c, vals, exc⟩ a ⟨.walk v' n slot u' i', c', vals', exc'⟩ b
  | 0, k, v, v', h, on => on k (Nat.le_refl k) v v' h
  | n + 1, k, v, v', h, on => by
    cases v with
    | record q =>
      obtain ⟨j, rfl, h⟩ := same_record h
      obtain ⟨r, r', e, e', p, _⟩ := g.parent h
      refine .left (t := ⟨.walk r.parent n slot u i, c, vals, exc⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, e]) fun j hj => ?_
      refine .right (N := 0) (t' := ⟨.walk r'.parent n slot u' i', c', vals', exc'⟩) (w' := b) (fun _ _ => by simp only [Machine.run1, machine, Il.step, e']) ?_
      exact Go.walks g n p fun i hi => on i (by omega)
    | _ => exact .stuck rfl

/-- The first goes out as many records, to where it is known to come. -/
theorem Go.walk₁ (g : Good lay U x a b) {slot : Nat} {u : Use Value} : ∀ (n : Nat) {k : Nat} {v w : Value}, Walk x.par n v w →
    (∀ j, j ≤ k → Go lay U f f' h₁ h₂ j x ⟨.walk w 0 slot u i, c, vals, exc⟩ a s' b) → Go lay U f f' h₁ h₂ k x ⟨.walk v n slot u i, c, vals, exc⟩ a s' b
  | 0, k, v, w, h, on => by cases h; exact on k (Nat.le_refl k)
  | n + 1, k, .record i₀, w, ⟨p, e, h⟩, on => by
    rw [g.par] at e
    cases q : a.records[i₀]? with
    | none => rw [q] at e; cases e
    | some r =>
      rw [q] at e; cases e
      refine .left (t := ⟨.walk r.parent n slot u i, c, vals, exc⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, q]) fun j hj => ?_
      exact Go.walk₁ g n h fun i hi => on i (by omega)

/-- The second does, from where it is the same. -/
theorem Go.walk₂ (g : Good lay U x a b) {slot : Nat} {u : Use Value} : ∀ (n : Nat) {v v' w : Value}, Walk x.par n v w → x.names.ren.same v v' →
    (∀ w', x.names.ren.same w w' → Go lay U f f' h₁ h₂ k x s a ⟨.walk w' 0 slot u i', c', vals', exc'⟩ b) →
    Go lay U f f' h₁ h₂ k x s a ⟨.walk v' n slot u i', c', vals', exc'⟩ b
  | 0, v, v', w, h, e, on => by cases h; exact on v' e
  | n + 1, .record i, v', w, ⟨p, e, h⟩, q, on => by
    obtain ⟨j, rfl, q⟩ := same_record q
    obtain ⟨r, r', _, e', l, m⟩ := g.parent q
    have : p = r.parent := Option.some.inj (e.symm.trans m)
    subst this
    refine .right (N := 0) (t' := ⟨.walk r'.parent n slot u i', c', vals', exc'⟩) (w' := b) (fun _ _ => by simp only [Machine.run1, machine, Il.step, e']) ?_
    exact Go.walk₂ g n h l on

end

/-! ## What comes after some instructions of a block -/

variable (lay U f f' h₁ h₂)

/-- What is left to show of a function at the block `c`: that the two go on alike from the instructions `i` and `i'`, with whatever is in the registers as
long as `Regs` holds, and that they do where something was thrown -/
structure On (k g : Nat) (l : Layout) (c i i' : Nat) (made : Bool) (known : List Nat) (x : Known) (exc exc' : Value) (made₂ : Bool) (known₂ : List Nat) : Prop where
  goes : ∀ j, j < k → ∀ y vals vals' a b, x.Le y → Good lay U y a b → Regs lay y g l made₂ known₂ vals vals' exc exc' →
    Go lay U f f' h₁ h₂ j y ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b
  throws : ∀ j, j < k → ∀ y vals vals' v v' a b, x.Le y → Good lay U y a b → Regs lay y g l made known vals vals' exc exc' → y.names.ren.same v v' →
    Go lay U f f' h₁ h₂ j y ⟨.thrown v, c, vals, exc⟩ a ⟨.thrown v', c, vals', exc'⟩ b

variable {lay U f f' h₁ h₂}
variable {g : Nat} {l : Layout} {c i i' : Nat} {made : Bool} {known : List Nat} {exc exc' : Value} {vals vals' : Array Value} {B B' : Block}

theorem lt_trans' {i j k : Nat} (a : i < j) (b : j < k) : i < k := Nat.lt_trans a b

/-- A throw of the language's own -/
theorem Go.raises (H : HostLike (between lay U).likeness h₁ h₂) (gd : Good lay U x a b) {kind : ErrorKind} {m : String}
    (T : ∀ j, j < k → ∀ y v v' w w', x.Le y → Good lay U y w w' → y.names.ren.same v v' →
      Go lay U f f' h₁ h₂ j y ⟨.thrown v, c, vals, exc⟩ w ⟨.thrown v', c, vals', exc'⟩ w') :
    Go lay U f f' h₁ h₂ k x ⟨.raise kind m, c, vals, exc⟩ a ⟨.raise kind m, c, vals', exc'⟩ b :=
  .op rfl rfl (does_perform H gd rfl trivial) fun j hj y v v' w w' le g' q => ⟨.stuck rfl, T j hj y v v' w w' le g' q⟩

theorem of_if {α : Type} {b : Bool} {p q : α} (h : (if b = true then some p else none) = some q) : b = true ∧ some p = some q := by
  cases b with
  | true => exact ⟨rfl, h⟩
  | false => cases h

/-- An instruction that the two have the same. `known₂` is what is known after it. -/
theorem same_ok (H : HostLike (between lay U).likeness h₁ h₂) (t : Sound l) (gd : Good lay U x a b)
    (R : Regs lay x g l made known vals vals' exc exc') (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B')
    {q q' : Ins} {as bs : List Ins} (hq : B.body[i]? = some q) (hq' : B'.body[i']? = some q') {made₂ : Bool} {known₂ : List Nat} {n m : Nat}
    (h : same l made known (q :: as) (q' :: bs) = some (made₂, known₂, n, m))
    (K : On lay U f f' h₁ h₂ k g l c (i + n) (i' + m) made known x exc exc' made₂ known₂) :
    Go lay U f f' h₁ h₂ k x ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  simp only [same] at h
  split at h
  · cases h
  next no =>
  simp only [Bool.or_eq_true, decide_eq_true_eq, not_or, ne_eq, Decidable.not_not, Bool.not_eq_true] at no
  obtain ⟨⟨⟨rfl, ns⟩, lt_⟩, rd⟩ := no
  have s₁ := step_ins (vals := vals) (exc := exc) hb hq
  have s₂ := step_ins (vals := vals') (exc := exc') hb' hq'
  have L : ∀ {t}, Il.ins ⟨.run i, c, vals, exc⟩ (i + 1) q = .next t → (machine f).run1 h₁ ⟨.run i, c, vals, exc⟩ a = .on t a := fun e =>
    run_next (s₁.trans e)
  have L' : ∀ {t}, Il.ins ⟨.run i', c, vals', exc'⟩ (i' + 1) q = .next t → ∀ n, 0 ≤ n → (machine f').run1 (h₂ n) ⟨.run i', c, vals', exc'⟩ b = .on t b := fun e _ _ =>
    run_next (s₂.trans e)
  have still : some (made, known, 1, 1) = some (made₂, known₂, n, m) → ∀ j, j < k → ∀ y a b, x.Le y → Good lay U y a b →
      Go lay U f f' h₁ h₂ j y ⟨.run (i + 1), c, vals, exc⟩ a ⟨.run (i' + 1), c, vals', exc'⟩ b := fun e j hj y a b le g' => by
    cases e; exact K.goes j hj y _ _ _ _ le g' (R.grows le)
  have done : ∀ {d}, (if l.free d = true then some (made, known, 1, 1) else none) = some (made₂, known₂, n, m) → ∀ j, j < k → ∀ y v v' a b, x.Le y → Good lay U y a b →
      y.names.ren.same v v' → Go lay U f f' h₁ h₂ j y ⟨.value v d (i + 1), c, vals, exc⟩ a ⟨.value v' d (i' + 1), c, vals', exc'⟩ b := fun h j hj y v v' a b le g' s => by
    obtain ⟨fr, e⟩ := of_if h
    cases e; exact .values fun j' hj' => K.goes j' (lt_trans' hj' hj) y _ _ _ _ le g' ((R.grows le).write t fr s)
  have throws := K.throws
  cases q with
  | envCreate d p slots =>
      obtain ⟨ok, e⟩ := of_if h
      cases e
      simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true', Bool.or_eq_true, List.all_eq_true, List.contains_eq_mem, decide_eq_false_iff_not, ne_eq] at ok
      obtain ⟨⟨⟨⟨⟨lt, hid⟩, env⟩, dp⟩, ju⟩, st⟩ := ok
      have hp : l.hidden p = false := by simpa [reads] using rd
      obtain ⟨y, le, rc, pr, g'⟩ := gd.alloc (R.same p hp) (cells := (List.range slots).map fun k => (.slot k, ⟨some (lit .undef), false⟩))
        (cells' := (List.range slots).map fun k => (.slot k, ⟨some (lit .undef), false⟩)) (fun k => like_undefs _ k _)
      refine .left (t := ⟨.value (.record a.records.size) d (i + 1), c, vals, exc⟩) (w := _) (run_alloc s₁) fun j hj => ?_
      refine .right (N := 0) (t' := ⟨.value (.record b.records.size) d (i' + 1), c, vals', exc'⟩) (w' := _) (fun _ _ => run_alloc s₂) ?_
      refine Go.grow le (.values fun j' hj' => K.goes j' (lt_trans' hj' hj) y _ _ _ _ le g' ?_)
      exact (R.grows le).record t lt hid env ju (st.imp id fun st => ⟨st.1.1, fun r b n hu e m => (st.2 _ hu).elim (fun h => h e) fun h => h m⟩) rc pr
  | envSet e depth slot v =>
        simp only [reads, List.any_cons, List.any_nil, Bool.or_false, Bool.or_eq_false_iff] at rd
        refine .left (L rfl) fun j hj => .right (L' rfl) (.walks gd depth (R.same e rd.1) fun j' hj' w w' sw => ?_)
        cases w with
        | record r =>
          obtain ⟨r', rfl, rr⟩ := same_record sw
          refine .left rfl fun j₂ hj₂ => .right (N := 0) (fun _ _ => rfl) (still h j₂ (by omega) x _ _ (.refl _) ?_)
          exact gd.write rr (.slot slot) (o := some _) (o' := some _) (R.same v rd.2)
        | _ =>
          cases w' <;> first | exact sw.elim | skip
          all_goals exact .left rfl fun j₂ hj₂ => .right (N := 0) (fun _ _ => rfl) (still h j₂ (by omega) x _ _ (.refl _) gd)
  | envBlank e depth slot =>
        simp only [reads, List.any_cons, List.any_nil, Bool.or_false] at rd
        refine .left (L rfl) fun j hj => .right (L' rfl) (.walks gd depth (R.same e rd) fun j' hj' w w' sw => ?_)
        cases w with
        | record r =>
          obtain ⟨r', rfl, rr⟩ := same_record sw
          refine .left rfl fun j₂ hj₂ => .right (N := 0) (fun _ _ => rfl) (still h j₂ (by omega) x _ _ (.refl _) ?_)
          exact gd.write rr (.slot slot) (o := none) (o' := none) trivial
        | _ => exact .stuck rfl
  | const d v =>
          refine .left (L rfl) fun j hj => .right (L' rfl) (done h j hj x _ _ _ _ (.refl _) gd ?_)
          simp only [literal, Bool.not_eq_false', Bool.and_eq_true, decide_eq_true_eq] at lt_
          exact Renaming.same_lit v lt_.1 lt_.2
  | move d e =>
          simp only [reads, List.any_cons, List.any_nil, Bool.or_false] at rd
          exact .left (L rfl) fun j hj => .right (L' rfl) (done h j hj x _ _ _ _ (.refl _) gd (R.same e rd))
  | take d => exact .left (L rfl) fun j hj => .right (L' rfl) (done h j hj x _ _ _ _ (.refl _) gd R.exc)
  | op d o args =>
          have ns': o.ofScopes = false := by
            cases o <;> try rfl
            next o => cases o <;> first | rfl | (simp [scopes] at ns)
          refine .op (s₁.trans rfl) (s₂.trans rfl) (does_perform H gd ns' (R.args rd)) fun j hj y v v' w w' le g' s => ⟨done h j hj y v v' w w' le g' s, ?_⟩
          exact throws j hj y _ _ v v' w w' le g' (R.grows le) s
  | envGet d e depth slot name =>
          simp only [reads, List.any_cons, List.any_nil, Bool.or_false] at rd
          refine .left (L rfl) fun j hj => .right (L' rfl) (.walks gd depth (R.same e rd) fun j' hj' w w' sw => ?_)
          cases w with
          | record r =>
            obtain ⟨r', rfl, rr⟩ := same_record sw
            obtain ⟨q, q', e₁, e₂, like⟩ := gd.recs r r' rr
            have cl := like.2 (.slot slot)
            have none_ : (∀ v cc, cellOf q.cells (.slot slot) ≠ some ⟨some v, cc⟩) → (∀ v cc, cellOf q'.cells (.slot slot) ≠ some ⟨some v, cc⟩) →
                Go lay U f f' h₁ h₂ j' x ⟨.walk (.record r) 0 slot (.get d name) (i + 1), c, vals, exc⟩ a ⟨.walk (.record r') 0 slot (.get d name) (i' + 1), c, vals', exc'⟩ b := by
              intro n₁ n₂
              cases name with
              | none =>
                refine .left (t := ⟨.stuck, c, vals, exc⟩) (w := a) ?_ fun _ _ => .stuck rfl
                simp only [Machine.run1, machine, Il.step, State.cell, e₁, Option.bind_some]
              | some nm =>
                refine .left (t := ⟨.raise .reference (uninitializedMessage nm), c, vals, exc⟩) (w := a) ?_ fun j₂ hj₂ =>
                  .right (N := 0) (t' := ⟨.raise .reference (uninitializedMessage nm), c, vals', exc'⟩) (w' := b) (fun _ _ => ?_)
                    (.raises H gd fun j₃ hj₃ y v v' w w' le g' s => throws j₃ (by omega) y _ _ v v' w w' le g' (R.grows le) s)
                · simp only [Machine.run1, machine, Il.step, State.cell, e₁, Option.bind_some]
                · simp only [Machine.run1, machine, Il.step, State.cell, e₂, Option.bind_some]
            cases c₁ : cellOf q.cells (.slot slot) with
            | none => cases c₂ : cellOf q'.cells (.slot slot) with
              | none => exact none_ (fun v cc hh => by rw [c₁] at hh; cases hh) (fun v cc hh => by rw [c₂] at hh; cases hh)
              | some z => rw [c₁, c₂] at cl; exact cl.elim
            | some z => cases c₂ : cellOf q'.cells (.slot slot) with
              | none => rw [c₁, c₂] at cl; obtain ⟨zv, _⟩ := z; cases zv <;> exact cl.elim
              | some z' =>
                rw [c₁, c₂] at cl
                obtain ⟨zv, zc⟩ := z; obtain ⟨zv', zc'⟩ := z'
                cases zv with
                | none => cases zv' with
                  | some _ => exact cl.elim
                  | none => exact none_ (fun v cc hh => by rw [c₁] at hh; cases hh) (fun v cc hh => by rw [c₂] at hh; cases hh)
                | some zv => cases zv' with
                  | none => exact cl.elim
                  | some zv' =>
                    refine .left (t := ⟨.value zv d (i + 1), c, vals, exc⟩) (w := a) ?_ fun j₂ hj₂ =>
                      .right (N := 0) (t' := ⟨.value zv' d (i' + 1), c, vals', exc'⟩) (w' := b) (fun _ _ => ?_) (done h j₂ (by omega) x _ _ _ _ (.refl _) gd cl.1)
                    · simp only [Machine.run1, machine, Il.step, State.cell, e₁, Option.bind_some, c₁]
                    · simp only [Machine.run1, machine, Il.step, State.cell, e₂, Option.bind_some, c₂]
          | _ => exact .stuck rfl
  | envUp d e depth =>
          simp only [reads, List.any_cons, List.any_nil, Bool.or_false] at rd
          refine .left (L rfl) fun j hj => .right (L' rfl) (.walks gd depth (R.same e rd) fun j' hj' w w' sw => ?_)
          exact .left rfl fun j₂ hj₂ => .right (N := 0) (fun _ _ => rfl) (done h j₂ (by omega) x _ _ _ _ (.refl _) gd sw)

end
end Js.Erase

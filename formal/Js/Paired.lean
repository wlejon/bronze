/-
What `Moves.Now` says of the registers of the two readings (`Rel`), and their
machines side by side: where the first comes to an end, so does the second,
and alike (`Go`).
-/
import Js.Settled
import Js.Erased
namespace Js.Moves
open Il
open Js.Erase (val_set val_set_other run_next run_perform run_alloc step_ins same_record like_undefs At)

variable {W : Type} {P : Platform W}

/-! ## The registers -/

/-- What a fact says -/
def Holds (P : Platform W) (x : Names) (b : St W) (vals vals' : Array Value) : Fact → Prop
  | .callable d => ∃ o, val vals d = .obj o true
  | .fixed o m f => ∃ v, Fixed P b.world.rest (val vals' o) m v ∧ x.ren.same (val vals f) v
  | .blank d => val vals' d = .undef

/-- The things that the first has not made are in the second's registers, and were made of what is there. -/
def Waits (b : St W) (vals' : Array Value) : List Pending → List (Thing × Value) → Prop
  | [], [] => True
  | p :: ps, e :: es => val vals' p.d = e.2 ∧ Is b e.1 p.o (p.args.map (val vals')) ∧ Waits b vals' ps es
  | _, _ => False

structure Rel (P : Platform W) (n : Nat) (x : Names) (b : St W) (s : Now) (es : List (Thing × Value)) (vals vals' : Array Value) (exc exc' : Value) : Prop where
  size : vals.size = n
  size' : vals'.size = n
  same : ∀ r, s.off.contains r = false → x.ren.same (val vals r) (val vals' r)
  exc : x.ren.same exc exc'
  pend : Waits b vals' s.pend es
  facts : ∀ f ∈ s.facts, Holds P x b vals vals' f

section
variable {n : Nat} {x y : Names} {b b' : St W} {s : Now} {es : List (Thing × Value)} {vals vals' : Array Value} {exc exc' : Value}

theorem Holds.later (t : Step P x b y b') : ∀ {f : Fact}, Holds P x b vals vals' f → Holds P y b' vals vals' f
  | .callable _, h => h
  | .fixed _ _ _, ⟨v, h, l⟩ => ⟨v, h.later t.later, t.names.1.same l⟩
  | .blank _, h => h

theorem Waits.later (t : Step P x b y b') : ∀ {ps : List Pending} {es : List (Thing × Value)}, Waits b vals' ps es → Waits b' vals' ps es
  | [], [], _ => trivial
  | _ :: _, _ :: _, ⟨a, c, d⟩ => ⟨a, c.later t, d.later t⟩

theorem Rel.later (R : Rel P n x b s es vals vals' exc exc') (t : Step P x b y b') : Rel P n y b' s es vals vals' exc exc' :=
  ⟨R.size, R.size', fun r h => t.names.1.same (R.same r h), t.names.1.same R.exc, R.pend.later t, fun f h => (R.facts f h).later t⟩

theorem Holds.put {d : Nat} {v v' : Value} : ∀ {f : Fact}, f.of d = false → Holds P x b vals vals' f → Holds P x b (vals.setIfInBounds d v) (vals'.setIfInBounds d v') f
  | .callable e, n, h => by
    simp only [Fact.of, decide_eq_false_iff_not] at n
    simp only [Holds, val_set_other n]; exact h
  | .fixed o m f, n, h => by
    simp only [Fact.of, Bool.or_eq_false_iff, decide_eq_false_iff_not] at n
    simp only [Holds, val_set_other n.1, val_set_other n.2]; exact h
  | .blank e, n, h => by
    simp only [Fact.of, decide_eq_false_iff_not] at n
    simp only [Holds, val_set_other n]; exact h

theorem Waits.put {d : Nat} {v' : Value} : ∀ {ps : List Pending} {es : List (Thing × Value)}, (ps.all fun p => p.d ≠ d && !p.args.contains d) = true → Waits b vals' ps es →
    Waits b (vals'.setIfInBounds d v') ps es
  | [], [], _, _ => trivial
  | p :: ps, _ :: _, n, ⟨a, c, e⟩ => by
    simp only [List.all_cons, Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true', List.contains_eq_mem, decide_eq_false_iff_not, ne_eq] at n
    refine ⟨by rw [val_set_other n.1.1]; exact a, ?_, Waits.put (by simpa only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true', List.contains_eq_mem, decide_eq_false_iff_not, ne_eq] using n.2) e⟩
    have : p.args.map (val (vals'.setIfInBounds d v')) = p.args.map (val vals') := List.map_congr_left fun r m => val_set_other fun e => n.1.2 (e ▸ m)
    rw [this]; exact c

theorem set_self (vals : Array Value) (d : Nat) : vals.setIfInBounds d (val vals d) = vals := by
  apply Array.ext_getElem?
  intro i
  rw [Array.getElem?_setIfInBounds]
  split
  · next e =>
    subst e
    split
    · next q => simp [val, q]
    · next q => simp [q]
  · rfl

theorem not_forgotten {facts : List Fact} {d : Nat} {f : Fact} (h : f ∈ forget facts d) : f ∈ facts ∧ f.of d = false := by
  simpa only [forget, List.mem_filter, Bool.not_eq_true'] using h

theorem kept_off {off : List Nat} {d r : Nat} (n : r ≠ d) (h : (off.filter (· ≠ d)).contains r = false) : off.contains r = false := by
  simp only [List.contains_eq_mem, List.mem_filter, decide_eq_false_iff_not, not_and, decide_eq_true_eq] at h ⊢
  exact fun m => h m n

/-- Each writes `d`, which nothing that is waited for has to do with. -/
theorem Rel.put (R : Rel P n x b s es vals vals' exc exc') {d : Nat} (fr : s.free n d = true) {v v' : Value} {t : Now} (pend : t.pend = s.pend)
    (h : t.off.contains d = false → x.ren.same v v') (off : ∀ r, r ≠ d → t.off.contains r = false → s.off.contains r = false)
    (facts : ∀ f ∈ t.facts, f ∈ s.facts ∧ f.of d = false) :
    Rel P n x b t es (vals.setIfInBounds d v) (vals'.setIfInBounds d v') exc exc' := by
  simp only [Now.free, Bool.and_eq_true, decide_eq_true_eq] at fr
  refine ⟨by rw [Array.size_setIfInBounds]; exact R.size, by rw [Array.size_setIfInBounds]; exact R.size', fun r hr => ?_, R.exc, ?_, fun f m => (R.facts f (facts f m).1).put (facts f m).2⟩
  · by_cases e : r = d
    · subst e
      rw [val_set, val_set, R.size, R.size', ite_eq_left ⟨rfl, fr.1⟩, ite_eq_left ⟨rfl, fr.1⟩]; exact h hr
    · rw [val_set_other e, val_set_other e]; exact R.same r (off r e hr)
  · rw [pend]; exact R.pend.put fr.2

/-- Both write the same. -/
theorem Rel.write (R : Rel P n x b s es vals vals' exc exc') {d : Nat} (fr : s.free n d = true) {v v' : Value} (h : x.ren.same v v') :
    Rel P n x b { s with off := s.off.filter (· ≠ d), facts := forget s.facts d } es (vals.setIfInBounds d v) (vals'.setIfInBounds d v') exc exc' :=
  R.put fr rfl (fun _ => h) (fun _ ne => kept_off ne) fun _ => not_forgotten

/-- One more thing is known. -/
theorem Rel.learn (R : Rel P n x b s es vals vals' exc exc') {fs : List Fact} (h : ∀ f ∈ fs, Holds P x b vals vals' f) :
    Rel P n x b { s with facts := fs ++ s.facts } es vals vals' exc exc' :=
  { R with facts := fun f m => (List.mem_append.1 m).elim (h f) (R.facts f) }

theorem Rel.args (R : Rel P n x b s es vals vals' exc exc') : ∀ {args : List Nat}, args.any s.off.contains = false → x.ren.all (args.map (val vals)) (args.map (val vals'))
  | [], _ => trivial
  | a :: as, h => by
    simp only [List.any_cons, Bool.or_eq_false_iff] at h
    exact ⟨R.same a h.1, R.args h.2⟩

/-- Nothing is waited for, and less is known. -/
theorem Rel.fewer (R : Rel P n x b s es vals vals' exc exc') {hid : List Nat} {facts : List Fact} (o : s.off.all hid.contains = true) (f : facts.all s.facts.contains = true)
    {v v' : Value} (e : x.ren.same v v') : Rel P n x b { off := hid, facts } [] vals vals' v v' := by
  refine ⟨R.size, R.size', fun r h => R.same r ?_, e, trivial, fun g m => R.facts g ?_⟩
  · cases c : s.off.contains r with
    | false => rfl
    | true =>
      have := List.all_eq_true.1 o r (by simpa using c)
      rw [h] at this; cases this
  · simpa using List.all_eq_true.1 f g m

/-- Both write their parameters. -/
theorem Rel.sets {hid : List Nat} {facts : List Fact} : ∀ {ps : List Nat} {vs vs' : List Value} {vals vals' : Array Value},
    (∀ p ∈ ps, p < n ∧ ∀ f ∈ facts, f.of p = false) → x.ren.all vs vs' → Rel P n x b { off := hid, facts } [] vals vals' exc exc' →
    Rel P n x b { off := hid, facts } [] (setAll vals ps vs) (setAll vals' ps vs') exc exc'
  | [], _, _, _, _, _, _, R => R
  | _ :: _, [], [], _, _, _, _, R => R
  | p :: ps, _ :: vs, _ :: vs', _, _, h, a, R =>
    Rel.sets (ps := ps) (vs := vs) (vs' := vs') (fun q m => h q (List.mem_cons_of_mem _ m)) a.2
      (R.put (by simp [Now.free, (h p List.mem_cons_self).1]) rfl (fun _ => a.1) (fun _ _ => id) fun f m => ⟨m, (h p List.mem_cons_self).2 f m⟩)

end

/-! ## The machines -/

section
variable (S : Settled P) (L₀ : List (Thing × Value)) (x₀ : Names) (b₀ : St W) (f f' : Func) (h₁ : Host (St W)) (h₂ : Nat → Host (St W))

/-- Where the first comes to an end from `s`, the second does from `s'`, alike. The whole of it began where the second had `b₀`. -/
def Go (k : Nat) (s : I Value) (a : St W) (s' : I Value) (b : St W) : Prop :=
  ∀ r a', (machine f).run h₁ k s a = some (r, a') → ∃ y r' b' N, (∀ n, N ≤ n → ∀ m, N ≤ m → (machine f').run (h₂ n) m s' b = some (r', b')) ∧
    LikeRes y.ren.same y.ren r r' ∧ Good S L₀ y a' b' ∧ Step P x₀ b₀ y b'

variable {S L₀ x₀ b₀ f f' h₁ h₂} {k : Nat} {x : Names} {s s' t t' : I Value} {a b w w' : St W}

theorem Go.left (e : (machine f).run1 h₁ s a = .on t w) (h : ∀ j, j < k → Go S L₀ x₀ b₀ f f' h₁ h₂ j t w s' b) : Go S L₀ x₀ b₀ f f' h₁ h₂ k s a s' b := by
  intro r a' q
  cases k with
  | zero => cases q
  | succ k => simp only [Machine.run, e] at q; exact h k (Nat.lt_succ_self k) r a' q

theorem Go.stuck (e : (machine f).run1 h₁ s a = .hangs) : Go S L₀ x₀ b₀ f f' h₁ h₂ k s a s' b := by
  intro r a' q
  cases k with
  | zero => cases q
  | succ k => simp only [Machine.run, e] at q; cases q

theorem Go.right {N : Nat} (e : ∀ n, N ≤ n → (machine f').run1 (h₂ n) s' b = .on t' w') (h : Go S L₀ x₀ b₀ f f' h₁ h₂ k s a t' w') :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k s a s' b := by
  intro r a' q
  obtain ⟨y, r', b', K, p, l, g, m⟩ := h r a' q
  refine ⟨y, r', b', N + K + 1, fun n i m j => ?_, l, g, m⟩
  obtain ⟨m, rfl⟩ : ∃ z, m = z + 1 := ⟨m - 1, by omega⟩
  simp only [Machine.run, e n (by omega)]
  exact p n (by omega) m (by omega)

theorem Go.ends {v v' : Res Value} (e : (machine f).run1 h₁ s a = .ends v a) (e' : ∀ n, (machine f').run1 (h₂ n) s' b = .ends v' b)
    (l : LikeRes x.ren.same x.ren v v') (g : Good S L₀ x a b) (t : Step P x₀ b₀ x b) : Go S L₀ x₀ b₀ f f' h₁ h₂ k s a s' b := by
  intro r a' q
  cases k with
  | zero => cases q
  | succ k =>
    simp only [Machine.run, e] at q; cases q
    refine ⟨x, v', b, 1, fun n _ m j => ?_, l, g, t⟩
    obtain ⟨m, rfl⟩ : ∃ z, m = z + 1 := ⟨m - 1, by omega⟩
    simp only [Machine.run, e' n]

/-- What an operation of the first comes to, one of the second does with enough, alike. -/
def Does (S : Settled P) (L : List (Thing × Value)) (x : Names) (m₁ : M (St W) Value) (a : St W) (m₂ : Nat → M (St W) Value) (b : St W) : Prop :=
  ∀ r a', m₁ a = some (r, a') → ∃ y r' b' N, (∀ n, N ≤ n → m₂ n b = some (r', b')) ∧ LikeRes y.ren.same y.ren r r' ∧ Good S L y a' b' ∧ Step P x b y b'

/-- Both do an operation, and go on with what it gives or throws. -/
theorem Go.op {L : List (Thing × Value)} {o o' : Op} {args args' : List Value} (e : Il.step f s = .op o args t) (e' : Il.step f' s' = .op o' args' t')
    (d : Does S L x (perform h₁ o args) a (fun n => perform (h₂ n) o' args') b)
    (on : ∀ j, j < k → ∀ y v v' w w', Good S L y w w' → Step P x b y w' → y.ren.same v v' →
      Go S L₀ x₀ b₀ f f' h₁ h₂ j ((machine f).deliver t v) w ((machine f').deliver t' v') w' ∧
      Go S L₀ x₀ b₀ f f' h₁ h₂ j ((machine f).raise t v) w ((machine f').raise t' v') w') : Go S L₀ x₀ b₀ f f' h₁ h₂ k s a s' b := by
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
        exact (on j hj y v v' a₁ b₁ g m l).1
    | thr v => cases r' with
      | ok _ => exact l.elim
      | thr v' =>
        refine .left (t := (machine f).raise t v) (w := a₁) (by rw [run_perform e, p]) fun j hj => ?_
        refine .right (N := N) (t' := (machine f').raise t' v') (w' := b₁) (fun n i => by rw [run_perform e']; have := z n i; simp only at this; rw [this]) ?_
        exact (on j hj y v v' a₁ b₁ g m l).2

variable {B B' : Block} {c c' i i' : Nat} {vals vals' : Array Value} {exc exc' : Value}

/-- The first writes a value, and comes to its next instruction. -/
theorem Go.value₁ {v : Value} {d : Nat} (h : ∀ j, j < k → Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.run i, c, vals.setIfInBounds d v, exc⟩ a s' b) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.value v d i, c, vals, exc⟩ a s' b := .left rfl h

theorem Go.value₂ {v : Value} {d : Nat} (h : Go S L₀ x₀ b₀ f f' h₁ h₂ k s a ⟨.run i', c, vals'.setIfInBounds d v, exc'⟩ b) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k s a ⟨.value v d i', c, vals', exc'⟩ b := .right (N := 0) (fun _ _ => rfl) h

/-- The first does an operation that gives something. -/
theorem Go.does₁ (hb : f.blocks[c]? = some B) {d : Nat} {o : Op} {args : List Nat} (hq : B.body[i]? = some (.op d o args)) {v : Value} {a' : St W}
    (p : perform h₁ o (args.map (val vals)) a = some (.ok v, a') ∨ perform h₁ o (args.map (val vals)) a = none)
    (h : ∀ j, j < k → Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.run (i + 1), c, vals.setIfInBounds d v, exc⟩ a' s' b) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a s' b := by
  have e := (step_ins (vals := vals) (exc := exc) hb hq).trans (rfl : _ = Req.op o (args.map (val vals)) _)
  rcases p with p | p
  · exact .left (t := ⟨.value v d (i + 1), c, vals, exc⟩) (w := a') (by rw [run_perform e, p]; rfl) fun j hj => .value₁ fun j' hj' => h j' (Nat.lt_trans hj' hj)
  · exact .stuck (by rw [run_perform e, p])

theorem Go.does₂ (hb : f'.blocks[c]? = some B') {d : Nat} {o : Op} {args : List Nat} (hq : B'.body[i']? = some (.op d o args)) {v : Value} {b' : St W} {N : Nat}
    (p : ∀ n, N ≤ n → perform (h₂ n) o (args.map (val vals')) b = some (.ok v, b'))
    (h : Go S L₀ x₀ b₀ f f' h₁ h₂ k s a ⟨.run (i' + 1), c, vals'.setIfInBounds d v, exc'⟩ b') :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k s a ⟨.run i', c, vals', exc'⟩ b := by
  have e := (step_ins (vals := vals') (exc := exc') hb hq).trans (rfl : _ = Req.op o (args.map (val vals')) _)
  exact .right (N := N) (t' := ⟨.value v d (i' + 1), c, vals', exc'⟩) (w' := b') (fun n l => by rw [run_perform e, p n l]; rfl) (.value₂ h)

/-- Both go out as many records from two that are the same. -/
theorem Go.walks {L : List (Thing × Value)} (g : Good S L x a b) {slot : Nat} {u u' : Use Value} : ∀ (n : Nat) {k : Nat} {v v' : Value}, x.ren.same v v' →
    (∀ j, j ≤ k → ∀ v v', x.ren.same v v' → Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.walk v 0 slot u i, c, vals, exc⟩ a ⟨.walk v' 0 slot u' i', c', vals', exc'⟩ b) →
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.walk v n slot u i, c, vals, exc⟩ a ⟨.walk v' n slot u' i', c', vals', exc'⟩ b
  | 0, k, v, v', h, on => on k (Nat.le_refl k) v v' h
  | n + 1, k, v, v', h, on => by
    cases v with
    | record q =>
      obtain ⟨j, rfl, h⟩ := same_record h
      obtain ⟨r, r', e, e', p, _⟩ := g.recs _ _ h
      refine .left (t := ⟨.walk r.parent n slot u i, c, vals, exc⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, e]) fun j hj => ?_
      refine .right (N := 0) (t' := ⟨.walk r'.parent n slot u' i', c', vals', exc'⟩) (w' := b) (fun _ _ => by simp only [Machine.run1, machine, Il.step, e']) ?_
      exact Go.walks g n p fun i hi => on i (by omega)
    | _ => exact .stuck rfl

end

/-! ## The hosts -/

/-- What is asked of the hosts of the two -/
structure Hosts (S : Settled P) (real : Bool) (h₁ : Host (St W)) (h₂ : Nat → Host (St W)) : Prop where
  like : ∀ L, HostLike (between S L).likeness h₁ h₂
  makes₁ : Makes P h₁
  makes₂ : ∀ n, Makes P (h₂ n)
  asks₁ : ∀ {o args v} {a : St W}, (∃ m, o = .get m) ∨ (∃ x, o = .global x) → P.move (P.ask (.perform o args)) a.world.rest = .done (.ok v) a.world.rest →
    perform h₁ (.host o) args a = some (.ok v, a) ∨ perform h₁ (.host o) args a = none
  asks₂ : ∀ {o args v} {b : St W}, (∃ m, o = .get m) ∨ (∃ x, o = .global x) → P.move (P.ask (.perform o args)) b.world.rest = .done (.ok v) b.world.rest →
    ∀ n, 1 ≤ n → perform (h₂ n) (.host o) args b = some (.ok v, b)
  direct : ∀ {L x a b g args args'}, Good S L x a b → x.ren.all args args' →
    Does S L x (perform h₁ (.host (.direct g)) args) a (fun n => perform (h₂ n) (.host (.direct g)) args') b
  fewer : real = true → ∀ n g args more, 3 ≤ args.length → (∀ v ∈ more, v = .undef) →
    perform (h₂ n) (.host (.direct g)) (args ++ more) = perform (h₂ n) (.host (.direct g)) args

/-- Every operation, on operands that are the same -/
theorem does_perform {S : Settled P} {real : Bool} {h₁ : Host (St W)} {h₂ : Nat → Host (St W)} (H : Hosts S real h₁ h₂) {L : List (Thing × Value)} {x : Names} {a b : St W} (g : Good S L x a b)
    (o : Op) {args args' : List Value} (h : x.ren.all args args') : Does S L x (perform h₁ o args) a (fun n => perform (h₂ n) o args') b := by
  by_cases n : o.ofScopes = false
  · intro r a' e
    obtain ⟨y, r', b', N, p, q, g', m⟩ := like_perform (H.like L) (x := x) o n h a b g r a' e
    exact ⟨y, r', b', N, p, q, g', m⟩
  · cases o with
    | host op => cases op with
      | direct d => exact H.direct g h
      | closure d =>
        intro r a' e
        rw [perform_closure H.makes₁] at e
        obtain ⟨y, o, o', a₁, b₁, e₁, e₂, l, g', t⟩ := g.function d h
        rw [e₁] at e; cases e
        exact ⟨y, .ok (.obj o' true), b₁, 0, fun n _ => by simp only [perform_closure (H.makes₂ n), e₂], ⟨l, rfl⟩, g', t⟩
      | _ => exact absurd rfl n
    | _ => exact absurd rfl n

theorem perform_makes {h : Host (St W)} (mk : Makes P h) {o : Op} (n : isNew o = true) (args : List Value) : perform h o args = makes P o args := by
  match o, n with
  | .host (.closure c), _ => exact perform_closure mk c args
  | .host (.plain x), _ => exact perform_plain mk x args

end Js.Moves

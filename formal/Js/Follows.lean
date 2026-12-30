/-
`follows` is right: where the first reading of a function comes to an end, its
second does, and alike. Here is each kind of step that `Moves.next` knows
(`late_ok`, `looks_ok`, `found_ok`, `early_ok`, `same_ok`), then a block, and a
function (`follows_ok`).
-/
import Js.Paired
namespace Js.Moves
open Il
open Js.Erase (val_set val_set_other val_set_same run_next run_perform run_alloc run_test step_ins step_last same_record like_undefs At of_if or_some all_getD all_map val_blank)

variable {W : Type} {P : Platform W} {S : Settled P} {L₀ : List (Thing × Value)} {x₀ : Names} {b₀ : St W} {f f' : Func} {h₁ : Host (St W)} {h₂ : Nat → Host (St W)}
  {k : Nat} {x : Names} {a b : St W} {B B' : Block} {c i i' : Nat} {vals vals' : Array Value} {exc exc' : Value}
  {real : Bool} {n : Nat} {hid : List Nat} {caught : Option (List Fact)} {s t : Now} {es : List (Thing × Value)} {as bs : List Ins} {u v : Nat}

variable (S L₀ x₀ b₀ f f' h₁ h₂) in
/-- The two go on alike from the instructions `i` and `i'`, with whatever is in the registers as long as `Rel` holds. -/
def On (k n c i i' : Nat) (x : Names) (b : St W) (exc exc' : Value) (t : Now) : Prop :=
  ∀ j, j ≤ k → ∀ y es a b' vals vals', Good S (es ++ L₀) y a b' → Step P x b y b' → Rel P n y b' t es vals vals' exc exc' →
    Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b'

variable (S L₀ x₀ b₀ f f' h₁ h₂) in
/-- They go on alike where something was thrown. -/
def Thrown (k n c : Nat) (x : Names) (b : St W) (exc exc' : Value) (s : Now) : Prop :=
  ∀ j, j < k → ∀ y es a b' vals vals' v v', Good S (es ++ L₀) y a b' → Step P x b y b' → Rel P n y b' s es vals vals' exc exc' → y.ren.same v v' →
    Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.thrown v, c, vals, exc⟩ a ⟨.thrown v', c, vals', exc'⟩ b'

theorem Is.isNew {b : St W} : ∀ {t : Thing} {o : Op} {args : List Value}, Is b t o args → Moves.isNew o = true
  | .function _ _, .host (.closure _), _, _ => rfl
  | .plain _ _, .host (.plain _), _, ⟨rfl, _, n⟩ => n

/-- What is known of what an operation gave -/
theorem gives_ok {o : Op} {d : Nat} {v : Value} (h : ∀ c, o = .host (.closure c) → ∃ q, v = .obj q true) (lt : d < vals.size) (V' : Array Value) :
    ∀ f ∈ gives o d, Holds P x b (vals.setIfInBounds d v) V' f := by
  intro f m
  unfold gives at m
  split at m
  · rw [List.mem_singleton] at m; subst m
    obtain ⟨q, rfl⟩ := h _ rfl
    exact ⟨q, val_set_same lt⟩
  · cases m

/-- The first makes what the second has made. -/
theorem late_ok (H : Hosts S real h₁ h₂) (hb : f.blocks[c]? = some B) (ha : At B i as) (gd : Good S (es ++ L₀) x a b) (R : Rel P n x b s es vals vals' exc exc')
    (h : late n s as = some (t, u, v)) (K : On S L₀ x₀ b₀ f f' h₁ h₂ k n c (i + u) (i' + v) x b exc exc' t) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold late at h
  split at h
  · next d o args rest =>
    split at h
    · next p pend hp =>
      obtain ⟨q, e⟩ := of_if h
      cases e
      simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at q
      obtain ⟨⟨rfl, ok⟩, lt⟩ := q
      have w := R.pend
      rw [hp] at w
      cases es with
      | nil => exact w.elim
      | cons e es =>
        obtain ⟨w₁, w₂, w₃⟩ := w
        obtain ⟨y, z, a', m, sv, g', st, cl⟩ := Good.late (t := e.1) (v' := e.2) gd w₂ (R.args ok)
        refine .does₁ hb ha.head (.inl (by rw [perform_makes H.makes₁ w₂.isNew]; exact m)) fun j hj => K j (Nat.le_of_lt hj) y es a' b _ _ g' st ?_
        have R' := R.later st
        have base : Rel P n y b { pend, off := s.off.filter (· ≠ d), facts := forget s.facts d } es (vals.setIfInBounds d z) vals' exc exc' := by
          refine ⟨by rw [Array.size_setIfInBounds]; exact R.size, R.size', fun r hr => ?_, R'.exc, w₃.later st, fun g m => ?_⟩
          · by_cases e : r = d
            · subst e; rw [val_set_same (by rw [R.size]; exact lt), w₁]; exact sv
            · rw [val_set_other e]; exact R'.same r (kept_off e hr)
          · obtain ⟨m, no⟩ := not_forgotten m
            have := (R'.facts g m).put (v := z) (v' := val vals' d) no
            rwa [set_self] at this
        exact base.learn (gives_ok cl (by rw [R.size]; exact lt) _)
    · cases h
  · cases h

/-- The first looks something up besides, before it needs it. -/
theorem looks_ok (H : Hosts S real h₁ h₂) (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') (ha : At B i as) (ha' : At B' i' bs) (gd : Good S (es ++ L₀) x a b)
    (R : Rel P n x b s es vals vals' exc exc') (h : looks n s as bs = some (t, u, v)) (K : On S L₀ x₀ b₀ f f' h₁ h₂ k n c (i + u) (i' + v) x b exc exc' t) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  -- What is known after both have `v` in `d`, and the first has `p` in `g`
  have after : ∀ {y b' d g m} {v v' p p' : Value}, Step P x b y b' → s.free n d = true → s.free n g = true → g ≠ d → y.ren.same v v' → y.ren.same p p' →
      Fixed P b'.world.rest v' m p' → Rel P n y b' { s with off := g :: s.off.filter (· ≠ d), facts := .fixed d m g :: forget (forget s.facts d) g } es
        ((vals.setIfInBounds d v).setIfInBounds g p) (vals'.setIfInBounds d v') exc exc' := by
    intro y b' d g m v v' p p' st fd fg ne sv sp fx
    have R₁ := (R.later st).write fd sv
    have R₂ := R₁.put (d := g) (v := p) (v' := val (vals'.setIfInBounds d v') g) (t := { s with off := g :: s.off.filter (· ≠ d), facts := forget (forget s.facts d) g })
      fg rfl (fun h => by simp at h) (fun r _ h => by simp only [List.contains_cons, Bool.or_eq_false_iff] at h; exact h.2) fun _ => not_forgotten
    rw [set_self] at R₂
    have ld : d < n := by simp only [Now.free, Bool.and_eq_true, decide_eq_true_eq] at fd; exact fd.1
    have lg : g < n := by simp only [Now.free, Bool.and_eq_true, decide_eq_true_eq] at fg; exact fg.1
    refine R₂.learn (fs := [.fixed d m g]) fun f m => ?_
    rw [List.mem_singleton] at m; subst m
    refine ⟨p', ?_, ?_⟩
    · rw [val_set_same (by rw [R.size']; exact ld)]; exact fx
    · rw [val_set_same (by rw [Array.size_setIfInBounds, R.size]; exact lg)]; exact sp
  unfold looks at h
  split at h
  · next o z g m o' rest y rest' =>
    obtain ⟨q, e⟩ := of_if h
    cases e
    simp only [Bool.and_eq_true, decide_eq_true_eq, List.contains_eq_mem, ne_eq] at q
    obtain ⟨⟨⟨⟨⟨rfl, rfl⟩, ne⟩, hx⟩, fo⟩, fg⟩ := q
    obtain ⟨y, v, v', p, p', e₁, e₂, k₁, k₂, sv, sp, g', st⟩ := gd.builtIn hx m
    refine .does₁ hb ha.head (H.asks₁ (.inr ⟨_, rfl⟩) e₁) fun j hj => .does₂ hb' ha'.head (N := 1) (H.asks₂ (.inr ⟨_, rfl⟩) e₂) ?_
    refine .does₁ hb ha.tail.head (v := p) (a' := a) (H.asks₁ (.inl ⟨_, rfl⟩) ?_) fun j' hj' => K j' (by omega) y es a b _ _ g' st (after st fo fg ne sv sp k₂)
    have lo : o' < n := by simp only [Now.free, Bool.and_eq_true, decide_eq_true_eq] at fo; exact fo.1
    simp only [List.map_cons, List.map_nil, val_set_same (show o' < vals.size by rw [R.size]; exact lo)]
    exact k₁ _ .refl
  · next d z e args g pr d' rest y rest' =>
    obtain ⟨q, e⟩ := of_if h
    cases e
    simp only [Bool.and_eq_true, decide_eq_true_eq, List.contains_eq_mem, ne_eq, Bool.not_eq_true'] at q
    obtain ⟨⟨⟨⟨⟨⟨⟨⟨rfl, rfl⟩, ne⟩, hx⟩, rfl⟩, hc⟩, ok⟩, fd⟩, fg⟩ := q
    have sa := R.args ok
    obtain ⟨q, hq⟩ := R.facts _ hc
    simp only [List.map_cons, hq] at sa
    obtain ⟨q', hq'⟩ : ∃ q', val vals' e = .obj q' true := by
      have l := sa.1
      cases z' : val vals' e with
      | obj q' cc => rw [z'] at l; exact ⟨q', by rw [l.2]⟩
      | _ => rw [z'] at l; exact l.elim
    rw [hq'] at sa
    obtain ⟨y, v, v', p, p', a', b', e₁, e₂, e₃, k₂, sv, sp, g', st⟩ := gd.class_ hx sa
    refine .does₁ hb ha.head (.inl (by rw [perform_plain H.makes₁, List.map_cons, hq]; exact e₁)) fun j hj =>
      .does₂ hb' ha'.head (N := 0) (fun n _ => by rw [perform_plain (H.makes₂ n), List.map_cons, hq']; exact e₂) ?_
    refine .does₁ hb ha.tail.head (v := p) (a' := a') (.inl ?_) fun j' hj' => K j' (by omega) y es a' b' _ _ g' st (after st fd fg ne sv sp k₂)
    have ld : d' < n := by simp only [Now.free, Bool.and_eq_true, decide_eq_true_eq] at fd; exact fd.1
    rw [perform_plain H.makes₁]
    simp only [List.map_cons, List.map_nil, val_set_same (show d' < vals.size by rw [R.size]; exact ld)]
    exact e₃
  · cases h

/-- The second looks up what the first has. -/
theorem found_ok (H : Hosts S real h₁ h₂) (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') (ha : At B i as) (ha' : At B' i' bs) (gd : Good S (es ++ L₀) x a b)
    (R : Rel P n x b s es vals vals' exc exc') (h : found n s as bs = some (t, u, v)) (K : On S L₀ x₀ b₀ f f' h₁ h₂ k n c (i + u) (i' + v) x b exc exc' t) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold found at h
  split at h
  · next as d m o rest =>
    split at h
    · next q =>
      cases h
      simp only [Bool.and_eq_true, List.contains_eq_mem, decide_eq_true_eq] at q
      obtain ⟨v, fx, l⟩ := R.facts _ q.1.1
      refine .does₂ hb' ha'.head (N := 1) (H.asks₂ (.inl ⟨_, rfl⟩) (fx _ .refl)) (K k (Nat.le_refl k) x es a b _ _ gd .refl ?_)
      have := R.write q.2 l
      rwa [set_self] at this
    · split at h
      · next d' g rest' =>
        obtain ⟨q, e⟩ := of_if h
        cases e
        simp only [Bool.and_eq_true, List.contains_eq_mem, decide_eq_true_eq] at q
        obtain ⟨⟨⟨rfl, q₁⟩, _⟩, q₂⟩ := q
        obtain ⟨v, fx, l⟩ := R.facts _ q₁
        refine .left (run_next (step_ins hb ha.head)) fun j hj => .value₁ fun j' hj' => ?_
        exact .does₂ hb' ha'.head (N := 1) (H.asks₂ (.inl ⟨_, rfl⟩) (fx _ .refl)) (K j' (by omega) x es a b _ _ gd .refl (R.write q₂ l))
      · cases h
  · cases h

theorem Waits.push {V : Array Value} {p : Pending} {e : Thing × Value} (l : val V p.d = e.2) (m : Is b e.1 p.o (p.args.map (val V))) :
    ∀ {ps : List Pending} {es : List (Thing × Value)}, Waits b V ps es → Waits b V (ps ++ [p]) (es ++ [e])
  | [], [], _ => ⟨l, m, trivial⟩
  | _ :: _, _ :: _, ⟨q, r, w⟩ => ⟨q, r, Waits.push l m w⟩

/-- The second makes something new, and the first does not yet. -/
theorem early_ok (H : Hosts S real h₁ h₂) (hb' : f'.blocks[c]? = some B') (ha' : At B' i' bs) (gd : Good S (es ++ L₀) x a b)
    (R : Rel P n x b s es vals vals' exc exc') (h : early n s bs = some (t, u, v)) (K : On S L₀ x₀ b₀ f f' h₁ h₂ k n c (i + u) (i' + v) x b exc exc' t) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold early at h
  split at h
  · next d o args rest =>
    obtain ⟨q, e⟩ := of_if h
    cases e
    simp only [Bool.and_eq_true, Bool.not_eq_true', List.contains_eq_mem, decide_eq_false_iff_not] at q
    obtain ⟨⟨nw, fd⟩, no⟩ := q
    obtain ⟨t, z, b', m, is, g', st⟩ := gd.early nw (args.map (val vals'))
    refine .does₂ hb' ha'.head (N := 0) (fun n _ => by rw [perform_makes (H.makes₂ n) nw]; exact m) ?_
    refine K k (Nat.le_refl k) x (es ++ [(t, z)]) a b' _ _ (by simpa only [List.append_assoc, List.singleton_append] using g') st ?_
    have ld : d < n := by simp only [Now.free, Bool.and_eq_true, decide_eq_true_eq] at fd; exact fd.1
    have R₂ := (R.later st).put (d := d) (v := val vals d) (v' := z) (t := { s with off := d :: s.off, facts := forget s.facts d })
      fd rfl (fun h => by simp at h) (fun r _ h => by simp only [List.contains_cons, Bool.or_eq_false_iff] at h; exact h.2) fun _ => not_forgotten
    rw [set_self] at R₂
    refine { R₂ with pend := R₂.pend.push (p := ⟨d, o, args⟩) (e := (t, z)) (val_set_same (by rw [R.size']; exact ld)) ?_ }
    have : args.map (val (vals'.setIfInBounds d z)) = args.map (val vals') := List.map_congr_left fun r m => val_set_other fun e => no (e ▸ m)
    simp only [this]; exact is
  · cases h

/-- A throw of the language's own -/
theorem Go.raises (H : Hosts S real h₁ h₂) (gd : Good S (es ++ L₀) x a b) {kind : ErrorKind} {m : String}
    (T : ∀ j, j < k → ∀ y v v' w w', Good S (es ++ L₀) y w w' → Step P x b y w' → y.ren.same v v' →
      Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.thrown v, c, vals, exc⟩ w ⟨.thrown v', c, vals', exc'⟩ w') :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.raise kind m, c, vals, exc⟩ a ⟨.raise kind m, c, vals', exc'⟩ b :=
  .op rfl rfl (does_perform H gd (.raise kind m) (args := []) (args' := []) trivial) fun j hj y v v' w w' g' st q => ⟨.stuck rfl, T j hj y v v' w w' g' st q⟩

/-- An operation that the two do, where the second may be given it otherwise if that comes to the same -/
theorem op_ok (H : Hosts S real h₁ h₂) (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') {d : Nat} {o : Op} {args args' : List Nat} {bs' : List Ins}
    (ha : At B i (.op d o args :: as)) (ha' : At B' i' (.op d o args' :: bs')) (gd : Good S (es ++ L₀) x a b)
    (R : Rel P n x b s es vals vals' exc exc') (e : ∀ n, perform (h₂ n) o (args'.map (val vals')) = perform (h₂ n) o (args.map (val vals')))
    (h : same n hid caught s (.op d o args :: as) (.op d o args :: bs) = some (t, u, v))
    (K : On S L₀ x₀ b₀ f f' h₁ h₂ k n c (i + u) (i' + v) x b exc exc' t)
    (T : s.throws hid caught = true → Thrown S L₀ x₀ b₀ f f' h₁ h₂ k n c x b exc exc' s) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  simp only [same] at h
  split at h
  · cases h
  next no =>
  simp only [Bool.or_eq_true, decide_eq_true_eq, not_or, ne_eq, Decidable.not_not, Bool.not_eq_true, Bool.not_eq_true', Bool.not_eq_false] at no
  obtain ⟨⟨_, rd⟩, th⟩ := no
  replace T := T th
  simp only [Erase.writes] at h
  obtain ⟨lt, h⟩ := of_if h
  cases h
  have s₁ := step_ins (vals := vals) (exc := exc) hb ha.head
  have s₂ := step_ins (vals := vals') (exc := exc') hb' ha'.head
  have ld : d < n := by simp only [Now.free, Bool.and_eq_true, decide_eq_true_eq] at lt; exact lt.1
  have sa : x.ren.all (args.map (val vals)) (args.map (val vals')) := R.args rd
  -- What an operation that makes a function gives is one.
  have made : ∀ r a', perform h₁ o (args.map (val vals)) a = some (r, a') → ∀ v, r = .ok v → ∀ c, o = .host (.closure c) → ∃ q, v = .obj q true := by
    intro r a' e v hv c hc
    subst hc hv
    rw [perform_closure H.makes₁] at e
    cases e; exact ⟨_, rfl⟩
  cases p : perform h₁ o (args.map (val vals)) a with
  | none => exact .stuck (by rw [run_perform (s₁.trans rfl), p])
  | some q =>
    obtain ⟨r, a₁⟩ := q
    obtain ⟨y, r', b₁, N, z, l, g', st⟩ := does_perform H gd o sa r a₁ p
    cases r with
    | ok v => cases r' with
      | thr _ => exact l.elim
      | ok v' =>
        refine .left (t := ⟨.value v d (i + 1), c, vals, exc⟩) (w := a₁) (by rw [run_perform (s₁.trans rfl), p]; rfl) fun j hj => ?_
        refine .right (N := N) (t' := ⟨.value v' d (i' + 1), c, vals', exc'⟩) (w' := b₁)
          (fun n i => by rw [run_perform (s₂.trans rfl), e]; have := z n i; simp only at this; rw [this]; rfl) ?_
        exact .value₁ fun j' hj' => .value₂ (K j' (by omega) y es _ _ _ _ g' st (((R.later st).write lt l).learn (gives_ok (made _ _ p v rfl) (by rw [R.size]; exact ld) _)))
    | thr v => cases r' with
      | ok _ => exact l.elim
      | thr v' =>
        refine .left (t := ⟨.thrown v, c, vals, exc⟩) (w := a₁) (by rw [run_perform (s₁.trans rfl), p]; rfl) fun j hj => ?_
        refine .right (N := N) (t' := ⟨.thrown v', c, vals', exc'⟩) (w' := b₁)
          (fun n i => by rw [run_perform (s₂.trans rfl), e]; have := z n i; simp only at this; rw [this]; rfl) ?_
        exact T j hj y es a₁ b₁ _ _ v v' g' st (R.later st) l

/-- A call of a function by its name, that the second gives `undefined` besides -/
theorem fewer_ok (H : Hosts S real h₁ h₂) (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') (ha : At B i as) (ha' : At B' i' bs) (gd : Good S (es ++ L₀) x a b)
    (R : Rel P n x b s es vals vals' exc exc') (h : fewer real n hid caught s as bs = some (t, u, v))
    (K : On S L₀ x₀ b₀ f f' h₁ h₂ k n c (i + u) (i' + v) x b exc exc' t)
    (T : s.throws hid caught = true → Thrown S L₀ x₀ b₀ f f' h₁ h₂ k n c x b exc exc' s) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  unfold fewer at h
  split at h
  case h_2 => cases h
  next d g args rest d' g' args' rest' =>
  split at h
  case isFalse => cases h
  next no =>
  simp only [Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at no
  obtain ⟨⟨⟨⟨⟨hr, rfl⟩, rfl⟩, len⟩, more⟩, blank⟩ := no
  refine op_ok H hb hb' ha ha' gd R (fun m => ?_) h K T
  rw [more, List.map_append]
  refine H.fewer hr m g' _ _ (by simpa using len) fun w hw => ?_
  obtain ⟨r, hr', rfl⟩ := List.mem_map.1 hw
  exact R.facts (.blank r) (by simpa using blank r hr')

/-- An instruction that the two have the same -/
theorem same_ok (H : Hosts S real h₁ h₂) (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') (ha : At B i as) (ha' : At B' i' bs) (gd : Good S (es ++ L₀) x a b)
    (R : Rel P n x b s es vals vals' exc exc') (h : same n hid caught s as bs = some (t, u, v)) (K : On S L₀ x₀ b₀ f f' h₁ h₂ k n c (i + u) (i' + v) x b exc exc' t)
    (T : s.throws hid caught = true → Thrown S L₀ x₀ b₀ f f' h₁ h₂ k n c x b exc exc' s) :
    Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b := by
  have h₀ := h
  unfold same at h
  split at h
  case h_2 => cases h
  next q rest q' rest' =>
  split at h
  · cases h
  next no =>
  simp only [Bool.or_eq_true, decide_eq_true_eq, not_or, ne_eq, Decidable.not_not, Bool.not_eq_true, Bool.not_eq_true', Bool.not_eq_false] at no
  obtain ⟨⟨⟨rfl, lt_⟩, rd⟩, th⟩ := no
  replace T := T th
  have s₁ := step_ins (vals := vals) (exc := exc) hb ha.head
  have s₂ := step_ins (vals := vals') (exc := exc') hb' ha'.head
  have L : ∀ {t}, Il.ins ⟨.run i, c, vals, exc⟩ (i + 1) q = .next t → (machine f).run1 h₁ ⟨.run i, c, vals, exc⟩ a = .on t a := fun e => run_next (s₁.trans e)
  have L' : ∀ {t}, Il.ins ⟨.run i', c, vals', exc'⟩ (i' + 1) q = .next t → ∀ n, 0 ≤ n → (machine f').run1 (h₂ n) ⟨.run i', c, vals', exc'⟩ b = .on t b := fun e _ _ =>
    run_next (s₂.trans e)
  -- Nothing is written.
  have still : some (s, 1, 1) = some (t, u, v) → ∀ j, j < k → ∀ a b', Good S (es ++ L₀) x a b' → Step P x b x b' →
      Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.run (i + 1), c, vals, exc⟩ a ⟨.run (i' + 1), c, vals', exc'⟩ b' := fun e j hj a b' g' st => by
    cases e; exact K j (Nat.le_of_lt hj) x es _ _ _ _ g' st (R.later st)
  -- The same is written.
  have done : ∀ {d fs}, (if s.free n d = true then some ({ s with off := s.off.filter (· ≠ d), facts := fs ++ forget s.facts d }, 1, 1) else none) = some (t, u, v) →
      ∀ j, j < k → ∀ y v v' a b', Good S (es ++ L₀) y a b' → Step P x b y b' → y.ren.same v v' →
      (∀ f ∈ fs, Holds P y b' (vals.setIfInBounds d v) (vals'.setIfInBounds d v') f) →
      Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.value v d (i + 1), c, vals, exc⟩ a ⟨.value v' d (i' + 1), c, vals', exc'⟩ b' := fun h j hj y v v' a b' g' st l hf => by
    obtain ⟨fr, e⟩ := of_if h
    cases e
    exact .value₁ fun j' hj' => .value₂ (K j' (by omega) y es _ _ _ _ g' st (((R.later st).write fr l).learn hf))
  have none_ : ∀ {y : Names} {b' : St W} {V V' : Array Value}, ∀ f ∈ ([] : List Fact), Holds P y b' V V' f := fun _ m => by cases m
  cases q with
  | envCreate d p slots =>
      simp only [Erase.reads, List.any_cons, List.any_nil, Bool.or_false] at rd
      obtain ⟨y, st, rc, g'⟩ := gd.alloc (R.same p rd) (cells := (List.range slots).map fun k => (.slot k, ⟨some (lit .undef), false⟩))
        (cells' := (List.range slots).map fun k => (.slot k, ⟨some (lit .undef), false⟩)) (fun k => like_undefs _ k _)
      refine .left (t := ⟨.value (.record a.records.size) d (i + 1), c, vals, exc⟩) (w := _) (run_alloc s₁) fun j hj => ?_
      refine .right (N := 0) (t' := ⟨.value (.record b.records.size) d (i' + 1), c, vals', exc'⟩) (w' := _) (fun _ _ => run_alloc s₂) ?_
      exact done h j hj y _ _ _ _ g' st rc none_
  | envSet e depth slot v =>
      simp only [Erase.reads, List.any_cons, List.any_nil, Bool.or_false, Bool.or_eq_false_iff] at rd
      refine .left (L rfl) fun j hj => .right (L' rfl) (.walks gd depth (R.same e rd.1) fun j' hj' w w' sw => ?_)
      cases w with
      | record r =>
        obtain ⟨r', rfl, rr⟩ := same_record sw
        refine .left rfl fun j₂ hj₂ => .right (N := 0) (fun _ _ => rfl) (still h j₂ (by omega) _ _ ?_ ⟨.refl _, fun _ _ => id, .refl⟩)
        exact gd.write rr (.slot slot) (o := some _) (o' := some _) (R.same v rd.2)
      | _ =>
        cases w' <;> first | exact sw.elim | skip
        all_goals exact .left rfl fun j₂ hj₂ => .right (N := 0) (fun _ _ => rfl) (still h j₂ (by omega) _ _ gd .refl)
  | envBlank e depth slot =>
      simp only [Erase.reads, List.any_cons, List.any_nil, Bool.or_false] at rd
      refine .left (L rfl) fun j hj => .right (L' rfl) (.walks gd depth (R.same e rd) fun j' hj' w w' sw => ?_)
      cases w with
      | record r =>
        obtain ⟨r', rfl, rr⟩ := same_record sw
        refine .left rfl fun j₂ hj₂ => .right (N := 0) (fun _ _ => rfl) (still h j₂ (by omega) _ _ ?_ ⟨.refl _, fun _ _ => id, .refl⟩)
        exact gd.write rr (.slot slot) (o := none) (o' := none) trivial
      | _ => exact .stuck rfl
  | const d v =>
      have ld : d < n := by
        have := (of_if h).1
        simp only [Now.free, Bool.and_eq_true, decide_eq_true_eq] at this; exact this.1
      refine .left (L rfl) fun j hj => .right (L' rfl) (done h j hj x _ _ _ _ gd .refl ?_ ?_)
      · simp only [Erase.literal, Bool.and_eq_true, decide_eq_true_eq] at lt_
        exact Renaming.same_lit v lt_.1 lt_.2
      · intro f m
        cases v <;> first | cases m | skip
        · exact val_set_same (by rw [R.size']; exact ld)
        · next m => cases m
  | move d e =>
      simp only [Erase.reads, List.any_cons, List.any_nil, Bool.or_false] at rd
      exact .left (L rfl) fun j hj => .right (L' rfl) (done h j hj x _ _ _ _ gd .refl (R.same e rd) none_)
  | take d => exact .left (L rfl) fun j hj => .right (L' rfl) (done h j hj x _ _ _ _ gd .refl R.exc none_)
  | op d o args => exact op_ok H hb hb' ha ha' gd R (fun _ => rfl) h₀ K fun _ => T
  | envUp d e depth =>
      simp only [Erase.reads, List.any_cons, List.any_nil, Bool.or_false] at rd
      refine .left (L rfl) fun j hj => .right (L' rfl) (.walks gd depth (R.same e rd) fun j' hj' w w' sw => ?_)
      exact .left rfl fun j₂ hj₂ => .right (N := 0) (fun _ _ => rfl) (done h j₂ (by omega) x _ _ _ _ gd .refl sw none_)
  | envGet d e depth slot name =>
      simp only [Erase.reads, List.any_cons, List.any_nil, Bool.or_false] at rd
      refine .left (L rfl) fun j hj => .right (L' rfl) (.walks gd depth (R.same e rd) fun j' hj' w w' sw => ?_)
      cases w with
      | record r =>
        obtain ⟨r', rfl, rr⟩ := same_record sw
        obtain ⟨q, q', e₁, e₂, like⟩ := gd.recs r r' rr
        have cl := like.2 (.slot slot)
        have nothing : (∀ v cc, cellOf q.cells (.slot slot) ≠ some ⟨some v, cc⟩) → (∀ v cc, cellOf q'.cells (.slot slot) ≠ some ⟨some v, cc⟩) →
            Go S L₀ x₀ b₀ f f' h₁ h₂ j' ⟨.walk (.record r) 0 slot (.get d name) (i + 1), c, vals, exc⟩ a ⟨.walk (.record r') 0 slot (.get d name) (i' + 1), c, vals', exc'⟩ b := by
          intro n₁ n₂
          cases name with
          | none =>
            refine .left (t := ⟨.stuck, c, vals, exc⟩) (w := a) ?_ fun _ _ => .stuck rfl
            simp only [Machine.run1, machine, Il.step, State.cell, e₁, Option.bind_some]
          | some nm =>
            refine .left (t := ⟨.raise .reference (uninitializedMessage nm), c, vals, exc⟩) (w := a) ?_ fun j₂ hj₂ =>
              .right (N := 0) (t' := ⟨.raise .reference (uninitializedMessage nm), c, vals', exc'⟩) (w' := b) (fun _ _ => ?_)
                (.raises H gd fun j₃ hj₃ y v v' w w' g' st l => T j₃ (by omega) y es w w' _ _ v v' g' st (R.later st) l)
            · simp only [Machine.run1, machine, Il.step, State.cell, e₁, Option.bind_some]
            · simp only [Machine.run1, machine, Il.step, State.cell, e₂, Option.bind_some]
        cases c₁ : cellOf q.cells (.slot slot) with
        | none => cases c₂ : cellOf q'.cells (.slot slot) with
          | none => exact nothing (fun v cc hh => by rw [c₁] at hh; cases hh) (fun v cc hh => by rw [c₂] at hh; cases hh)
          | some z => rw [c₁, c₂] at cl; exact cl.elim
        | some z => cases c₂ : cellOf q'.cells (.slot slot) with
          | none => rw [c₁, c₂] at cl; obtain ⟨zv, _⟩ := z; cases zv <;> exact cl.elim
          | some z' =>
            rw [c₁, c₂] at cl
            obtain ⟨zv, zc⟩ := z; obtain ⟨zv', zc'⟩ := z'
            cases zv with
            | none => cases zv' with
              | some _ => exact cl.elim
              | none => exact nothing (fun v cc hh => by rw [c₁] at hh; cases hh) (fun v cc hh => by rw [c₂] at hh; cases hh)
            | some zv => cases zv' with
              | none => exact cl.elim
              | some zv' =>
                refine .left (t := ⟨.value zv d (i + 1), c, vals, exc⟩) (w := a) ?_ fun j₂ hj₂ =>
                  .right (N := 0) (t' := ⟨.value zv' d (i' + 1), c, vals', exc'⟩) (w' := b) (fun _ _ => ?_) (done h j₂ (by omega) x _ _ _ _ gd .refl cl.1 none_)
                · simp only [Machine.run1, machine, Il.step, State.cell, e₁, Option.bind_some, c₁]
                · simp only [Machine.run1, machine, Il.step, State.cell, e₂, Option.bind_some, c₂]
      | _ => exact .stuck rfl

/-! ## A block, and a function -/

/-- The instructions of a block that are left -/
theorem body_ok (H : Hosts S real h₁ h₂) (hb : f.blocks[c]? = some B) (hb' : f'.blocks[c]? = some B') :
    ∀ (fuel : Nat) {s as bs t k x a b i i' es} {vals vals' : Array Value},
      body real n hid caught fuel s as bs = some t → At B i as → At B' i' bs → Good S (es ++ L₀) x a b → Rel P n x b s es vals vals' exc exc' →
      (∀ j, j ≤ k → ∀ y es vals vals' a b' i i', Good S (es ++ L₀) y a b' → Step P x b y b' → Rel P n y b' t es vals vals' exc exc' → B.body[i]? = none → B'.body[i']? = none →
        Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b') →
      (∀ s : Now, s.throws hid caught = true → Thrown S L₀ x₀ b₀ f f' h₁ h₂ k n c x b exc exc' s) →
      Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run i, c, vals, exc⟩ a ⟨.run i', c, vals', exc'⟩ b
  | 0, _, _, _, _, _, _, _, _, _, _, _, _, _, h, _, _, _, _, _, _ => by cases h
  | fuel + 1, s, as, bs, t, k, x, a, b, i, i', es, vals, vals', h, ha, ha', gd, R, E, T => by
    simp only [body] at h
    split at h
    · next e =>
      simp only [Bool.and_eq_true, List.isEmpty_iff] at e
      obtain ⟨rfl, rfl⟩ := e
      cases h
      have none_ : ∀ {B : Block} {i : Nat}, At B i [] → B.body[i]? = none := fun {B i} h => by
        have : (B.body.toList.drop i)[0]? = none := by rw [show B.body.toList.drop i = [] from h]; rfl
        rwa [List.getElem?_drop, Nat.add_zero, Array.getElem?_toList] at this
      exact E k (Nat.le_refl k) x es _ _ _ _ _ _ gd .refl R (none_ ha) (none_ ha')
    · split at h
      · next s' u v hn =>
        have K : On S L₀ x₀ b₀ f f' h₁ h₂ k n c (i + u) (i' + v) x b exc exc' s' := fun j hj y es a b' vals vals' gd st R =>
          body_ok H hb hb' fuel h (ha.more u) (ha'.more v) gd R
            (fun j' hj' z es _ _ _ _ _ _ g' st' => E j' (Nat.le_trans hj' hj) z es _ _ _ _ _ _ g' (st.trans st'))
            fun s hs j' hj' z es _ _ _ _ _ _ g' st' => T s hs j' (Nat.lt_of_lt_of_le hj' hj) z es _ _ _ _ _ _ g' (st.trans st')
        unfold next at hn
        rcases or_some hn with hn | hn
        · split at hn
          · exact same_ok H hb hb' ha ha' gd R hn K (T s)
          · cases hn
        rcases or_some hn with hn | hn
        · exact late_ok H hb ha gd R hn K
        rcases or_some hn with hn | hn
        · exact looks_ok H hb hb' ha ha' gd R hn K
        rcases or_some hn with hn | hn
        · exact found_ok H hb hb' ha ha' gd R hn K
        rcases or_some hn with hn | hn
        · exact same_ok H hb hb' ha ha' gd R hn K (T s)
        rcases or_some hn with hn | hn
        · exact early_ok H hb' ha' gd R hn K
        · exact fewer_ok H hb hb' ha ha' gd R hn K (T s)
      · cases h

/-- What `follows` says of the blocks -/
structure Blocks (real : Bool) (n : Nat) (hid : List Nat) (knows : Array (List Fact)) (f f' : Func) : Prop where
  size : f.blocks.size = f'.blocks.size
  ok : ∀ k x y, f.blocks[k]? = some x → f'.blocks[k]? = some y → block real n hid knows k x y = true

theorem Blocks.other {knows : Array (List Fact)} (h : Blocks real n hid knows f f') {k : Nat} {B : Block} (hb : f.blocks[k]? = some B) : ∃ B', f'.blocks[k]? = some B' :=
  ⟨_, Array.getElem?_eq_getElem (h.size ▸ Erase.got hb)⟩

theorem block_ok {knows : Array (List Fact)} {q : Nat} (h : block real n hid knows q B B' = true) : B.params = B'.params ∧ B.handler = B'.handler ∧
    (∀ p ∈ B.params, p < n ∧ ∀ f ∈ begins knows q, f.of p = false) ∧
    ∃ s, body real n hid (B.handler.map (begins knows)) (B.body.size + B'.body.size + 1) { off := hid, facts := begins knows q } B.body.toList B'.body.toList = some s ∧
      s.pend = [] ∧ s.off.all hid.contains = true ∧ s.throws hid (B.handler.map (begins knows)) = true ∧ goes knows s B.last B'.last = true := by
  simp only [block, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true, Bool.not_eq_true'] at h
  obtain ⟨⟨⟨h₁, h₂⟩, h₃⟩, h₄⟩ := h
  refine ⟨h₁, h₂, fun p m => ⟨(h₃ p m).1, (h₃ p m).2⟩, ?_⟩
  split at h₄
  · next s e =>
    simp only [Bool.and_eq_true, List.isEmpty_iff] at h₄
    refine ⟨s, e, h₄.1.1.1, ?_, h₄.1.2, h₄.2⟩
    have := h₄.1.1.2
    simp only [Now.throws, List.all_nil, Bool.and_true] at this
    exact this
  · cases h₄

/-- From the beginning of a block, the two come to the same. -/
theorem blocks_ok {knows : Array (List Fact)} (H : Hosts S real h₁ h₂) (hs : Blocks real n hid knows f f') (k : Nat) :
    ∀ x a b c vals vals' exc exc', Good S L₀ x a b → Step P x₀ b₀ x b → Rel P n x b { off := hid, facts := begins knows c } [] vals vals' exc exc' →
      Go S L₀ x₀ b₀ f f' h₁ h₂ k ⟨.run 0, c, vals, exc⟩ a ⟨.run 0, c, vals', exc'⟩ b := by
  induction k using Nat.strongRecOn with
  | _ k ih =>
    intro x a b c vals vals' exc exc' gd o R
    cases hb : f.blocks[c]? with
    | none => exact .stuck (by simp only [Machine.run1, machine, Il.step, hb])
    | some B =>
      obtain ⟨B', hb'⟩ := hs.other hb
      obtain ⟨_, hh, _, t, e, tp, to, tt, hg⟩ := block_ok (hs.ok _ _ _ hb hb')
      -- A throw
      have throws : ∀ s : Now, s.throws hid (B.handler.map (begins knows)) = true → Thrown S L₀ x₀ b₀ f f' h₁ h₂ k n c x b exc exc' s := by
        intro s hs' j hj y es a b' vals vals' v v' gy st Ry sv
        cases hz : B.handler with
        | none =>
          refine .ends (v := .thr v) (v' := .thr v') ?_ (fun n => ?_) sv gy.drops (o.trans st)
          · simp only [Machine.run1, machine, Il.step, hb, hz]
          · simp only [Machine.run1, machine, Il.step, hb', ← hh, hz]
        | some z =>
          simp only [hz, Option.map_some, Now.throws, Bool.and_eq_true] at hs'
          refine .left (t := ⟨.run 0, z, vals, v⟩) (w := a) (by simp only [Machine.run1, machine, Il.step, hb, hz]) fun j' hj' => ?_
          refine .right (N := 0) (t' := ⟨.run 0, z, vals', v'⟩) (w' := b') (fun _ _ => by simp only [Machine.run1, machine, Il.step, hb', ← hh, hz]) ?_
          exact ih j' (by omega) y a b' z _ _ _ _ gy.drops (o.trans st) (Ry.fewer hs'.1 hs'.2 sv)
      refine body_ok H hb hb' _ e (es := []) (i := 0) (i' := 0) rfl rfl gd R (fun j hj y es V V' a b' i i' gy st Ry n₁ n₂ => ?_) throws
      have hes : es = [] := by
        have w := Ry.pend
        rw [tp] at w
        cases es with
        | nil => rfl
        | cons _ _ => exact w.elim
      subst hes
      -- What the block ends with
      have on : ∀ (T : Target) j', target knows t T = true → j' < j →
          Go S L₀ x₀ b₀ f f' h₁ h₂ j' (enter f ⟨.run i, c, V, exc⟩ T) a (enter f' ⟨.run i', c, V', exc'⟩ T) b' := fun T j' hT hj' => by
        simp only [target, Bool.and_eq_true, Bool.not_eq_true'] at hT
        cases hT' : f.blocks[T.block]? with
        | none => exact .stuck (by simp only [Machine.run1, machine, Il.step, enter, hT'])
        | some D =>
          obtain ⟨D', hD'⟩ := hs.other hT'
          obtain ⟨hp, _, hf, _⟩ := block_ok (hs.ok _ _ _ hT' hD')
          simp only [enter, hT', hD', ← hp]
          exact ih j' (by omega) y a b' _ _ _ _ _ gy (o.trans st) (Rel.sets hf (Ry.args hT.1) (Ry.fewer to hT.2 Ry.exc))
      have s₁ := step_last (vals := V) (exc := exc) hb n₁
      have s₂ := step_last (vals := V') (exc := exc') hb' n₂
      have ends : ∀ {q q' : Cond Value} {yes no : Target}, Il.last f ⟨.run i, c, V, exc⟩ B.last = .test q (enter f ⟨.run i, c, V, exc⟩ yes) (enter f ⟨.run i, c, V, exc⟩ no) →
          Il.last f' ⟨.run i', c, V', exc'⟩ B'.last = .test q' (enter f' ⟨.run i', c, V', exc'⟩ yes) (enter f' ⟨.run i', c, V', exc'⟩ no) → q.holds = q'.holds →
          target knows t yes = true → target knows t no = true → Go S L₀ x₀ b₀ f f' h₁ h₂ j ⟨.run i, c, V, exc⟩ a ⟨.run i', c, V', exc'⟩ b' := fun e₁ e₂ eq hy hn => by
        refine .left (run_test (s₁.trans e₁)) fun j' hj' => .right (N := 0) (fun _ _ => run_test (s₂.trans e₂)) ?_
        rw [← eq]
        split
        · exact on _ _ hy hj'
        · exact on _ _ hn hj'
      unfold goes at hg
      split at hg
      · next T T' eq₁ eq₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq] at hg
        obtain ⟨rfl, hT⟩ := hg
        exact .left (run_next (s₁.trans (by rw [eq₁]; rfl))) fun j' hj' => .right (N := 0) (fun _ _ => run_next (s₂.trans (by rw [eq₂]; rfl))) (on _ _ hT hj')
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
        refine .ends (v := .ok (val V q)) (v' := .ok (val V' q)) ?_ (fun n => ?_) (Ry.same _ hq) gy (o.trans st)
        · have e : (machine f).step ⟨.run i, c, V, exc⟩ = .ret (val V q) := s₁
          simp only [Machine.run1, e]
        · have e : (machine f').step ⟨.run i', c, V', exc'⟩ = .ret (val V' q) := s₂
          simp only [Machine.run1, e]
      · next q q' eq₁ eq₂ =>
        simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at hg
        obtain ⟨rfl, hq⟩ := hg
        refine .left (run_next (s₁.trans (by rw [eq₁]; rfl))) fun j' hj' => .right (N := 0) (fun _ _ => run_next (s₂.trans (by rw [eq₂]; rfl))) ?_
        exact throws t tt j' (by omega) y [] a b' _ _ _ _ gy st Ry (Ry.same _ hq)
      · cases hg

/-- A function that `follows` accepts, called with what is the same -/
theorem follows_ok {knows : Array (List Fact)} (H : Hosts S real h₁ h₂) (h : follows real n hid knows f f' = true) (k : Nat) (gd : Good S L₀ x a b)
    {vs vs' : List Value} (sa : x.ren.all vs vs') : Go S L₀ x b f f' h₁ h₂ k (Il.start f vs) a (Il.start f' vs') b := by
  simp only [follows, Bool.and_eq_true, decide_eq_true_eq, List.isEmpty_iff, List.all_eq_true, List.mem_range] at h
  obtain ⟨⟨⟨⟨⟨⟨⟨_, hv⟩, hv'⟩, hpar⟩, hp⟩, hsz⟩, hbeg⟩, hall⟩ := h
  have hs : Blocks real n hid knows f f' := ⟨hsz, fun k x y ex ey => by have := hall k (Erase.got ex); simpa only [ex, ey] using this⟩
  refine blocks_ok H hs k x a b 0 _ _ _ _ gd .refl ?_
  rw [hbeg]
  simp only [← hpar, hv, hv']
  refine Rel.sets (fun p m => ⟨hp p m, fun _ q => by cases q⟩) (all_map (all_getD sa) _) ⟨by simp, by simp, fun r _ => ?_, rfl, trivial, fun _ q => by cases q⟩
  rw [val_blank]; exact rfl

end Js.Moves

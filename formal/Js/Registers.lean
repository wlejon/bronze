/-
What holds between the registers of one call in the two programs of
Between.lean (`Regs`), and that what Erase.lean asks of an instruction keeps it.
-/
import Js.Changes
namespace Js.Erase
open Il

theorem val_set (vals : Array Value) (d : Nat) (v : Value) (r : Nat) :
    val (vals.setIfInBounds d v) r = if r = d ∧ d < vals.size then v else val vals r := by
  unfold val
  rw [Array.getElem?_setIfInBounds]
  by_cases h : d = r
  · subst h
    by_cases l : d < vals.size
    · simp [l]
    · simp [l]
  · have h' : ¬r = d := fun e => h e.symm
    simp [h, h']

theorem val_set_other {vals : Array Value} {d r : Nat} {v : Value} (n : r ≠ d) : val (vals.setIfInBounds d v) r = val vals r := by
  rw [val_set]; simp [n]

theorem val_set_same {vals : Array Value} {d : Nat} {v : Value} (l : d < vals.size) : val (vals.setIfInBounds d v) d = v := by
  rw [val_set]; simp [l]

/-- What `Layout.apart` says -/
structure Apart (l : Layout) (r : Nat) : Prop where
  lt : r < l.values
  given : r ≠ l.given
  env : r ≠ l.env
  stable : l.stable r = false
  counted : l.counted r = false

theorem apart_ok {l : Layout} {r : Nat} (h : l.apart r = true) : Apart l r := by
  simp only [Layout.apart, Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at h
  exact ⟨h.1.1.1.1, h.1.1.1.2, h.1.1.2, h.1.2, h.2⟩

structure Sound (l : Layout) : Prop where
  held : Apart l l.held
  called : Apart l l.called
  two : l.held ≠ l.called
  own : ∀ o, l.own = some o → Apart l o ∧ o ≠ l.held ∧ o ≠ l.called
  ups : ∀ r b n, (r, b, n) ∈ l.ups → l.stable b = true
  top : l.top = true → l.level = 0 ∧ l.needs = []
  apart : l.top = false → l.env ≠ l.given

theorem sound_ok {l : Layout} (h : l.sound = true) : Sound l := by
  simp only [Layout.sound, Bool.and_eq_true, Bool.or_eq_true, decide_eq_true_eq, Bool.not_eq_true', List.all_eq_true, List.isEmpty_iff] at h
  obtain ⟨⟨⟨⟨⟨⟨a, b⟩, c⟩, d⟩, e⟩, f⟩, g⟩ := h
  refine ⟨apart_ok a, apart_ok b, c, fun o eo => ?_, fun r b n m => e _ m, fun t => ?_, fun t => ?_⟩
  · rw [eo] at d
    simp only [Bool.and_eq_true, decide_eq_true_eq] at d
    exact ⟨apart_ok d.1.1, d.1.2, d.2⟩
  · rcases f with f | f
    · rw [t] at f; cases f
    · exact f
  · rcases g with g | g
    · rw [t] at g; cases g
    · exact g

section
variable {W : Type} {P : Platform W} (lay : Nat → Option Layout)

structure Regs (x : Known) (g : Nat) (l : Layout) (made : Bool) (known : List Nat) (vals vals' : Array Value) (exc exc' : Value) : Prop where
  size : vals.size = l.values
  size' : vals'.size = l.values
  same : ∀ r, l.hidden r = false → x.names.ren.same (val vals r) (val vals' r)
  exc : x.names.ren.same exc exc'
  /-- The module's record -/
  around : ∃ M, Walk x.par l.level (val vals l.given) M ∧ x.names.ren.same M (val vals' l.given)
  fits : Fits lay x l (val vals l.env) (val vals l.given)
  known : ∀ r ∈ known, ∀ b n, (r, b, n) ∈ l.ups → Walk x.par n (val vals r) (val vals b)
  own : made = true → ∀ o, l.own = some o → ∃ ω E, val vals o = .record ω ∧ x.par ω = some (val vals l.given) ∧ x.home ω = some (g, E) ∧
    ∀ (k : Nat) (h : Home), l.homes[k]? = some h → E k = val vals h.base

variable {lay} {x y : Known} {g : Nat} {l : Layout} {made : Bool} {known : List Nat} {vals vals' : Array Value} {exc exc' : Value}

theorem Regs.grows (le : x.Le y) (f : Regs lay x g l made known vals vals' exc exc') : Regs lay y g l made known vals vals' exc exc' where
  size := f.size
  size' := f.size'
  same r h := le.names.1.same (f.same r h)
  exc := le.names.1.same f.exc
  around := let ⟨M, w, s⟩ := f.around; ⟨M, w.grows le.par, le.names.1.same s⟩
  fits := f.fits.grows lay le
  known r m b n h := (f.known r m b n h).grows le.par
  own h o e := let ⟨ω, E, a, b, c, d⟩ := f.own h o e; ⟨ω, E, a, le.par _ _ b, le.home _ _ c, d⟩

/-- With other things known, all of which were -/
theorem Regs.less (f : Regs lay x g l made known vals vals' exc exc') {k : List Nat} (h : ∀ r ∈ k, r ∈ known) : Regs lay x g l made k vals vals' exc exc' :=
  { f with known := fun r m => f.known r (h r m) }

theorem Regs.caught (f : Regs lay x g l made known vals vals' exc exc') {v v' : Value} (h : x.names.ren.same v v') : Regs lay x g l made known vals vals' v v' :=
  { f with exc := h }

theorem Regs.upTo (f : Regs lay x g l made known vals vals' exc exc') {r b n : Nat} (h : l.upTo known r b n = true) : Walk x.par n (val vals r) (val vals b) := by
  simp only [Layout.upTo, Bool.or_eq_true, Bool.and_eq_true, decide_eq_true_eq, List.contains_eq_mem] at h
  rcases h with ⟨rfl, rfl⟩ | ⟨a, b⟩
  · rfl
  · exact f.known _ a _ _ b

theorem Regs.args (f : Regs lay x g l made known vals vals' exc exc') : ∀ {args : List Nat}, args.any l.hidden = false →
    x.names.ren.all (args.map (val vals)) (args.map (val vals'))
  | [], _ => trivial
  | a :: as, h => by
    simp only [List.any_cons, Bool.or_eq_false_iff] at h
    exact ⟨f.same a h.1, f.args h.2⟩

theorem hidden_env (s : l.hasScope = true) (t : Sound l) (e : l.top = true ∨ l.env ≠ l.given) : l.hidden l.env = false := by
  simp only [Layout.hidden, Bool.or_eq_false_iff, decide_eq_false_iff_not, Bool.and_eq_false_imp, Bool.not_eq_true']
  refine ⟨⟨⟨⟨fun c => t.held.env c.symm, fun c => t.called.env c.symm⟩, fun c => (t.own _ c).1.env rfl⟩, fun c => ?_⟩, fun c => ?_⟩
  · rw [s] at c; cases c
  · rcases e with e | e
    · rw [e] at c; cases c
    · exact e

/-- What is in the register of the module's record is each program's own business, but in a program's top level. -/
theorem top_of_shown (h : l.hidden l.given = false) : l.top = true := by
  simp only [Layout.hidden, Bool.or_eq_false_iff, Bool.and_eq_false_imp, Bool.not_eq_true', decide_eq_false_iff_not] at h
  cases t : l.top with
  | true => rfl
  | false => have := h.2 t; simp at this

theorem stable_env : l.stable l.env = true := by simp [Layout.stable]
theorem stable_given {o : Nat} (h : l.own = some o) : l.stable l.given = true := by simp [Layout.stable, h]
theorem stable_base {o : Nat} (h : l.own = some o) {k : Nat} {q : Home} (e : l.homes[k]? = some q) : l.stable q.base = true := by
  have : l.homes.any (fun p => decide (p.base = q.base)) = true := List.any_eq_true.2 ⟨q, List.mem_of_getElem? e, by simp⟩
  simp [Layout.stable, h, this]

theorem counted_of {r b n : Nat} (h : (r, b, n) ∈ l.ups) : l.counted r = true := List.any_eq_true.2 ⟨_, h, by simp⟩

/-- A register that nothing else is counted from, or is known of: it may have anything in it, the same in both if it is not only the first's. -/
theorem Regs.put (f : Regs lay x g l made known vals vals' exc exc') (t : Sound l) {d : Nat} (s : l.stable d = false) (c : l.counted d = false) (o : l.own ≠ some d)
    {v v' : Value} (h : l.hidden d = false → x.names.ren.same v v') (m : d = l.given → l.hidden d = false) :
    Regs lay x g l made known (vals.setIfInBounds d v) (vals'.setIfInBounds d v') exc exc' := by
  have ne : ∀ b, l.stable b = true → b ≠ d := fun b h e => by rw [e, s] at h; cases h
  have env := ne _ stable_env
  refine ⟨by rw [Array.size_setIfInBounds]; exact f.size, by rw [Array.size_setIfInBounds]; exact f.size', fun r hr => ?_, f.exc, ?_, ?_, fun r hr b n hu => ?_, fun hm q hq => ?_⟩
  · by_cases e : r = d
    · subst e
      rw [val_set, val_set, f.size, f.size']
      split
      · exact h hr
      · exact f.same r hr
    · rw [val_set_other e, val_set_other e]; exact f.same r hr
  · by_cases e : l.given = d
    · have hd := m e.symm
      have top := top_of_shown (e ▸ hd)
      rw [(t.top top).1, ← e]
      refine ⟨_, rfl, ?_⟩
      rw [val_set, val_set, f.size, f.size']
      split
      · exact h hd
      · exact f.same _ (e ▸ hd)
    · rw [val_set_other e, val_set_other e]; exact f.around
  · by_cases e : l.given = d
    · have top := top_of_shown (e ▸ m e.symm)
      intro q i; rw [(t.top top).2] at i; cases i
    · rw [val_set_other e, val_set_other env]; exact f.fits
  · have : r ≠ d := fun e => by have := counted_of hu; rw [e, c] at this; cases this
    rw [val_set_other this, val_set_other (ne _ (t.ups _ _ _ hu))]; exact f.known r hr b n hu
  · obtain ⟨ω, E, e₁, e₂, e₃, e₄⟩ := f.own hm q hq
    refine ⟨ω, E, ?_, ?_, e₃, fun k p hp => ?_⟩
    · rw [val_set_other (fun e => o (by rw [← e]; exact hq))]; exact e₁
    · rw [val_set_other (ne _ (stable_given hq))]; exact e₂
    · rw [val_set_other (ne _ (stable_base hq hp))]; exact e₄ k p hp

theorem free_ok {d : Nat} (h : l.free d = true) : d < l.values ∧ l.hidden d = false ∧ l.stable d = false ∧ l.counted d = false := by
  simp only [Layout.free, Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true'] at h
  exact ⟨h.1.1.1, h.1.1.2, h.1.2, h.2⟩

theorem own_hidden {o : Nat} (h : l.own = some o) : l.hidden o = true := by simp [Layout.hidden, h]

/-- Both write a register that is no one's in particular. -/
theorem Regs.write (f : Regs lay x g l made known vals vals' exc exc') (t : Sound l) {d : Nat} (h : l.free d = true) {v v' : Value} (s : x.names.ren.same v v') :
    Regs lay x g l made known (vals.setIfInBounds d v) (vals'.setIfInBounds d v') exc exc' := by
  obtain ⟨_, a, b, c⟩ := free_ok h
  exact f.put t b c (fun e => by rw [own_hidden e] at a; cases a) (fun _ => s) fun _ => a

/-- One of the two writes a register that is only for functions' objects. -/
theorem Regs.first (f : Regs lay x g l made known vals vals' exc exc') (t : Sound l) {d : Nat} (h : d = l.held ∨ d = l.called) (v : Value) :
    Regs lay x g l made known (vals.setIfInBounds d v) vals' exc exc' := by
  have ap : Apart l d := by rcases h with rfl | rfl <;> first | exact t.held | exact t.called
  have hid : l.hidden d = true := by rcases h with rfl | rfl <;> simp [Layout.hidden]
  have o : l.own ≠ some d := fun e => by
    have := t.own d e
    rcases h with h | h
    · exact this.2.1 h
    · exact this.2.2 h
  have r := f.put t ap.stable ap.counted o (v := v) (v' := val vals' d) (fun e => by rw [hid] at e; cases e) fun e => absurd e ap.given
  have same : vals'.setIfInBounds d (val vals' d) = vals' := by
    apply Array.ext_getElem?
    intro i
    rw [Array.getElem?_setIfInBounds]
    split
    · next e => subst e; split
                · next q => simp [val, q]
                · next q => simp [q]
    · rfl
  rw [same] at r; exact r

theorem Regs.second (f : Regs lay x g l made known vals vals' exc exc') (t : Sound l) (v : Value) :
    Regs lay x g l made known vals (vals'.setIfInBounds l.called v) exc exc' := by
  have hid : l.hidden l.called = true := by simp [Layout.hidden]
  refine { f with size' := by rw [Array.size_setIfInBounds]; exact f.size', same := fun r h => ?_, around := ?_ }
  · rw [val_set_other (fun e => by rw [e, hid] at h; cases h)]; exact f.same r h
  · rw [val_set_other (fun e => t.called.given e.symm)]; exact f.around

/-- Both make a record, and know how far out others are from it. -/
theorem Regs.record (f : Regs lay x g l made known vals vals' exc exc') (t : Sound l) {d p : Nat} (lt : d < l.values) (hid : l.hidden d = false) (env : d ≠ l.env)
    (j : justified l known d p = true)
    (s : l.stable d = false ∨ (made = false ∧ ∀ r b n, (r, b, n) ∈ l.ups → b = d → r ∉ known)) {i i' : Nat} (e : x.names.ren.same (.record i) (.record i'))
    (hp : x.par i = some (val vals p)) :
    Regs lay x g l made (d :: known) (vals.setIfInBounds d (.record i)) (vals'.setIfInBounds d (.record i')) exc exc' := by
  have base : ∀ r ∈ known, ∀ b n, (r, b, n) ∈ l.ups → b ≠ d := fun r hr b n hu q => by
    rcases s with s | s
    · have := t.ups _ _ _ hu; rw [q, s] at this; cases this
    · exact s.2 r b n hu q hr
  have now : ∀ b n, (d, b, n) ∈ l.ups → Walk x.par n (.record i) (val vals b) ∧ b ≠ d := fun b n hu => by
    have := List.all_eq_true.1 j _ hu
    simp only [ne_eq, not_true_eq_false, decide_false, Bool.false_or, Bool.and_eq_true, decide_eq_true_eq] at this
    obtain ⟨⟨n0, bd⟩, up⟩ := this
    obtain ⟨n, rfl⟩ : ∃ k, n = k + 1 := ⟨n - 1, by omega⟩
    exact ⟨⟨_, hp, f.upTo up⟩, bd⟩
  refine ⟨by rw [Array.size_setIfInBounds]; exact f.size, by rw [Array.size_setIfInBounds]; exact f.size', fun r hr => ?_, f.exc, ?_, ?_, fun r hr b n hu => ?_, fun hm q hq => ?_⟩
  · by_cases c : r = d
    · subst c; rw [val_set_same (by rw [f.size]; exact lt), val_set_same (by rw [f.size']; exact lt)]; exact e
    · rw [val_set_other c, val_set_other c]; exact f.same r hr
  · by_cases c : l.given = d
    · have top := top_of_shown (c ▸ hid)
      rw [(t.top top).1, c, val_set_same (by rw [f.size]; exact lt), val_set_same (by rw [f.size']; exact lt)]
      exact ⟨_, rfl, e⟩
    · rw [val_set_other c, val_set_other c]; exact f.around
  · by_cases c : l.given = d
    · have top := top_of_shown (c ▸ hid)
      intro q i; rw [(t.top top).2] at i; cases i
    · rw [val_set_other c, val_set_other (fun q => env q.symm)]; exact f.fits
  · by_cases c : r = d
    · subst c
      obtain ⟨w, bd⟩ := now b n hu
      rw [val_set_same (by rw [f.size]; exact lt), val_set_other bd]; exact w
    · have hr : r ∈ known := (List.mem_cons.1 hr).resolve_left c
      rw [val_set_other c, val_set_other (base r hr b n hu)]; exact f.known r hr b n hu
  · rcases s with s | s
    · have ne : ∀ b, l.stable b = true → b ≠ d := fun b h e => by rw [e, s] at h; cases h
      obtain ⟨ω, E, e₁, e₂, e₃, e₄⟩ := f.own hm q hq
      refine ⟨ω, E, ?_, ?_, e₃, fun k p hp => ?_⟩
      · rw [val_set_other (fun e => by rw [← e, own_hidden hq] at hid; cases hid)]; exact e₁
      · rw [val_set_other (ne _ (stable_given hq))]; exact e₂
      · rw [val_set_other (ne _ (stable_base hq hp))]; exact e₄ k p hp
    · rw [s.1] at hm; cases hm

/-- The first makes the record of the functions it keeps. -/
theorem Regs.keeps (f : Regs lay x g l made known vals vals' exc exc') (t : Sound l) {o : Nat} (ho : l.own = some o) {ω : Nat}
    (hp : x.par ω = some (val vals l.given)) (hh : x.home ω = some (g, fun k => match l.homes[k]? with | some h => val vals h.base | none => .undef)) :
    Regs lay x g l true known (vals.setIfInBounds o (.record ω)) vals' exc exc' := by
  obtain ⟨ap, _, _⟩ := t.own o ho
  have ne : ∀ b, l.stable b = true → b ≠ o := fun b h e => by rw [e, ap.stable] at h; cases h
  refine ⟨by rw [Array.size_setIfInBounds]; exact f.size, f.size', fun r hr => ?_, f.exc, ?_, ?_, fun r hr b n hu => ?_, fun _ q hq => ?_⟩
  · rw [val_set_other (fun e => by rw [e, own_hidden ho] at hr; cases hr)]; exact f.same r hr
  · rw [val_set_other (fun e => ap.given e.symm)]; exact f.around
  · rw [val_set_other (fun e => ap.given e.symm), val_set_other (fun e => ap.env e.symm)]; exact f.fits
  · have : r ≠ o := fun e => by have := counted_of hu; rw [e, ap.counted] at this; cases this
    rw [val_set_other this, val_set_other (ne _ (t.ups _ _ _ hu))]; exact f.known r hr b n hu
  · rw [ho] at hq; cases hq
    refine ⟨ω, _, val_set_same (by rw [f.size]; exact ap.lt), by rw [val_set_other (fun e => ap.given e.symm)]; exact hp, hh, fun k h hk => ?_⟩
    rw [val_set_other (ne _ (stable_base ho hk))]
    simp only [hk]

end
end Js.Erase

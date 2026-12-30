/-
What is asked of a platform (`Uniform`, Real.lean) can be had: here is a small
one that has it all. Its objects are functions, numbered as they are made; a
call of one is a call of the function, and all else gives `undefined`.
-/
import Js.Real
namespace Js.Small

inductive Q where
  | asked (a : Asks)
  | done (r : Res Value)

/-- The function that is called, if one is -/
def called (w : Array Nat) : Asks → Option (Nat × Value × List Value)
  | .perform .call (.obj o _ :: this :: args) => w[o]?.map fun i => (i, this, args)
  | _ => none

/-- Of each object, which function it is of: that is all there is. -/
def platform : Platform (Array Nat) where
  Q := Q
  ask := .asked
  move q w := match q with
    | .done r => .done r w
    | .asked a => match called w a with
      | some (i, this, args) => .call i this args w .done
      | none => .done (.ok .undef) w
  error _ _ w := (.undef, w)
  function i _ w := (w.size, w.push i)
  plain _ _ w := (.undef, w)

def Alike (π : Names) (w w' : Array Nat) : Prop :=
  ∀ o o', π.ren.obj o o' → ∃ i i', w[o]? = some i ∧ w'[o']? = some i' ∧ π.fn i i'

def AlikeQ (π : Names) : Q → Q → Prop
  | .asked a, .asked a' => likeAsks π a a'
  | .done r, .done r' => likeRes π r r'
  | _, _ => False

theorem likeRes_grows {π π' : Names} (l : π.Le π') {r r' : Res Value} (h : likeRes π r r') : likeRes π' r r' := by
  cases r <;> cases r' <;> first | exact l.1.same h | exact h.elim

theorem likeAsks_grows {π π' : Names} (l : π.Le π') {a a' : Asks} (h : likeAsks π a a') : likeAsks π' a a' := by
  cases a <;> cases a' <;> first | exact h.elim | skip
  · exact ⟨l.1.same h.1, h.2⟩
  · exact ⟨l.1.same h.1, l.1.same h.2⟩
  · exact ⟨l.1.same h.1, l.1.same h.2⟩
  · exact ⟨h.1, l.1.all h.2⟩

theorem keeps_refl (π : Names) : π.Keeps π := ⟨fun _ _ => .rfl, fun _ _ => .rfl⟩

/-- What is called is so in both. -/
theorem called_alike {π : Names} {w w' : Array Nat} (g : Alike π w w') {a a' : Asks} (h : likeAsks π a a') :
    match called w a, called w' a' with
    | some (i, this, args), some (i', this', args') => π.fn i i' ∧ π.ren.same this this' ∧ π.ren.all args args'
    | none, none => True
    | _, _ => False := by
  cases a <;> cases a' <;> first | exact h.elim | trivial | skip
  next op args op' args' =>
  obtain ⟨rfl, h⟩ := h
  cases op <;> first | trivial | skip
  match args, args', h with
  | [], [], _ => trivial
  | [a], [a'], _ => cases a <;> cases a' <;> trivial
  | a :: b :: as, a' :: b' :: as', h =>
    cases a <;> cases a' <;> first | trivial | (exact h.1.elim) | skip
    next o c o' c' =>
    obtain ⟨i, i', e, e', f⟩ := g o o' h.1.1
    simp only [called, e, e', Option.map_some]
    exact ⟨f, h.2.1, h.2.2⟩

/-- The names with one more object and one more function in both -/
def more (π : Names) (o o' i i' : Nat) (n : ∀ b, ¬π.ren.obj o b) (n' : ∀ a, ¬π.ren.obj a o') : Names where
  ren := {
    obj := fun a b => π.ren.obj a b ∨ (a = o ∧ b = o')
    rec_ := π.ren.rec_
    one_obj := by
      rintro a b c d (h | ⟨rfl, rfl⟩) (k | ⟨rfl, rfl⟩)
      · exact π.ren.one_obj h k
      · exact ⟨fun e => absurd (e ▸ h) (n b), fun e => absurd (e ▸ h) (n' a)⟩
      · exact ⟨fun e => absurd (e ▸ k) (n d), fun e => absurd (e ▸ k) (n' c)⟩
      · exact ⟨fun _ => rfl, fun _ => rfl⟩
    one_rec := π.ren.one_rec }
  fn := fun a b => π.fn a b ∨ (a = i ∧ b = i')

theorem kept {w : Array Nat} {o i j : Nat} (h : w[o]? = some i) : (w.push j)[o]? = some i := by
  have l : o < w.size := by
    rcases Nat.lt_or_ge o w.size with l | l
    · exact l
    · rw [Array.getElem?_eq_none l] at h; cases h
  rw [Array.getElem?_push_lt l, ← Array.getElem?_eq_getElem l]; exact h

theorem newest (w : Array Nat) (j : Nat) : (w.push j)[w.size]? = some j := by simp

/-- It has it all with something `more` besides, that is so of the second of two for good. -/
def uniformWith (named : Nat → Prop) (also : Names → Array Nat → Prop) (names : ∀ {π π' w}, (∀ a b, π'.ren.obj a b ↔ π.ren.obj a b) → also π w → also π' w)
    (grown : ∀ {π π' w} (i : Nat), (∀ a b, π'.ren.obj a b → π.ren.obj a b ∨ b = w.size) → also π w → also π' (w.push i)) : Uniform platform named where
  Alike π w w' := Alike π w w' ∧ also π w'
  AlikeQ := AlikeQ
  Is w o i := w[o]? = some i
  grows := by
    intro π π' q q' l h
    cases q <;> cases q' <;> first | exact h.elim | exact likeAsks_grows l h | exact likeRes_grows l h
  records := by
    intro π π' w w' l obj fn ⟨g, s⟩
    refine ⟨fun o o' h => ?_, names obj s⟩
    obtain ⟨i, i', e, e', f⟩ := g o o' ((obj o o').1 h)
    exact ⟨i, i', e, e', (fn i i').2 f⟩
  ask h := h
  move := by
    intro π w w' q q' g h
    refine ⟨π, .refl π, keeps_refl π, ?_⟩
    cases q <;> cases q' <;> first | exact h.elim | exact ⟨h, g⟩ | skip
    next a a' =>
    have c := called_alike g.1 h
    simp only [platform]
    cases e : called w a with
    | none => cases e' : called w' a' with
      | none => exact ⟨rfl, g⟩
      | some _ => rw [e, e'] at c; exact c.elim
    | some _ => cases e' : called w' a' with
      | none => rw [e, e'] at c; exact c.elim
      | some _ => rw [e, e'] at c; exact ⟨c.1, c.2.1, c.2.2, g, fun _ _ _ _ h => h⟩
  error := by intro π w w' _ _ g; exact ⟨π, .refl π, keeps_refl π, rfl, g⟩
  plain := by intro π w w' _ _ _ g _; exact ⟨π, .refl π, keeps_refl π, rfl, g⟩
  function := by
    intro π w w' i i' c ⟨g, s⟩ _ _
    have n : ∀ b, ¬π.ren.obj w.size b := fun b h => by
      obtain ⟨_, _, e, _⟩ := g _ _ h; simp at e
    have n' : ∀ a, ¬π.ren.obj a w'.size := fun a h => by
      obtain ⟨_, _, _, e, _⟩ := g _ _ h; simp at e
    refine ⟨more π w.size w'.size i i' n n', ⟨⟨fun _ _ => .inl, fun _ _ => id⟩, fun _ _ => .inl⟩, fun _ _ => .rfl, fun _ _ => .rfl, .inr ⟨rfl, rfl⟩, ?_, grown i' (fun _ _ h => h.imp id (·.2)) s⟩
    rintro o o' (h | ⟨rfl, rfl⟩)
    · obtain ⟨j, j', e, e', f⟩ := g o o' h
      exact ⟨j, j', kept e, kept e', .inl f⟩
    · exact ⟨i, i', newest w i, newest w' i', .inr ⟨rfl, rfl⟩⟩
  unseen := by
    intro π w w' i c ⟨g, s⟩
    refine ⟨fun o o' h => ?_, s⟩
    obtain ⟨j, j', e, e', f⟩ := g o o' h
    exact ⟨j, j', kept e, e', f⟩
  is := by intro _ i w _; exact newest w i
  is_move := by
    intro w o i q h
    cases q with
    | done r => exact h
    | asked a =>
      simp only [platform]
      cases called w a <;> exact h
  is_error _ _ h := h
  is_plain _ _ h := h
  is_function _ _ h := kept h
  call := by
    intro w o i this args h
    exact ⟨.done, by simp only [platform, called, h, Option.map_some], fun _ _ => rfl⟩

def uniform (named : Nat → Prop) : Uniform platform named := uniformWith named (fun _ _ => True) (fun _ _ => trivial) fun _ _ _ => trivial

end Js.Small

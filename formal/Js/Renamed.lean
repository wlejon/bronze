/-
Values that are the same but for which object is which: what one program calls
the object 5 may be 7 in another that made two more before it.

`like_perform`: an operation on operands that are the same so gives results
that are, on every two hosts that do.
-/
import Js.Simulate
namespace Js

/-- Which object, and which record, of one program is which of another -/
structure Renaming where
  obj : Nat → Nat → Prop
  rec_ : Nat → Nat → Prop
  one_obj : ∀ {a b c d}, obj a b → obj c d → (a = c ↔ b = d)
  one_rec : ∀ {a b c d}, rec_ a b → rec_ c d → (a = c ↔ b = d)

namespace Renaming

def same (π : Renaming) : Value → Value → Prop
  | .obj a c, .obj b c' => π.obj a b ∧ c = c'
  | .record a, .record b => π.rec_ a b
  | .obj .., _ | _, .obj .. | .record _, _ | _, .record _ => False
  | v, v' => v = v'

def Le (π π' : Renaming) : Prop := (∀ a b, π.obj a b → π'.obj a b) ∧ ∀ a b, π.rec_ a b → π'.rec_ a b

theorem Le.refl (π : Renaming) : Le π π := ⟨fun _ _ => id, fun _ _ => id⟩
theorem Le.trans {π π' π'' : Renaming} (a : Le π π') (b : Le π' π'') : Le π π'' :=
  ⟨fun x y h => b.1 x y (a.1 x y h), fun x y h => b.2 x y (a.2 x y h)⟩

theorem Le.same {π π' : Renaming} (l : Le π π') {v v' : Value} (h : π.same v v') : π'.same v v' := by
  cases v <;> cases v' <;> first | exact h | exact ⟨l.1 _ _ h.1, h.2⟩ | exact l.2 _ _ h

def swap (π : Renaming) : Renaming where
  obj a b := π.obj b a
  rec_ a b := π.rec_ b a
  one_obj h h' := (π.one_obj h h').symm
  one_rec h h' := (π.one_rec h h').symm

theorem same_swap {π : Renaming} {v v' : Value} : π.swap.same v' v ↔ π.same v v' := by
  cases v <;> cases v' <;> simp [same, swap, eq_comm]

variable {π : Renaming} {v v' u u' : Value}

theorem same_tag (h : π.same v v') : v.tag = v'.tag := by
  cases v <;> cases v' <;> first | rfl | exact h.elim | cases h

/-- What is neither an object nor a record is itself. -/
theorem same_eq (h : π.same v v') (o : v.tag ≠ .obj) (r : v.tag ≠ .record) : v = v' := by
  cases v <;> cases v' <;> first | exact h | exact h.elim | exact absurd rfl o | exact absurd rfl r

theorem same_lit (v : Value) (o : v.tag ≠ .obj) (r : v.tag ≠ .record) : π.same v v := by
  cases v <;> first | exact rfl | exact absurd rfl o | exact absurd rfl r

theorem same_boolean (h : π.same v v') : toBoolean v = toBoolean v' := by
  cases v <;> cases v' <;> first | rfl | exact h.elim | (cases h <;> rfl)

theorem same_typeOf (h : π.same v v') : typeOf v = typeOf v' := by
  cases v <;> cases v' <;> first | rfl | exact h.elim | (cases h <;> rfl) | (obtain ⟨_, rfl⟩ := h; rfl)

theorem same_nullish (h : π.same v v') : isNullish v = isNullish v' := by
  cases v <;> cases v' <;> first | rfl | exact h.elim | (cases h <;> rfl)

theorem same_undef (h : π.same v v') : (v == .undef) = (v' == .undef) := by
  cases v <;> cases v' <;> first | rfl | exact h.elim | (cases h <;> rfl)

theorem same_keyText (h : π.same v v') : keyText v = keyText v' := by
  cases v <;> cases v' <;> first | rfl | exact h.elim | (cases h <;> rfl)

theorem same_step (h : π.same v v') (up : Bool) : π.same (step up v) (step up v') := by
  cases v <;> cases v' <;> first | exact h | exact h.elim | (cases h <;> exact rfl)

/-- IsStrictlyEqual tells objects apart, and no more of them. -/
theorem same_strict (h : π.same v v') (k : π.same u u') : strictEqual v u = strictEqual v' u' := by
  by_cases o : v.tag = .obj ∨ v.tag = .record
  · by_cases p : u.tag = .obj ∨ u.tag = .record
    · cases v <;> cases v' <;> first | exact h.elim | (cases o <;> contradiction) | (cases h; done) | skip
      all_goals cases u <;> cases u' <;> first | exact k.elim | (cases p <;> contradiction) | (cases k; done) | skip
      · obtain ⟨h, rfl⟩ := h; obtain ⟨k, rfl⟩ := k
        rw [Bool.eq_iff_iff]
        simp only [strictEqual, beq_iff_eq, Value.obj.injEq, π.one_obj h k]
      · rfl
      · rfl
      · rw [Bool.eq_iff_iff]
        simp only [strictEqual, beq_iff_eq, Value.record.injEq]
        exact π.one_rec h k
    · have e := same_eq k (fun q => p (.inl q)) (fun q => p (.inr q)); subst e
      cases v <;> cases v' <;> first | exact h.elim | (cases o <;> contradiction) | (cases h; done) | skip
      all_goals cases u <;> first | rfl | exact absurd (.inl rfl) p | exact absurd (.inr rfl) p
  · have e := same_eq h (fun q => o (.inl q)) (fun q => o (.inr q)); subst e
    by_cases p : u.tag = .obj ∨ u.tag = .record
    · cases u <;> cases u' <;> first | exact k.elim | (cases p <;> contradiction) | (cases k; done) | skip
      all_goals cases v <;> first | rfl | exact absurd (.inl rfl) o | exact absurd (.inr rfl) o
    · have e := same_eq k (fun q => p (.inl q)) (fun q => p (.inr q)); subst e; rfl

theorem same_loose (h : π.same v v') (k : π.same u u') : looselyEqualPrimitive v u = looselyEqualPrimitive v' u' := by
  have t := same_strict h k
  have a := same_tag h
  have b := same_tag k
  by_cases e : v.tag = u.tag
  · have e' : v'.tag = u'.tag := by rw [← a, ← b]; exact e
    simp only [looselyEqualPrimitive, e, e', ite_true, t]
  · have e' : ¬v'.tag = u'.tag := by rw [← a, ← b]; exact e
    simp only [looselyEqualPrimitive, e, e', ite_false]
    cases v <;> cases v' <;> first | exact h.elim | skip
    all_goals cases u <;> cases u' <;> first | exact k.elim | skip
    all_goals first | rfl | (cases h <;> cases k <;> rfl) | (cases h <;> rfl) | (cases k <;> rfl)

/-- Lists of values, each the same -/
def all (π : Renaming) : List Value → List Value → Prop
  | [], [] => True
  | v :: vs, v' :: vs' => π.same v v' ∧ all π vs vs'
  | _, _ => False

theorem Le.all {π π' : Renaming} (l : Le π π') : ∀ {vs vs' : List Value}, π.all vs vs' → π'.all vs vs'
  | [], [], _ => trivial
  | _ :: _, _ :: _, h => ⟨l.same h.1, l.all h.2⟩

theorem all_last {d : Value} (h : π.same d d) : ∀ {vs vs' : List Value}, π.all vs vs' → π.same (vs.getLastD d) (vs'.getLastD d)
  | [], [], _ => h
  | [_], [_], k => k.1
  | _ :: _ :: _, _ :: _ :: _, k => by
    have := all_last h k.2
    simpa only [List.getLastD_cons] using this
  | [_], _ :: _ :: _, k => k.2.elim
  | _ :: _ :: _, [_], k => k.2.elim

end Renaming

/-! ## Two programs up to a renaming -/

/-- What holds between the states of two programs whenever the platform is asked for something -/
structure Likeness (W₁ W₂ X : Type) where
  ren : X → Renaming
  good : X → W₁ → W₂ → Prop
  step : X → W₁ → W₂ → X → W₁ → W₂ → Prop
  refl : ∀ {x a b}, good x a b → step x a b x a b
  trans : ∀ {x a b y c d z e f}, step x a b y c d → step y c d z e f → step x a b z e f
  grows : ∀ {x a b y c d}, step x a b y c d → (ren x).Le (ren y)

variable {W₁ W₂ X : Type} {L : Likeness W₁ W₂ X} {α₁ α₂ β₁ β₂ : Type}

def LikeRes (E : α₁ → α₂ → Prop) (π : Renaming) : Res α₁ → Res α₂ → Prop
  | .ok a, .ok b => E a b
  | .thr v, .thr v' => π.same v v'
  | _, _ => False

/-- Where `m₁` ends, `m₂` does with enough, alike. -/
def Like (L : Likeness W₁ W₂ X) (E : X → α₁ → α₂ → Prop) (x : X) (m₁ : M W₁ α₁) (m₂ : Nat → M W₂ α₂) : Prop :=
  ∀ a b, L.good x a b → ∀ r a', m₁ a = some (r, a') →
    ∃ y r' b' N, (∀ n, N ≤ n → m₂ n b = some (r', b')) ∧ LikeRes (E y) (L.ren y) r r' ∧ L.good y a' b' ∧ L.step x a b y a' b'

/-- The same value, of a kind that has no objects in it -/
def Equal {X α : Type} (_ : X) (a b : α) : Prop := a = b

def Likeness.Same (L : Likeness W₁ W₂ X) (x : X) (v v' : Value) : Prop := (L.ren x).same v v'

theorem Like.pure {E : X → α₁ → α₂ → Prop} {x : X} {v : α₁} {v' : α₂} (e : E x v v') :
    Like L E x (Pure.pure v) (fun _ => Pure.pure v') := by
  intro a b g r a' q
  cases q
  exact ⟨x, .ok v', b, 0, fun _ _ => rfl, e, g, L.refl g⟩

theorem Like.none {E : X → α₁ → α₂ → Prop} {x : X} (m : Nat → M W₂ α₂) : Like L E x (fun _ => Option.none) m := by
  intro _ _ _ _ _ e; cases e

theorem Like.imp {E F : X → α₁ → α₂ → Prop} {x : X} {m₁ : M W₁ α₁} {m₂ : Nat → M W₂ α₂} (p : Like L E x m₁ m₂)
    (q : ∀ y v v', E y v v' → F y v v') : Like L F x m₁ m₂ := by
  intro a b g r a' e
  obtain ⟨y, r', b', N, h, k, g', s⟩ := p a b g r a' e
  refine ⟨y, r', b', N, h, ?_, g', s⟩
  cases r <;> cases r' <;> first | exact q _ _ _ k | exact k

theorem Like.bind {E : X → α₁ → α₂ → Prop} {F : X → β₁ → β₂ → Prop} {x : X} {m₁ : M W₁ α₁} {m₂ : Nat → M W₂ α₂}
    {f₁ : α₁ → M W₁ β₁} {f₂ : Nat → α₂ → M W₂ β₂} (p : Like L E x m₁ m₂)
    (q : ∀ y v v', (L.ren x).Le (L.ren y) → E y v v' → Like L F y (f₁ v) (fun n => f₂ n v')) :
    Like L F x (m₁ >>= f₁) (fun n => m₂ n >>= f₂ n) := by
  intro a b g r a' e
  simp only [Bind.bind, M.bind] at e ⊢
  cases e₁ : m₁ a with
  | none => rw [e₁] at e; cases e
  | some v =>
    obtain ⟨v, a₁⟩ := v
    obtain ⟨y, v', b₁, N, h₁, k, g₁, s₁⟩ := p a b g _ _ e₁
    rw [e₁] at e
    cases v with
    | ok v =>
      cases v' with
      | thr _ => exact k.elim
      | ok v' =>
        obtain ⟨z, r', b₂, K, h₂, k₂, g₂, s₂⟩ := q y v v' (L.grows s₁) k a₁ b₁ g₁ _ _ e
        exact ⟨z, r', b₂, N + K, fun n l => by rw [h₁ n (by omega)]; exact h₂ n (by omega), k₂, g₂, L.trans s₁ s₂⟩
    | thr v =>
      cases v' with
      | ok _ => exact k.elim
      | thr v' =>
        cases e
        exact ⟨y, .thr v', b₁, N, fun n l => by rw [h₁ n l], k, g₁, s₁⟩

/-- Whether it is one that is given the scopes of a function -/
def HostOp.ofScopes : HostOp → Bool
  | .closure _ | .direct _ => true
  | _ => false

def Op.ofScopes : Op → Bool
  | .host op => op.ofScopes
  | _ => false

/-- What the hosts of two programs have to do alike for all operations to -/
structure HostLike (L : Likeness W₁ W₂ X) (h₁ : Host W₁) (h₂ : Nat → Host W₂) : Prop where
  toPrimitive : ∀ x v v' hint, L.Same x v v' → Like L L.Same x (h₁.toPrimitive v hint) (fun n => (h₂ n).toPrimitive v' hint)
  instanceOf : ∀ x a a' b b', L.Same x a a' → L.Same x b b' → Like L Equal x (h₁.instanceOf a b) (fun n => (h₂ n).instanceOf a' b')
  has : ∀ x a a' b b', L.Same x a a' → L.Same x b b' → Like L Equal x (h₁.has a b) (fun n => (h₂ n).has a' b')
  fail : ∀ x k m, Like L (fun _ (_ _ : Value) => False) x (Js.fail h₁ k m) (fun n => Js.fail (h₂ n) k m)
  perform : ∀ x op args args', op.ofScopes = false → (L.ren x).all args args' →
    Like L L.Same x (h₁.perform op args) (fun n => (h₂ n).perform op args')

section
open Renaming
variable {h₁ : Host W₁} {h₂ : Nat → Host W₂} (H : HostLike L h₁ h₂) {x : X} {a a' b b' : Value}
include H

theorem like_fail {E : X → α₁ → α₂ → Prop} (k : ErrorKind) (m : String) : Like L E x (Js.fail h₁ k m) (fun n => Js.fail (h₂ n) k m) := by
  intro a b g r a' e
  cases e
  obtain ⟨y, r', b', N, h, k', g', s⟩ := H.fail x k m a b g _ _ rfl
  cases r' with
  | ok _ => exact k'.elim
  | thr v' =>
    refine ⟨y, .thr v', b', N, fun n l => ?_, k', g', s⟩
    have := h n l
    simp only [Js.fail, Option.some.injEq, Prod.mk.injEq, Res.thr.injEq] at this ⊢
    exact this

theorem like_toPrimitive (e : L.Same x a a') (hint : Hint) :
    Like L L.Same x (toPrimitive h₁ a hint) (fun n => toPrimitive (h₂ n) a' hint) := by
  cases a <;> cases a' <;> first | exact e.elim | exact H.toPrimitive x _ _ hint e | exact .pure e

theorem like_primitiveToNumber (e : L.Same x a a') : Like L Equal x (primitiveToNumber h₁ a) (fun n => primitiveToNumber (h₂ n) a') := by
  cases a <;> cases a' <;> first | exact e.elim | exact like_fail H _ _ | (cases e <;> exact .pure rfl) | exact .pure rfl

theorem like_primitiveToString (e : L.Same x a a') : Like L Equal x (primitiveToString h₁ a) (fun n => primitiveToString (h₂ n) a') := by
  cases a <;> cases a' <;> first | exact e.elim | exact like_fail H _ _ | (cases e <;> exact .pure rfl) | exact .pure rfl

theorem like_toNumber (e : L.Same x a a') : Like L Equal x (toNumber h₁ a) (fun n => toNumber (h₂ n) a') :=
  (like_toPrimitive H e .number).bind fun _ _ _ _ e => like_primitiveToNumber H e

/-- ToNumeric gives a Number or a BigInt, which is no object. -/
theorem like_toNumeric (e : L.Same x a a') : Like L Equal x (toNumeric h₁ a) (fun n => toNumeric (h₂ n) a') := by
  refine (like_toPrimitive H e .number).bind fun y p p' _ e => ?_
  have other : Like L Equal y (primitiveToNumber h₁ p >>= fun n => Pure.pure (Value.num n))
      (fun n => primitiveToNumber (h₂ n) p' >>= fun n => Pure.pure (Value.num n)) :=
    (like_primitiveToNumber H e).bind fun _ _ _ _ e => by cases e; exact .pure rfl
  cases p <;> cases p' <;> first | exact e.elim | (cases e; done) | (cases e <;> exact .pure rfl) | exact other

/-- The same, saying that what it gives is no object -/
theorem like_toNumericSame (e : L.Same x a a') :
    Like L (fun _ v v' => v = v' ∧ v.tag ≠ .obj ∧ v.tag ≠ .record) x (toNumeric h₁ a) (fun n => toNumeric (h₂ n) a') := by
  refine (like_toPrimitive H e .number).bind fun y p p' _ e => ?_
  have no : ∀ n : Num, (Value.num n).tag ≠ .obj ∧ (Value.num n).tag ≠ .record := fun _ => ⟨nofun, nofun⟩
  have big : ∀ n : Int, (Value.big n).tag ≠ .obj ∧ (Value.big n).tag ≠ .record := fun _ => ⟨nofun, nofun⟩
  have other : Like L (fun _ v v' => v = v' ∧ v.tag ≠ .obj ∧ v.tag ≠ .record) y (primitiveToNumber h₁ p >>= fun n => Pure.pure (Value.num n))
      (fun n => primitiveToNumber (h₂ n) p' >>= fun n => Pure.pure (Value.num n)) :=
    (like_primitiveToNumber H e).bind fun _ _ _ _ e => by cases e; exact .pure ⟨rfl, no _⟩
  cases p <;> cases p' <;> first | exact e.elim | (cases e; done) | (cases e <;> exact .pure ⟨rfl, big _⟩) | exact other

theorem like_numericSame (op : BinOp) (a b : Value) :
    Like L L.Same x (numericOperator h₁ op a b) (fun n => numericOperator (h₂ n) op a b) := by
  unfold numericOperator
  split
  · split <;> exact .pure rfl
  · split <;> first | exact .pure rfl | exact like_fail H _ _ | (split <;> first | exact like_fail H _ _ | exact .pure rfl)
  · exact like_fail H _ _

theorem like_lessPrimitive (e : L.Same x a a') (f : L.Same x b b') :
    Like L Equal x (lessPrimitive h₁ a b) (fun n => lessPrimitive (h₂ n) a' b') := by
  have numeric : Like L Equal x
      (toNumeric h₁ a >>= fun p => toNumeric h₁ b >>= fun q => match p, q with
        | .num a, .num b => Pure.pure (if a.isNaN || b.isNaN then Option.none else some (a.lt b))
        | .big a, .big b => Pure.pure (some (decide (a < b)))
        | .big a, .num b => Pure.pure (if b.isNaN then Option.none else some (bigAgainst a b == .lt))
        | .num a, .big b => Pure.pure (if a.isNaN then Option.none else some (bigAgainst b a == .gt))
        | _, _ => Pure.pure Option.none)
      (fun n => toNumeric (h₂ n) a' >>= fun p => toNumeric (h₂ n) b' >>= fun q => match p, q with
        | .num a, .num b => Pure.pure (if a.isNaN || b.isNaN then Option.none else some (a.lt b))
        | .big a, .big b => Pure.pure (some (decide (a < b)))
        | .big a, .num b => Pure.pure (if b.isNaN then Option.none else some (bigAgainst a b == .lt))
        | .num a, .big b => Pure.pure (if a.isNaN then Option.none else some (bigAgainst b a == .gt))
        | _, _ => Pure.pure Option.none) :=
    (like_toNumeric H e).bind fun _ _ _ l i => (like_toNumeric H (l.same f)).bind fun _ _ _ _ j => by
      cases i; cases j; split <;> exact .pure rfl
  cases a <;> cases a' <;> first | exact e.elim | (cases e; done) | skip
  all_goals cases b <;> cases b' <;> first | exact f.elim | (cases f; done) | skip
  all_goals first | (cases e; cases f; exact .pure rfl) | exact numeric

theorem like_isLessThan (e : L.Same x a a') (f : L.Same x b b') (left : Bool) :
    Like L Equal x (isLessThan h₁ a b left) (fun n => isLessThan (h₂ n) a' b' left) := by
  unfold isLessThan
  split
  · exact (like_toPrimitive H e .number).bind fun _ _ _ l e => (like_toPrimitive H (l.same f) .number).bind fun _ _ _ l f =>
      like_lessPrimitive H (l.same e) f
  · exact (like_toPrimitive H f .number).bind fun _ _ _ l f => (like_toPrimitive H (l.same e) .number).bind fun _ _ _ l e =>
      like_lessPrimitive H e (l.same f)

theorem like_isLooselyEqual (e : L.Same x a a') (f : L.Same x b b') :
    Like L Equal x (isLooselyEqual h₁ a b) (fun n => isLooselyEqual (h₂ n) a' b') := by
  unfold isLooselyEqual
  simp only [← same_tag e, ← same_tag f]
  split
  · exact .pure (same_strict e f)
  · exact .pure rfl
  · exact .pure rfl
  · exact .pure rfl
  · exact .pure rfl
  · exact (H.toPrimitive x _ _ .default e).bind fun _ _ _ l p => .pure (same_loose p (l.same f))
  · exact (H.toPrimitive x _ _ .default f).bind fun _ _ _ l p => .pure (same_loose (l.same e) p)
  · exact .pure (same_loose e f)

omit H in
/-- What tells no object apart is the same in both. -/
theorem same_bool (b : Bool) : L.Same x (.bool b) (.bool b) := rfl

theorem like_binary (op : BinOp) (e : L.Same x a a') (f : L.Same x b b') :
    Like L L.Same x (binary h₁ op a b) (fun n => binary (h₂ n) op a' b') := by
  have apply : Like L L.Same x (applyOperator h₁ op a b) (fun n => applyOperator (h₂ n) op a' b') := by
    unfold applyOperator
    split
    · refine (like_toPrimitive H e .default).bind fun y p p' l e => (like_toPrimitive H (l.same f) .default).bind fun z q q' l f => ?_
      have e : L.Same z p p' := l.same e
      simp only [← same_tag e, ← same_tag f]
      split
      · exact (like_primitiveToString H e).bind fun _ _ _ l i => (like_primitiveToString H (l.same f)).bind fun _ _ _ _ j => by
          cases i; cases j; exact .pure rfl
      · exact (like_toNumeric H e).bind fun _ _ _ l i => (like_toNumeric H (l.same f)).bind fun _ _ _ _ j => by
          cases i; cases j; exact like_numericSame H op _ _
    · exact (like_toNumeric H e).bind fun _ _ _ l i => (like_toNumeric H (l.same f)).bind fun _ _ _ _ j => by
        cases i; cases j; exact like_numericSame H op _ _
  cases op
  case seq => exact .pure (congrArg Value.bool (same_strict e f))
  case sne => exact .pure (congrArg (fun b => Value.bool !b) (same_strict e f))
  case eq => exact (like_isLooselyEqual H e f).bind fun _ _ _ _ i => by cases i; exact .pure rfl
  case ne => exact (like_isLooselyEqual H e f).bind fun _ _ _ _ i => by cases i; exact .pure rfl
  case lt => exact (like_isLessThan H e f true).bind fun _ _ _ _ i => by cases i; exact .pure rfl
  case gt => exact (like_isLessThan H f e false).bind fun _ _ _ _ i => by cases i; exact .pure rfl
  case le => exact (like_isLessThan H f e false).bind fun _ _ _ _ i => by cases i; exact .pure rfl
  case ge => exact (like_isLessThan H e f true).bind fun _ _ _ _ i => by cases i; exact .pure rfl
  case «in» =>
    simp only [binary, ← same_tag f]
    split
    · exact (H.has x _ _ _ _ f e).bind fun _ _ _ _ i => by cases i; exact .pure rfl
    · exact like_fail H _ _
  case instanceOf =>
    simp only [binary, ← same_tag f]
    split
    · exact (H.instanceOf x _ _ _ _ e f).bind fun _ _ _ _ i => by cases i; exact .pure rfl
    · exact like_fail H _ _
  all_goals exact apply

theorem like_unary (op : UnOp) (e : L.Same x a a') : Like L L.Same x (unary h₁ op a) (fun n => unary (h₂ n) op a') := by
  cases op
  case void => exact .pure rfl
  case not => exact .pure (congrArg (fun b => Value.bool !b) (same_boolean e))
  case typeOf => exact .pure (congrArg text (same_typeOf e))
  case pos => exact (like_toNumber H e).bind fun _ _ _ _ i => by cases i; exact .pure rfl
  all_goals
    refine (like_toNumericSame H e).bind fun _ _ _ _ i => ?_
    obtain ⟨rfl, o, r⟩ := i
    split <;> first | exact .pure rfl | exact .pure (same_lit _ o r)

omit H in
/-- An access by a key whose text is known is one by that text in both. -/
theorem like_named (op : HostOp) : ∀ {args args' : List Value}, (L.ren x).all args args' →
    (op.named keyText args).1 = (op.named keyText args').1 ∧ (L.ren x).all (op.named keyText args).2 (op.named keyText args').2 := by
  intro args args' h
  cases op
  case getAt =>
    match args, args', h with
    | [], [], h => exact ⟨rfl, h⟩
    | [_], [_], h => exact ⟨rfl, h⟩
    | [a, k], [a', k'], h =>
      simp only [HostOp.named, ← same_keyText h.2.1]
      split
      · exact ⟨rfl, h.1, trivial⟩
      · exact ⟨rfl, h⟩
    | _ :: _ :: _ :: _, _ :: _ :: _ :: _, h => exact ⟨rfl, h⟩
  case setAt strict =>
    match args, args', h with
    | [], [], h => exact ⟨rfl, h⟩
    | [_], [_], h => exact ⟨rfl, h⟩
    | [_, _], [_, _], h => exact ⟨rfl, h⟩
    | [a, k, v], [a', k', v'], h =>
      simp only [HostOp.named, ← same_keyText h.2.1]
      split
      · exact ⟨rfl, h.1, h.2.2.1, trivial⟩
      · exact ⟨rfl, h⟩
    | _ :: _ :: _ :: _ :: _, _ :: _ :: _ :: _ :: _, h => exact ⟨rfl, h⟩
  all_goals exact ⟨rfl, h⟩

omit H in
theorem named_ofScopes {V : Type} (key : V → Option Str) (op : HostOp) (args : List V) : (op.named key args).1.ofScopes = op.ofScopes := by
  unfold HostOp.named
  split
  · split <;> rfl
  · split <;> rfl
  · rfl

/-- An operation on operands that are the same but for which object is which gives what is the same so. -/
theorem like_perform (o : Op) (n : o.ofScopes = false) {args args' : List Value} (h : (L.ren x).all args args') :
    Like L L.Same x (Js.perform h₁ o args) (fun n => Js.perform (h₂ n) o args') := by
  have key : ∀ {k k' : Value} {as as' : List Value}, L.Same x k k' → (L.ren x).all as as' →
      Like L L.Same x (if k.tag = .obj then h₁.perform .toKey as else Pure.pure k)
        (fun n => if k'.tag = .obj then (h₂ n).perform .toKey as' else Pure.pure k') := by
    intro k k' as as' e f
    rw [same_tag e]
    split
    · exact H.perform x _ _ _ rfl f
    · exact .pure e
  have nothing : Like L L.Same x (Pure.pure .undef) (fun _ => Pure.pure .undef) := .pure rfl
  cases o
  case host op =>
    obtain ⟨e, f⟩ := like_named op h
    simp only [Js.perform, ← e]
    refine (H.perform x _ _ _ (by rw [named_ofScopes]; exact n) f).bind fun _ _ _ l i => .pure ?_
    split
    · exact l.same (all_last (d := .undef) rfl f)
    · exact i
  case raise k m => exact like_fail H k m
  all_goals
    match args, args', h with
    | [], [], _ => exact .pure rfl
    | [a], [a'], h =>
      have h := h.1
      first
        | exact .pure rfl
        | exact like_unary H _ h
        | exact .pure (congrArg Value.bool (same_boolean h))
        | exact .pure (congrArg Value.bool (same_nullish h))
        | exact .pure (congrArg Value.bool (same_undef h))
        | exact .pure (congrArg (fun t => Value.bool (decide (t = .obj))) (same_tag h))
        | (simp only [Js.perform, same_tag h]; exact .pure rfl)
        | exact nothing
        | exact (like_toNumericSame H h).imp fun _ _ _ i => by obtain ⟨rfl, o, r⟩ := i; exact same_lit _ o r
        | exact .pure (same_step h _)
        | exact ((like_toPrimitive H h .string).bind fun _ _ _ _ i => like_primitiveToString H i).bind fun _ _ _ _ i => by cases i; exact .pure rfl
        | exact key (as := [_]) (as' := [_]) h ⟨h, trivial⟩
    | [a, b], [a', b'], h =>
      first
        | exact .pure rfl
        | exact like_binary H _ h.1 h.2.1
        | exact key h.2.1 h
        | (obtain ⟨e, f, _⟩ := h
           cases a <;> cases a' <;> first | exact e.elim | (cases e; done) | skip
           all_goals cases b <;> cases b' <;> first | exact f.elim | (cases f; done) | exact .pure rfl | (cases e; cases f; exact .pure rfl) | exact nothing)
    | a :: b :: _ :: _, a' :: b' :: _ :: _, _ =>
      first
        | exact nothing
        | (cases a <;> cases a' <;> first | exact nothing | (cases b <;> cases b' <;> exact nothing))

end

end Js

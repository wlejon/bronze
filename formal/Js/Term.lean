/-
What operations give that run no code of the program's, and the types of what
any operation gives: what is known of a run without knowing its values.

`quiet_perform`: of operands of the types that `isQuiet` asks for, an operation
gives the same in every host and changes nothing.
-/
import Js.Machine
namespace Js

/-- A host that does nothing. What is quiet is what it does with this one. -/
def silentHost : Host Unit where
  toPrimitive _ _ := pure .undef
  primitive v h w r w' e := by cases e; exact fun h => nomatch h
  error _ _ w := (.undef, w)
  instanceOf _ _ := pure false
  has _ _ := pure false
  perform _ _ := pure .undef

/-- What an operation gives, where it is quiet -/
def quiet (o : Op) (args : List Value) : Value :=
  match perform silentHost o args () with
  | some (.ok v, _) => v
  | _ => .undef

abbrev Tags := List Tag
def anyTag : Tags := [.undef, .null, .bool, .num, .str, .big, .sym, .obj, .record]
/-- Those that have a Number and a text of their own -/
def plainTags : Tags := [.undef, .null, .bool, .num, .str]
def bigTags : Tags := [.big, .undef, .null, .bool, .num, .str]
def primitiveTags : Tags := [.big, .sym, .undef, .null, .bool, .num, .str]
def within (a b : Tags) : Bool := a.all fun t => b.contains t
def noneTags : Tags := [.undef, .null]
def keyTags : Tags := [.undef, .null, .bool, .num, .str, .big, .sym, .record]

theorem mem_anyTag (t : Tag) : t ∈ anyTag := by cases t <;> decide
theorem within_mem {a b : Tags} (h : within a b = true) {t : Tag} (m : t ∈ a) : t ∈ b := by
  simp only [within, List.all_eq_true, List.contains_iff_mem] at h
  exact h t m

/-- Whether an operation runs no code and does not throw, of operands of these types -/
def isQuiet : Op → List Tags → Bool
  | .bin op, [a, b] => match op with
    | .seq | .sne => true
    | .«in» | .instanceOf => false
    | .eq | .ne => (within a primitiveTags && within b primitiveTags) || within a noneTags || within b noneTags
    | _ => within a plainTags && within b plainTags
  | .un op, [a] => match op with
    | .not | .typeOf | .void => true
    | .pos => within a plainTags
    | .neg | .bnot => within a bigTags
  | .truthy, [_] | .nullish, [_] | .isUndef, [_] | .isObject, [_] | .step _, [_] => true
  | .toNumeric, [a] | .toStr, [a] => within a bigTags
  | .concat, [_, _] => true
  | .toKey, [k] | .toKey, [_, k] => within k keyTags
  | _, _ => false

/-- The operands are of the types -/
def Tagged : List Value → List Tags → Prop
  | [], [] => True
  | v :: vs, t :: ts => v.tag ∈ t ∧ Tagged vs ts
  | _, _ => False

/-- It gives a value, the same with every host, and changes nothing. -/
def Settled (f : {W : Type} → Host W → M W Value) : Prop := ∃ u, ∀ {W : Type} (h : Host W), f h = M.pure u

/-- Closes a goal where a value is of a type it is not -/
macro "notag" p:ident : tactic => `(tactic| (exfalso; revert $p; simp [Value.tag, plainTags, bigTags, primitiveTags]; done))

section
variable {W : Type}

@[simp] theorem pure_bind' {α β : Type} (a : α) (f : α → M W β) : ((M.pure a : M W α) >>= f) = f a := rfl
@[simp] theorem pure_eq {α : Type} (a : α) : (pure a : M W α) = M.pure a := rfl

theorem toPrimitive_of {v : Value} (p : v.tag ≠ .obj) (h : Host W) (hint : Hint) : toPrimitive h v hint = M.pure v := by
  cases v <;> first | rfl | exact absurd rfl p

theorem plain_number {v : Value} (p : v.tag ∈ plainTags) : ∃ n, ∀ {W : Type} (h : Host W), primitiveToNumber h v = M.pure n := by
  cases v <;> first | exact ⟨_, fun _ => rfl⟩ | notag p

theorem plain_not_obj {v : Value} (p : v.tag ∈ plainTags) : v.tag ≠ .obj := by
  intro q; rw [q] at p; exact absurd p (by decide)
theorem big_not_obj {v : Value} (p : v.tag ∈ bigTags) : v.tag ≠ .obj := by
  intro q; rw [q] at p; exact absurd p (by decide)
theorem primitive_not_obj {v : Value} (p : v.tag ∈ primitiveTags) : v.tag ≠ .obj := by
  intro q; rw [q] at p; exact absurd p (by decide)

theorem plain_numeric {v : Value} (p : v.tag ∈ plainTags) : ∃ n, ∀ {W : Type} (h : Host W), toNumeric h v = M.pure (.num n) := by
  cases v <;> first | exact ⟨_, fun _ => rfl⟩ | notag p

theorem big_numeric {v : Value} (p : v.tag ∈ bigTags) :
    (∃ n, ∀ {W : Type} (h : Host W), toNumeric h v = M.pure (.num n)) ∨ ∃ i, ∀ {W : Type} (h : Host W), toNumeric h v = M.pure (.big i) := by
  cases v <;> first | exact .inl ⟨_, fun _ => rfl⟩ | exact .inr ⟨_, fun _ => rfl⟩ | notag p

theorem big_text {v : Value} (p : v.tag ∈ bigTags) : ∃ s, ∀ {W : Type} (h : Host W), primitiveToString h v = M.pure s := by
  cases v <;> first | exact ⟨_, fun _ => rfl⟩ | notag p

theorem plain_in_big {t : Tag} (p : t ∈ plainTags) : t ∈ bigTags := within_mem (a := plainTags) (by decide) p

theorem numeric_settled (op : BinOp) (a b : Num) : ∃ u, ∀ {W : Type} (h : Host W), numericOperator h op (.num a) (.num b) = M.pure u := by
  cases op <;> exact ⟨_, fun _ => rfl⟩

theorem apply_settled (op : BinOp) {a b : Value} (p : a.tag ∈ plainTags) (q : b.tag ∈ plainTags) :
    Settled fun h => applyOperator h op a b := by
  obtain ⟨m, em⟩ := plain_numeric p
  obtain ⟨n, en⟩ := plain_numeric q
  obtain ⟨s, es⟩ := big_text (plain_in_big p)
  obtain ⟨t, et⟩ := big_text (plain_in_big q)
  obtain ⟨u, eu⟩ := numeric_settled op m n
  by_cases o : op = .add
  · by_cases k : a.tag = .str ∨ b.tag = .str
    · exact ⟨.str (s ++ t), fun h => by
        simp only [applyOperator, o, ite_true, toPrimitive_of (plain_not_obj p), toPrimitive_of (plain_not_obj q), pure_bind', k, es, et, pure_eq]⟩
    · exact ⟨u, fun h => by
        rw [o] at eu
        simp only [applyOperator, o, ite_true, toPrimitive_of (plain_not_obj p), toPrimitive_of (plain_not_obj q), pure_bind', k, ite_false, em, en, eu]⟩
  · exact ⟨u, fun h => by simp only [applyOperator, o, ite_false, em, en, pure_bind', eu]⟩

theorem less_settled {a b : Value} (p : a.tag ∈ plainTags) (q : b.tag ∈ plainTags) :
    ∃ u, ∀ {W : Type} (h : Host W) (l : Bool), isLessThan h a b l = M.pure u := by
  have go : ∃ u, ∀ {W : Type} (h : Host W), lessPrimitive h a b = M.pure u := by
    cases a <;> first
      | notag p
      | (cases b <;> first
          | notag q
          | exact ⟨_, fun _ => rfl⟩)
  obtain ⟨u, eu⟩ := go
  refine ⟨u, fun h l => ?_⟩
  cases l <;> simp [isLessThan, toPrimitive_of (plain_not_obj p), toPrimitive_of (plain_not_obj q), eu]

theorem equal_settled {a b : Value} (p : a.tag ≠ .obj) (q : b.tag ≠ .obj) :
    ∀ {W : Type} (h : Host W), isLooselyEqual h a b = M.pure (looselyEqualPrimitive a b) := by
  intro W h
  cases a <;> first | (exact absurd rfl p) | (cases b <;> first | (exact absurd rfl q) | rfl)

/-- What is `undefined` or `null` is equal to nothing else, and no code runs to find that. -/
theorem equal_none {a b : Value} (p : a.tag ∈ noneTags ∨ b.tag ∈ noneTags) :
    ∃ u, ∀ {W : Type} (h : Host W), isLooselyEqual h a b = M.pure u := by
  rcases p with p | p
  · cases a <;> first
      | (cases b <;> exact ⟨_, fun _ => rfl⟩)
      | (exfalso; revert p; simp [Value.tag, noneTags]; done)
  · cases b <;> first
      | (cases a <;> exact ⟨_, fun _ => rfl⟩)
      | (exfalso; revert p; simp [Value.tag, noneTags]; done)

theorem equal_quiet {a b : Tags} {v w : Value}
    (q : ((within a primitiveTags && within b primitiveTags) || within a noneTags || within b noneTags) = true) (x : v.tag ∈ a) (y : w.tag ∈ b) :
    ∃ u, ∀ {W : Type} (h : Host W), isLooselyEqual h v w = M.pure u := by
  simp only [Bool.or_eq_true, Bool.and_eq_true] at q
  rcases q with (⟨p, q⟩ | q) | q
  · exact ⟨_, equal_settled (primitive_not_obj (within_mem p x)) (primitive_not_obj (within_mem q y))⟩
  · exact equal_none (.inl (within_mem q x))
  · exact equal_none (.inr (within_mem q y))

theorem within2 {a b : Tags} {v w : Value} {t : Tags} (q : (within a t && within b t) = true) (x : v.tag ∈ a) (y : w.tag ∈ b) :
    v.tag ∈ t ∧ w.tag ∈ t := by
  rw [Bool.and_eq_true] at q
  exact ⟨within_mem q.1 x, within_mem q.2 y⟩

theorem binary_settled (op : BinOp) {a b : Tags} {v w : Value} (q : isQuiet (.bin op) [a, b] = true) (x : v.tag ∈ a) (y : w.tag ∈ b) :
    Settled fun h => binary h op v w := by
  cases op
  case seq => exact ⟨_, fun _ => rfl⟩
  case sne => exact ⟨_, fun _ => rfl⟩
  case «in» => cases q
  case instanceOf => cases q
  case eq =>
    obtain ⟨u, e⟩ := equal_quiet q x y
    exact ⟨_, fun h => by simp only [binary, e, pure_bind', pure_eq]; rfl⟩
  case ne =>
    obtain ⟨u, e⟩ := equal_quiet q x y
    exact ⟨_, fun h => by simp only [binary, e, pure_bind', pure_eq]; rfl⟩
  case lt =>
    obtain ⟨p, q⟩ := within2 q x y
    obtain ⟨u, e⟩ := less_settled p q
    exact ⟨_, fun h => by simp only [binary, e, pure_bind', pure_eq]; rfl⟩
  case ge =>
    obtain ⟨p, q⟩ := within2 q x y
    obtain ⟨u, e⟩ := less_settled p q
    exact ⟨_, fun h => by simp only [binary, e, pure_bind', pure_eq]; rfl⟩
  case gt =>
    obtain ⟨p, q⟩ := within2 q x y
    obtain ⟨u, e⟩ := less_settled q p
    exact ⟨_, fun h => by simp only [binary, e, pure_bind', pure_eq]; rfl⟩
  case le =>
    obtain ⟨p, q⟩ := within2 q x y
    obtain ⟨u, e⟩ := less_settled q p
    exact ⟨_, fun h => by simp only [binary, e, pure_bind', pure_eq]; rfl⟩
  all_goals
    obtain ⟨p, q⟩ := within2 q x y
    exact apply_settled _ p q

theorem unary_settled (op : UnOp) {a : Tags} {v : Value} (q : isQuiet (.un op) [a] = true) (x : v.tag ∈ a) :
    Settled fun h => unary h op v := by
  cases op
  case void => exact ⟨_, fun _ => rfl⟩
  case not => exact ⟨_, fun _ => rfl⟩
  case typeOf => exact ⟨_, fun _ => rfl⟩
  case pos =>
    have p := within_mem q x
    obtain ⟨n, e⟩ := plain_number p
    exact ⟨.num n, fun h => by simp only [unary, toNumber, toPrimitive_of (plain_not_obj p), pure_bind', e, pure_eq]⟩
  all_goals
    rcases big_numeric (within_mem q x) with ⟨n, e⟩ | ⟨n, e⟩ <;>
      exact ⟨_, fun h => by simp only [unary, e, pure_bind', pure_eq]; rfl⟩

theorem settled {o : Op} {ts : List Tags} {args : List Value} (q : isQuiet o ts = true) (t : Tagged args ts) :
    Settled fun h => perform h o args := by
  match ts, args, t with
  | [], [], _ => cases o <;> cases q
  | [a], [v], ⟨x, _⟩ =>
    cases o with
    | un op => exact unary_settled op q x
    | truthy => exact ⟨_, fun _ => rfl⟩
    | nullish => exact ⟨_, fun _ => rfl⟩
    | toKey =>
      have p : v.tag ≠ .obj := fun e => absurd (within_mem q x) (by rw [e]; decide)
      exact ⟨v, fun h => by simp only [perform, p, ite_false, pure_eq]⟩
    | isUndef => exact ⟨_, fun _ => rfl⟩
    | isObject => exact ⟨_, fun _ => rfl⟩
    | step => exact ⟨_, fun _ => rfl⟩
    | toNumeric =>
      rcases big_numeric (within_mem q x) with ⟨n, e⟩ | ⟨n, e⟩ <;> exact ⟨_, fun h => e h⟩
    | toStr =>
      have p := within_mem q x
      obtain ⟨n, e⟩ := big_text p
      exact ⟨.str n, fun h => by simp only [perform, toStr, toPrimitive_of (big_not_obj p), pure_bind', e, pure_eq]⟩
    | _ => cases q
  | [a, b], [v, w], ⟨x, y, _⟩ =>
    cases o with
    | bin op => exact binary_settled op q x y
    | concat => cases v <;> cases w <;> exact ⟨_, fun _ => rfl⟩
    | toKey =>
      have p : w.tag ≠ .obj := fun e => absurd (within_mem q y) (by rw [e]; decide)
      exact ⟨w, fun h => by simp only [perform, p, ite_false, pure_eq]⟩
    | _ => cases q
  | _ :: _ :: _ :: _, _ :: _ :: _ :: _, _ => cases o <;> cases q

theorem quiet_perform {o : Op} {ts : List Tags} {args : List Value} (q : isQuiet o ts = true) (t : Tagged args ts) (h : Host W) (w : W) :
    perform h o args w = some (.ok (quiet o args), w) := by
  obtain ⟨u, e⟩ := settled q t
  replace e : ∀ {W : Type} (h : Host W), perform h o args = M.pure u := e
  have : quiet o args = u := by simp only [quiet, e silentHost, M.pure]
  rw [this, e h]; rfl
end

/-! ## The types of what an operation gives -/

/-- What the operation may give a value of, of operands of these types -/
def givesTags : Op → List Tags → Tags
  | .bin op, [a, b] => match op with
    | .seq | .sne | .eq | .ne | .lt | .gt | .le | .ge | .«in» | .instanceOf => [.bool]
    | .add =>
      if within a [.undef, .null, .bool, .num] && within b [.undef, .null, .bool, .num] then [.num] else [.num, .big, .str]
    | _ => if within a plainTags then [.num] else [.num, .big]
  | .un op, [a] => match op with
    | .not => [.bool]
    | .typeOf => [.str]
    | .void => [.undef]
    | .pos => [.num]
    | .neg | .bnot => if within a plainTags then [.num] else [.num, .big]
  | .truthy, [_] | .nullish, [_] | .isUndef, [_] | .isObject, [_] => [.bool]
  | .toStr, [_] => [.str]
  | .toNumeric, [a] => if within a plainTags then [.num] else [.num, .big]
  | .step _, [a] => a
  | .concat, [_, _] => [.str, .undef]
  | _, _ => anyTag

/-- Every value it gives is so. -/
def Always {W α : Type} (m : M W α) (P : α → Prop) : Prop := ∀ w a w', m w = some (.ok a, w') → P a

section
variable {W α β : Type} {P : α → Prop} {Q : β → Prop} (h : Host W)

theorem Always.pure {a : α} (p : P a) : Always (M.pure a : M W α) P := by
  intro w b w' e
  cases e
  exact p

theorem Always.fail {k : ErrorKind} {msg : String} : Always (Js.fail h k msg : M W α) P := by
  intro w b w' e
  cases e

theorem Always.bind {m : M W α} {f : α → M W β} (a : Always m P) (b : ∀ x, P x → Always (f x) Q) : Always (m >>= f) Q := by
  intro w y w' e
  have e : M.bind m f w = _ := e
  unfold M.bind at e
  split at e
  · cases e
  · next q => exact b _ (a _ _ _ q) _ _ _ e
  · cases e

theorem Always.any (m : M W α) : Always m fun _ => True := fun _ _ _ _ => trivial

theorem Always.imp {m : M W α} {P' : α → Prop} (a : Always m P) (p : ∀ x, P x → P' x) : Always m P' :=
  fun w b w' e => p _ (a w b w' e)

def numOrBig : Tags := [.num, .big]

theorem always_numeric (v : Value) : Always (toNumeric h v) fun r => r.tag ∈ numOrBig ∧ (v.tag ∈ plainTags → r.tag = .num) := by
  by_cases p : v.tag ∈ plainTags
  · obtain ⟨n, e⟩ := plain_numeric p
    rw [e h]
    exact Always.pure ⟨by simp [Value.tag, numOrBig], fun _ => rfl⟩
  · refine Always.bind (Always.any _) fun x _ => ?_
    split
    · exact Always.pure ⟨by simp [Value.tag, numOrBig], fun q => absurd q p⟩
    · exact Always.bind (Always.any _) fun n _ => Always.pure ⟨by simp [Value.tag, numOrBig], fun q => absurd q p⟩

/-- The operators that work on Numbers and BigInts -/
def BinOp.isArithmetic : BinOp → Bool
  | .seq | .sne | .eq | .ne | .lt | .gt | .le | .ge | .«in» | .instanceOf => false
  | _ => true

theorem always_operator (op : BinOp) (a b : Value) (s : op.isArithmetic = true) :
    Always (numericOperator h op a b) fun r => r.tag ∈ numOrBig ∧ (a.tag = .num → r.tag = .num) := by
  have n : ∀ n, (Value.num n).tag ∈ numOrBig := fun _ => by simp [Value.tag, numOrBig]
  have g : ∀ n, (Value.big n).tag ∈ numOrBig := fun _ => by simp [Value.tag, numOrBig]
  unfold numericOperator
  split
  · split <;> first | exact Always.pure ⟨n _, fun _ => rfl⟩ | (cases op <;> first | (cases s; done) | (exfalso; simp_all; done))
  · split <;> first
      | exact Always.pure ⟨g _, fun q => nomatch q⟩
      | exact Always.fail h
      | (split <;> first | exact Always.fail h | exact Always.pure ⟨g _, fun q => nomatch q⟩)
      | (cases op <;> first | (cases s; done) | (exfalso; simp_all; done))
  · exact Always.fail h

theorem always_apply (op : BinOp) {ta tb : Tags} {a b : Value} (ga : a.tag ∈ ta) (gb : b.tag ∈ tb) (s : op.isArithmetic = true) :
    Always (applyOperator h op a b) fun r => r.tag ∈ givesTags (.bin op) [ta, tb] := by
  have num : ∀ (x y : Value), Always (toNumeric h x >>= fun a => toNumeric h y >>= fun b => numericOperator h op a b)
      fun r => r.tag ∈ numOrBig ∧ (x.tag ∈ plainTags → r.tag = .num) := fun x y =>
    Always.bind (always_numeric h x) fun x' px => Always.bind (Always.any _) fun y' _ =>
      (always_operator h op x' y' s).imp fun r pr => ⟨pr.1, fun q => pr.2 (px.2 q)⟩
  by_cases o : op = .add
  · subst o
    simp only [givesTags]
    split
    · next k =>
      obtain ⟨ka, kb⟩ := within2 k ga gb
      have pa : a.tag ∈ plainTags := within_mem (a := [.undef, .null, .bool, .num]) (by decide) ka
      have pb : b.tag ∈ plainTags := within_mem (a := [.undef, .null, .bool, .num]) (by decide) kb
      have n : ¬(a.tag = .str ∨ b.tag = .str) := by
        rintro (q | q)
        · rw [q] at ka; exact absurd ka (by decide)
        · rw [q] at kb; exact absurd kb (by decide)
      simp only [applyOperator, ite_true, toPrimitive_of (plain_not_obj pa), toPrimitive_of (plain_not_obj pb), pure_bind', n, ite_false]
      exact (num a b).imp fun r pr => by rw [pr.2 pa]; decide
    · simp only [applyOperator, ite_true]
      refine Always.bind (Always.any _) fun x _ => Always.bind (Always.any _) fun y _ => ?_
      split
      · exact Always.bind (Always.any _) fun _ _ => Always.bind (Always.any _) fun _ _ => Always.pure (by simp [Value.tag])
      · exact (num x y).imp fun r pr => within_mem (a := numOrBig) (by decide) pr.1
  · have e : givesTags (.bin op) [ta, tb] = if within ta plainTags then [.num] else [.num, .big] := by
      cases op <;> first | (cases s; done) | (exact absurd rfl o) | rfl
    rw [e]
    simp only [applyOperator, o, ite_false]
    split
    · next k => exact (num a b).imp fun r pr => by rw [pr.2 (within_mem k ga)]; decide
    · exact (num a b).imp fun r pr => pr.1

theorem always_bool {m : M W α} {f : α → Bool} : Always (m >>= fun b => M.pure (.bool (f b))) fun r : Value => r.tag ∈ [Tag.bool] :=
  Always.bind (Always.any _) fun _ _ => Always.pure (by simp [Value.tag])

theorem always_unary (op : UnOp) {t : Tags} {v : Value} (g : v.tag ∈ t) : Always (unary h op v) fun r => r.tag ∈ givesTags (.un op) [t] := by
  have key : ∀ (f : Value → M W Value), (∀ n, ∃ m, f (.num n) = M.pure (.num m)) → (∀ n, ∃ m, f (.big n) = M.pure (.big m)) →
      Always (toNumeric h v >>= f) fun r => r.tag ∈ if within t plainTags then [Tag.num] else [.num, .big] := by
    intro f fn fb
    refine Always.bind (always_numeric h v) fun x ⟨p, q⟩ => ?_
    split
    · next k =>
      have q := q (within_mem k g)
      cases x <;> first | (cases q; done) | (obtain ⟨m, e⟩ := fn _; rw [e]; exact Always.pure (by simp [Value.tag]))
    · cases x <;> first
        | (exfalso; revert p; simp [Value.tag, numOrBig]; done)
        | (obtain ⟨m, e⟩ := fn _; rw [e]; exact Always.pure (by simp [Value.tag]))
        | (obtain ⟨m, e⟩ := fb _; rw [e]; exact Always.pure (by simp [Value.tag]))
  cases op
  case void => exact Always.pure (by simp [Value.tag, givesTags])
  case not => exact Always.pure (by simp [Value.tag, givesTags])
  case typeOf => exact Always.pure (by simp [Value.tag, givesTags, text])
  case pos => exact Always.bind (Always.any _) fun _ _ => Always.pure (by simp [Value.tag, givesTags])
  case neg => exact key _ (fun _ => ⟨_, rfl⟩) (fun _ => ⟨_, rfl⟩)
  case bnot => exact key _ (fun _ => ⟨_, rfl⟩) (fun _ => ⟨_, rfl⟩)

theorem always_binary (op : BinOp) {ta tb : Tags} {a b : Value} (ga : a.tag ∈ ta) (gb : b.tag ∈ tb) :
    Always (binary h op a b) fun r => r.tag ∈ givesTags (.bin op) [ta, tb] := by
  cases op
  case seq => exact Always.pure (by simp [Value.tag, givesTags])
  case sne => exact Always.pure (by simp [Value.tag, givesTags])
  case eq => exact always_bool
  case ne => exact always_bool
  case lt => exact always_bool
  case gt => exact always_bool
  case le => exact always_bool
  case ge => exact always_bool
  case «in» =>
    simp only [binary]
    split
    · exact always_bool
    · exact Always.fail h
  case instanceOf =>
    simp only [binary]
    split
    · exact always_bool
    · exact Always.fail h
  all_goals exact always_apply h _ ga gb rfl

theorem gives_tag (o : Op) {ts : List Tags} {args : List Value} (g : Tagged args ts) :
    Always (perform h o args) fun r => r.tag ∈ givesTags o ts := by
  have any : ∀ {m : M W Value}, Always m fun r => r.tag ∈ anyTag := fun _ _ _ _ => mem_anyTag _
  match ts, args, g with
  | [], [], _ => cases o <;> exact any
  | [t], [v], ⟨x, _⟩ =>
    cases o with
    | un op => exact always_unary h op x
    | truthy => exact Always.pure (by simp [Value.tag, givesTags])
    | nullish => exact Always.pure (by simp [Value.tag, givesTags])
    | isUndef => exact Always.pure (by simp [Value.tag, givesTags])
    | isObject => exact Always.pure (by simp [Value.tag, givesTags])
    | toStr => exact Always.bind (Always.any _) fun _ _ => Always.pure (by simp [Value.tag, givesTags])
    | step up => exact Always.pure (by cases v <;> exact x)
    | toNumeric =>
      refine (always_numeric h v).imp fun r p => ?_
      simp only [givesTags]
      split
      · next k => rw [p.2 (within_mem k x)]; simp
      · exact p.1
    | _ => exact any
  | [_, _], [_, _], ⟨x, y, _⟩ =>
    cases o with
    | bin op => exact always_binary h op x y
    | concat =>
      rename_i v w _
      cases v <;> cases w <;> exact Always.pure (by simp [Value.tag, givesTags])
    | _ => exact any
  | _ :: _ :: _ :: _, _ :: _ :: _ :: _, _ => cases o <;> exact any
end

end Js

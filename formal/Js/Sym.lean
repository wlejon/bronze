/-
Terms that stand for values: a symbol, a value, or what a quiet operation
(Term.lean) gives of terms. `eval ρ` is the value a term stands for where `ρ`
says what the symbols are.

Terms are kept in one form where two say the same (`mk1`, `mk2`), and a
condition on them is decided from their types and what is known (`known`).
-/
import Js.Term
import Js.Carry
import Js.Same
namespace Js

inductive T where
  | sym (n : Nat)
  | val (v : Value)
  | app1 (o : Op) (a : T)
  | app2 (o : Op) (a b : T)
  deriving DecidableEq, Repr, Hashable, Inhabited

instance : Lit T := ⟨.val⟩

abbrev Valuation := Nat → Value

namespace T

def eval (ρ : Valuation) : T → Value
  | .sym n => ρ n
  | .val v => v
  | .app1 o a => quiet o [a.eval ρ]
  | .app2 o a b => quiet o [a.eval ρ, b.eval ρ]

theorem eval_lit (ρ : Valuation) (v : Value) : eval ρ (lit v) = lit v := rfl

/-- What is known of each symbol's type -/
abbrev Kinds := Array Tags

/-- The symbols are of the types that are known of them. -/
def Fits (K : Kinds) (ρ : Valuation) : Prop := ∀ (i : Nat) (t : Tags), K[i]? = some t → (ρ i).tag ∈ t

def tags (K : Kinds) : T → Tags
  | .sym n => (K[n]?).getD anyTag
  | .val v => [v.tag]
  | .app1 o a => let ts := [a.tags K]; if isQuiet o ts then givesTags o ts else anyTag
  | .app2 o a b => let ts := [a.tags K, b.tags K]; if isQuiet o ts then givesTags o ts else anyTag

theorem quiet_tag {o : Op} {ts : List Tags} {args : List Value} (g : Tagged args ts) (q : isQuiet o ts = true) :
    (quiet o args).tag ∈ givesTags o ts :=
  gives_tag silentHost o g () _ _ (quiet_perform q g silentHost ())

theorem tags_ok {K : Kinds} {ρ : Valuation} (h : Fits K ρ) : ∀ t : T, (t.eval ρ).tag ∈ t.tags K
  | .sym n => by
    simp only [eval, tags]
    cases e : K[n]? with
    | none => exact mem_anyTag _
    | some t => exact h n t e
  | .val v => by simp [eval, tags]
  | .app1 o a => by
    simp only [eval, tags]
    split
    · next q => exact quiet_tag ⟨tags_ok h a, trivial⟩ q
    · exact mem_anyTag _
  | .app2 o a b => by
    simp only [eval, tags]
    split
    · next q => exact quiet_tag ⟨tags_ok h a, tags_ok h b, trivial⟩ q
    · exact mem_anyTag _

theorem tagged {K : Kinds} {ρ : Valuation} (h : Fits K ρ) : ∀ args : List T, Tagged (args.map (eval ρ)) (args.map (tags K))
  | [] => trivial
  | a :: rest => ⟨tags_ok h a, tagged h rest⟩

/-! ## One form -/

def one : T := .val (.num (Num.ofNat 1))
def not (a : T) : T := match a with
  | .val v => .val (quiet (.un .not) [v])
  | .app1 .truthy a => .app1 (.un .not) a
  | a => .app1 (.un .not) a

/-- `o` of a term -/
def mk1 (K : Kinds) (o : Op) (a : T) : T :=
  match a with
  | .val v => .val (quiet o [v])
  | a => match o with
    | .un .not => not a
    | .truthy => if within (a.tags K) [.bool] then a else .app1 o a
    | .toNumeric => if within (a.tags K) [.num, .big] then a else .app1 o a
    | .un .pos => if within (a.tags K) [.num] then a else .app1 o a
    | .step up => if within (a.tags K) [.num] then .app2 (.bin (if up then .add else .sub)) a one else .app1 o a
    | .un .void => .val .undef
    | .toStr => if within (a.tags K) [.str] then a else .app1 o a
    | .toKey => if within (a.tags K) keyTags then a else .app1 o a
    | o => .app1 o a

/-- `a == b`: with `undefined` or `null`, whether the other is one of them -/
def equal (a b : T) : T := match a, b with
  | a, .val .undef | a, .val .null => .app1 .nullish a
  | .val .undef, b | .val .null, b => .app1 .nullish b
  | a, b => .app2 (.bin .eq) a b

def mk2 (K : Kinds) (o : Op) (a b : T) : T :=
  match a, b with
  | .val v, .val w => .val (quiet o [v, w])
  | a, b => match o with
    | .bin .sne => not (.app2 (.bin .seq) a b)
    | .bin .eq => equal a b
    | .bin .ne => not (equal a b)
    | .toKey => if within (b.tags K) keyTags then b else .app2 o a b
    | .bin .seq => match b with
      | .val (.bool c) => if within (a.tags K) [.bool] then (if c then a else not a) else .app2 o a b
      | b => .app2 o a b
    | o => .app2 o a b

theorem eval_not (ρ : Valuation) (a : T) : (not a).eval ρ = quiet (.un .not) [a.eval ρ] := by
  unfold not
  split <;> rfl

theorem tag_bool {v : Value} (h : v.tag ∈ [Tag.bool]) : ∃ b, v = .bool b := by
  cases v <;> first | exact ⟨_, rfl⟩ | (exfalso; revert h; simp [Value.tag]; done)
theorem tag_str {v : Value} (h : v.tag ∈ [Tag.str]) : ∃ s, v = .str s := by
  cases v <;> first | exact ⟨_, rfl⟩ | (exfalso; revert h; simp [Value.tag]; done)
theorem eval_equal (ρ : Valuation) (a b : T) : (equal a b).eval ρ = quiet (.bin .eq) [a.eval ρ, b.eval ρ] := by
  unfold equal
  split
  · simp only [eval]; cases a.eval ρ <;> rfl
  · simp only [eval]; cases a.eval ρ <;> rfl
  · simp only [eval]; cases b.eval ρ <;> rfl
  · simp only [eval]; cases b.eval ρ <;> rfl
  · rfl
theorem tag_num {v : Value} (h : v.tag ∈ [Tag.num]) : ∃ n, v = .num n := by
  cases v <;> first | exact ⟨_, rfl⟩ | (exfalso; revert h; simp [Value.tag]; done)

theorem eval_mk1 {K : Kinds} {ρ : Valuation} (h : Fits K ρ) (o : Op) (a : T) : (mk1 K o a).eval ρ = quiet o [a.eval ρ] := by
  have m := tags_ok h a
  unfold mk1
  split
  · rfl
  · split
    · exact eval_not ρ a
    · split
      · next q => obtain ⟨b, e⟩ := tag_bool (within_mem q m); rw [e]; rfl
      · rfl
    · split
      · next q =>
        have q := within_mem q m
        revert q
        cases a.eval ρ <;> simp [Value.tag] <;> rfl
      · rfl
    · split
      · next q => obtain ⟨n, e⟩ := tag_num (within_mem q m); rw [e]; rfl
      · rfl
    · next up =>
      split
      · next q =>
        obtain ⟨n, e⟩ := tag_num (within_mem q m)
        simp only [eval, one, e]
        cases up <;> rfl
      · rfl
    · rfl
    · split
      · next q => obtain ⟨s, e⟩ := tag_str (within_mem q m); rw [e]; rfl
      · rfl
    · split
      · next q =>
        have p : (a.eval ρ).tag ≠ .obj := fun e => absurd (within_mem q m) (by rw [e]; decide)
        simp only [quiet, perform, p, ite_false]; rfl
      · rfl
    · rfl

theorem quiet_ne (v w : Value) : quiet (.bin .ne) [v, w] = quiet (.un .not) [quiet (.bin .eq) [v, w]] := by
  have : ∃ b, isLooselyEqual silentHost v w () = some (.ok b, ()) := by
    cases v <;> cases w <;> exact ⟨_, rfl⟩
  obtain ⟨b, e⟩ := this
  simp only [quiet, perform, binary, bind, M.bind, e]
  rfl

theorem eval_mk2 {K : Kinds} {ρ : Valuation} (h : Fits K ρ) (o : Op) (a b : T) :
    (mk2 K o a b).eval ρ = quiet o [a.eval ρ, b.eval ρ] := by
  have m := tags_ok h a
  unfold mk2
  split
  · rfl
  · split
    · rw [eval_not]; rfl
    · exact eval_equal ρ _ _
    · rw [eval_not, eval_equal]; exact (quiet_ne _ _).symm
    · split
      · next q =>
        have p : (b.eval ρ).tag ≠ .obj := fun e => absurd (within_mem q (tags_ok h b)) (by rw [e]; decide)
        simp only [quiet, perform, p, ite_false]; rfl
      · rfl
    · split
      · next c _ =>
        split
        · next q =>
          obtain ⟨b, e⟩ := tag_bool (within_mem q m)
          simp only [eval]
          cases c
          · simp only [Bool.false_eq_true, ite_false, eval_not, e]; cases b <;> rfl
          · simp only [ite_true, e]; cases b <;> rfl
        · rfl
      · rfl
    · rfl

/-- `o` of terms, where it is quiet -/
def mk (K : Kinds) (o : Op) (args : List T) : Option T :=
  if isQuiet o (args.map (tags K)) then
    match args with
    | [a] => some (mk1 K o a)
    | [a, b] => some (mk2 K o a b)
    | _ => none
  else none

theorem mk_ok {K : Kinds} {ρ : Valuation} (h : Fits K ρ) {o : Op} {args : List T} {t : T} (e : mk K o args = some t)
    {W : Type} (host : Host W) (w : W) : perform host o (args.map (eval ρ)) w = some (.ok (t.eval ρ), w) := by
  unfold mk at e
  split at e
  · next q =>
    rw [quiet_perform q (tagged h args) host w]
    split at e
    · cases e; rw [eval_mk1 h]; rfl
    · cases e; rw [eval_mk2 h]; rfl
    · cases e
  · cases e

end T

/-! ## Conditions -/

abbrev Fact := Cond T × Bool
def Fact.Holds (ρ : Valuation) (f : Fact) : Prop := (f.1.map (T.eval ρ)).holds = f.2

/-- The condition that a term is truthy, in one form, and whether it is the opposite of that -/
def canonTruthy : T → Cond T × Bool
  | .app1 (.un .not) a => let (c, f) := canonTruthy a; (c, !f)
  | .app1 .truthy a => canonTruthy a
  | .app1 .nullish a => (.nullish a, false)
  | .app2 (.bin .seq) a b => (.same a b, false)
  | t => (.truthy t, false)

def canon : Cond T → Cond T × Bool
  | .truthy t => canonTruthy t
  | c => (c, false)

theorem canonTruthy_ok (ρ : Valuation) : ∀ t : T,
    ((Cond.truthy t).map (T.eval ρ)).holds = (((canonTruthy t).1.map (T.eval ρ)).holds ^^ (canonTruthy t).2) := by
  intro t
  induction t with
  | sym n => simp [canonTruthy]
  | val v => simp [canonTruthy]
  | app1 o a ih =>
    unfold canonTruthy
    split
    · next e =>
      cases e
      have : ((Cond.truthy (T.app1 (.un .not) a)).map (T.eval ρ)).holds = !((Cond.truthy a).map (T.eval ρ)).holds := rfl
      rw [this, ih]
      simp only
      cases ((canonTruthy a).1.map (T.eval ρ)).holds <;> cases (canonTruthy a).2 <;> rfl
    · next e => cases e; exact ih
    · next e => cases e; simp only [Bool.xor_false]; rfl
    · next e => cases e
    · simp only [Bool.xor_false]
  | app2 o a b _ _ =>
    unfold canonTruthy
    split
    · next e => cases e
    · next e => cases e
    · next e => cases e
    · next e => cases e; simp only [Bool.xor_false]; rfl
    · simp only [Bool.xor_false]

theorem canon_ok (ρ : Valuation) (c : Cond T) : (c.map (T.eval ρ)).holds = (((canon c).1.map (T.eval ρ)).holds ^^ (canon c).2) := by
  cases c with
  | truthy t => exact canonTruthy_ok ρ t
  | _ => simp [canon]

/-- Whether a condition holds, as far as its terms' types say -/
def byTags (K : T.Kinds) : Cond T → Option Bool
  | .truthy (.val v) => some (toBoolean v)
  | .nullish (.val v) => some (isNullish v)
  | .same (.val v) (.val w) => some (strictEqual v w)
  | .truthy t => if within (t.tags K) [.undef, .null] then some false else if within (t.tags K) [.sym, .obj] then some true else none
  | .nullish t =>
    if within (t.tags K) [.undef, .null] then some true
    else if within (t.tags K) [.bool, .num, .str, .big, .sym, .obj, .record] then some false else none
  | .same a b => if (a.tags K).all fun t => !(b.tags K).contains t then some false else none

theorem same_tag {v w : Value} (h : strictEqual v w = true) : v.tag = w.tag := by
  cases v <;> cases w <;> first | rfl | (exfalso; revert h; simp [strictEqual]; done)

theorem byTags_ok {K : T.Kinds} {ρ : Valuation} (h : T.Fits K ρ) {c : Cond T} {b : Bool} (e : byTags K c = some b) :
    (c.map (T.eval ρ)).holds = b := by
  have m := T.tags_ok h
  unfold byTags at e
  split at e
  · cases e; rfl
  · cases e; rfl
  · cases e; rfl
  · next t _ =>
    split at e
    · next q =>
      cases e
      have q := within_mem q (m t)
      simp only [Cond.map, Cond.holds]
      revert q; cases t.eval ρ <;> simp [Value.tag, toBoolean]
    · split at e
      · next q =>
        cases e
        have q := within_mem q (m t)
        simp only [Cond.map, Cond.holds]
        revert q; cases t.eval ρ <;> simp [Value.tag, toBoolean]
      · cases e
  · next t _ =>
    split at e
    · next q =>
      cases e
      have q := within_mem q (m t)
      simp only [Cond.map, Cond.holds]
      revert q; cases t.eval ρ <;> simp [Value.tag, isNullish]
    · split at e
      · next q =>
        cases e
        have q := within_mem q (m t)
        simp only [Cond.map, Cond.holds]
        revert q; cases t.eval ρ <;> simp [Value.tag, isNullish]
      · cases e
  · next a b _ =>
    split at e
    · next q =>
      cases e
      simp only [Cond.map, Cond.holds]
      cases s : strictEqual (a.eval ρ) (b.eval ρ) with
      | false => rfl
      | true =>
        have := same_tag s
        simp only [List.all_eq_true] at q
        have q := q _ (m a)
        rw [this] at q
        simp [m b] at q
    · cases e

def fromFacts (facts : List Fact) (c : Cond T) : Option Bool :=
  match facts with
  | [] => none
  | (c', b) :: rest => if c' = c then some b else fromFacts rest c

theorem fromFacts_ok {ρ : Valuation} {facts : List Fact} (h : ∀ f ∈ facts, f.Holds ρ) {c : Cond T} {b : Bool}
    (e : fromFacts facts c = some b) : (c.map (T.eval ρ)).holds = b := by
  induction facts with
  | nil => cases e
  | cons f rest ih =>
    obtain ⟨c', b'⟩ := f
    simp only [fromFacts] at e
    split at e
    · next q => cases e; subst q; exact h (c', b) (by simp)
    · exact ih (fun f m => h f (by simp [m])) e

/-- Whether a condition holds, where that is known -/
def known (K : T.Kinds) (facts : List Fact) (c : Cond T) : Option Bool :=
  let (c, f) := canon c
  match byTags K c with
  | some b => some (b ^^ f)
  | none => (fromFacts facts c).map (· ^^ f)

theorem known_ok {K : T.Kinds} {ρ : Valuation} (h : T.Fits K ρ) {facts : List Fact} (hf : ∀ f ∈ facts, f.Holds ρ) {c : Cond T} {b : Bool}
    (e : known K facts c = some b) : (c.map (T.eval ρ)).holds = b := by
  rw [canon_ok]
  simp only [known] at e
  split at e
  · next q => cases e; rw [byTags_ok h q]
  · cases q : fromFacts facts (canon c).1 with
    | none => rw [q] at e; cases e
    | some b' => rw [q] at e; cases e; rw [fromFacts_ok hf q]

/-- What is learnt where the condition is found to be `b` -/
def learnt (c : Cond T) (b : Bool) : Fact := let (c, f) := canon c; (c, b ^^ f)

theorem learnt_ok {ρ : Valuation} {c : Cond T} {b : Bool} (h : (c.map (T.eval ρ)).holds = b) : (learnt c b).Holds ρ := by
  rw [canon_ok] at h
  simp only [Fact.Holds, learnt]
  rw [← h]
  cases ((canon c).1.map (T.eval ρ)).holds <;> cases (canon c).2 <;> rfl

end Js

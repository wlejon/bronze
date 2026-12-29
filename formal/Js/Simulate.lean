/-
Two programs that do the same on every platform. What has to be seen of each
pair of functions is a `Game`: the two go on, each by itself, until both ask the
platform for the same, or both end alike, or are at a pair of states again that
there is a game from. `forward` makes of that, for every call, that where one
program ends the other does, with the same result.

What holds between the states of the two programs is a parameter (`Relation`).
-/
import Js.Whole
namespace Js

/-- What holds between the states of two programs whenever the platform is asked for something, and what a call does not change of it.
`X` says which things of the one are which of the other. -/
structure Relation (W X : Type) where
  good : X → St W → St W → Prop
  step : X → St W → St W → X → St W → St W → Prop
  refl : ∀ {x a b}, good x a b → step x a b x a b
  trans : ∀ {x a b y c d z e f}, step x a b y c d → step y c d z e f → step x a b z e f
  rest : ∀ {x a b}, good x a b → a.world.rest = b.world.rest ∧ a.world.made.size = b.world.made.size
  now : ∀ {x a b} (w : W), good x a b → good x (a.now w) (b.now w) ∧ step x a b x (a.now w) (b.now w)

variable {W X : Type} (R : Relation W X)

/-- The other way about -/
def Relation.swap : Relation W X where
  good x a b := R.good x b a
  step x a b y c d := R.step x b a y d c
  refl := R.refl
  trans := R.trans
  rest g := ⟨(R.rest g).1.symm, (R.rest g).2.symm⟩
  now w g := R.now w g

/-- Where `m₁` ends, `m₂` does with enough, alike. -/
def Sim {α : Type} (m₁ : M (St W) α) (m₂ : Nat → M (St W) α) : Prop :=
  ∀ x a b, R.good x a b → ∀ r a', m₁ a = some (r, a') →
    ∃ y b' N, (∀ n, N ≤ n → m₂ n b = some (r, b')) ∧ R.good y a' b' ∧ R.step x a b y a' b'

variable {R} {α β : Type}

theorem Sim.pure (v : α) : Sim R (Pure.pure v) (fun _ => Pure.pure v) := by
  intro x a b g r a' e
  cases e
  exact ⟨x, b, 0, fun _ _ => rfl, g, R.refl g⟩

theorem Sim.pure' (v : α) : Sim R (M.pure v) (fun _ => M.pure v) := Sim.pure v

theorem Sim.none (m : Nat → M (St W) α) : Sim R (fun _ => Option.none) m := by
  intro _ _ _ _ _ _ e; cases e

theorem Sim.bind {m₁ : M (St W) α} {m₂ : Nat → M (St W) α} {f₁ : α → M (St W) β} {f₂ : Nat → α → M (St W) β}
    (p : Sim R m₁ m₂) (q : ∀ v, Sim R (f₁ v) (fun n => f₂ n v)) : Sim R (m₁ >>= f₁) (fun n => m₂ n >>= f₂ n) := by
  intro x a b g r a' e
  simp only [Bind.bind, M.bind] at e ⊢
  cases e₁ : m₁ a with
  | none => rw [e₁] at e; cases e
  | some v =>
    obtain ⟨v, a₁⟩ := v
    obtain ⟨y, b₁, N, h₁, g₁, s₁⟩ := p x a b g _ _ e₁
    rw [e₁] at e
    cases v with
    | ok v =>
      obtain ⟨z, b₂, L, h₂, g₂, s₂⟩ := q v y a₁ b₁ g₁ _ _ e
      exact ⟨z, b₂, N + L, fun n l => by rw [h₁ n (by omega)]; exact h₂ n (by omega), g₂, R.trans s₁ s₂⟩
    | thr v =>
      cases e
      exact ⟨y, b₁, N, fun n l => by rw [h₁ n l], g₁, s₁⟩

/-- What the hosts of two programs have to do alike for all operations to -/
structure HostSim (R : Relation W X) (h₁ : Host (St W)) (h₂ : Nat → Host (St W)) : Prop where
  toPrimitive : ∀ v hint, Sim R (h₁.toPrimitive v hint) (fun n => (h₂ n).toPrimitive v hint)
  instanceOf : ∀ a b, Sim R (h₁.instanceOf a b) (fun n => (h₂ n).instanceOf a b)
  has : ∀ a b, Sim R (h₁.has a b) (fun n => (h₂ n).has a b)
  fail : ∀ k m, Sim R (Js.fail h₁ k m : M (St W) Value) (fun n => Js.fail (h₂ n) k m)
  perform : ∀ op args, (∀ c, op ≠ .closure c) → Sim R (h₁.perform op args) (fun n => (h₂ n).perform op args)

section
variable {h₁ : Host (St W)} {h₂ : Nat → Host (St W)} (H : HostSim R h₁ h₂)
include H

theorem sim_fail (k : ErrorKind) (m : String) : Sim R (Js.fail h₁ k m : M (St W) α) (fun n => Js.fail (h₂ n) k m) := by
  intro x a b g r a' e
  cases e
  obtain ⟨y, b', N, h, g', s⟩ := H.fail k m x a b g _ _ rfl
  refine ⟨y, b', N, fun n l => ?_, g', s⟩
  have := h n l
  simp only [Js.fail, Option.some.injEq, Prod.mk.injEq, Res.thr.injEq] at this ⊢
  exact this

theorem sim_toPrimitive (v : Value) (hint : Hint) : Sim R (toPrimitive h₁ v hint) (fun n => toPrimitive (h₂ n) v hint) := by
  cases v <;> first | exact .pure _ | exact H.toPrimitive _ _

theorem sim_primitiveToNumber (v : Value) : Sim R (primitiveToNumber h₁ v) (fun n => primitiveToNumber (h₂ n) v) := by
  cases v <;> first | exact .pure _ | exact sim_fail H _ _

theorem sim_primitiveToString (v : Value) : Sim R (primitiveToString h₁ v) (fun n => primitiveToString (h₂ n) v) := by
  cases v <;> first | exact .pure _ | exact sim_fail H _ _

theorem sim_toNumber (v : Value) : Sim R (toNumber h₁ v) (fun n => toNumber (h₂ n) v) :=
  (sim_toPrimitive H v .number).bind fun p => sim_primitiveToNumber H p

theorem sim_toNumeric (v : Value) : Sim R (toNumeric h₁ v) (fun n => toNumeric (h₂ n) v) := by
  refine (sim_toPrimitive H v .number).bind fun p => ?_
  split
  · exact .pure _
  · exact (sim_primitiveToNumber H _).bind fun n => .pure _

theorem sim_numericOperator (op : BinOp) (a b : Value) : Sim R (numericOperator h₁ op a b) (fun n => numericOperator (h₂ n) op a b) := by
  unfold numericOperator
  split
  · split <;> exact .pure _
  · split <;> first | exact .pure _ | exact sim_fail H _ _ | (split <;> first | exact sim_fail H _ _ | exact .pure _)
  · exact sim_fail H _ _

theorem sim_applyOperator (op : BinOp) (a b : Value) : Sim R (applyOperator h₁ op a b) (fun n => applyOperator (h₂ n) op a b) := by
  unfold applyOperator
  split
  · refine (sim_toPrimitive H a .default).bind fun x => (sim_toPrimitive H b .default).bind fun y => ?_
    split
    · exact (sim_primitiveToString H x).bind fun _ => (sim_primitiveToString H y).bind fun _ => .pure _
    · exact (sim_toNumeric H x).bind fun _ => (sim_toNumeric H y).bind fun _ => sim_numericOperator H op _ _
  · exact (sim_toNumeric H a).bind fun _ => (sim_toNumeric H b).bind fun _ => sim_numericOperator H op _ _

theorem sim_lessPrimitive (a b : Value) : Sim R (lessPrimitive h₁ a b) (fun n => lessPrimitive (h₂ n) a b) := by
  unfold lessPrimitive
  split
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · refine (sim_toNumeric H _).bind fun x => (sim_toNumeric H _).bind fun y => ?_
    split <;> exact .pure _

theorem sim_isLessThan (a b : Value) (l : Bool) : Sim R (isLessThan h₁ a b l) (fun n => isLessThan (h₂ n) a b l) := by
  unfold isLessThan
  split
  · exact (sim_toPrimitive H a .number).bind fun _ => (sim_toPrimitive H b .number).bind fun _ => sim_lessPrimitive H _ _
  · exact (sim_toPrimitive H b .number).bind fun _ => (sim_toPrimitive H a .number).bind fun _ => sim_lessPrimitive H _ _

theorem sim_isLooselyEqual (a b : Value) : Sim R (isLooselyEqual h₁ a b) (fun n => isLooselyEqual (h₂ n) a b) := by
  unfold isLooselyEqual
  split
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact (H.toPrimitive a .default).bind fun _ => .pure _
  · exact (H.toPrimitive b .default).bind fun _ => .pure _
  · exact .pure _

theorem sim_binary (op : BinOp) (a b : Value) : Sim R (binary h₁ op a b) (fun n => binary (h₂ n) op a b) := by
  cases op
  case seq => exact .pure _
  case sne => exact .pure _
  case eq => exact (sim_isLooselyEqual H a b).bind fun _ => .pure _
  case ne => exact (sim_isLooselyEqual H a b).bind fun _ => .pure _
  case lt => exact (sim_isLessThan H a b true).bind fun _ => .pure _
  case gt => exact (sim_isLessThan H b a false).bind fun _ => .pure _
  case le => exact (sim_isLessThan H b a false).bind fun _ => .pure _
  case ge => exact (sim_isLessThan H a b true).bind fun _ => .pure _
  case «in» =>
    simp only [binary]
    split
    · exact (H.has b a).bind fun _ => .pure _
    · exact sim_fail H _ _
  case instanceOf =>
    simp only [binary]
    split
    · exact (H.instanceOf a b).bind fun _ => .pure _
    · exact sim_fail H _ _
  all_goals exact sim_applyOperator H _ a b

theorem sim_unary (op : UnOp) (v : Value) : Sim R (unary h₁ op v) (fun n => unary (h₂ n) op v) := by
  cases op
  case pos => exact (sim_toNumber H v).bind fun _ => .pure _
  case neg => refine (sim_toNumeric H v).bind fun x => ?_; split <;> exact .pure _
  case bnot => refine (sim_toNumeric H v).bind fun x => ?_; split <;> exact .pure _
  all_goals exact .pure _

omit H in
theorem named_closure {V : Type} (key : V → Option Str) (op : HostOp) (args : List V) (n : ∀ c, op ≠ .closure c) :
    ∀ c, (op.named key args).1 ≠ .closure c := by
  intro c
  unfold HostOp.named
  split
  · split <;> (intro e; cases e)
  · split <;> (intro e; cases e)
  · exact n c

theorem sim_perform (o : Op) (args : List Value) (n : ∀ c, o ≠ .host (.closure c)) :
    Sim R (Js.perform h₁ o args) (fun n => Js.perform (h₂ n) o args) := by
  unfold Js.perform
  split
  · exact sim_binary H _ _ _
  · exact sim_unary H _ _
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact sim_toNumeric H _
  · exact .pure _
  · exact ((sim_toPrimitive H _ .string).bind fun _ => sim_primitiveToString H _).bind fun _ => .pure _
  · exact .pure _
  · exact sim_fail H _ _
  · split
    · exact H.perform _ _ (by intro c e; cases e)
    · exact .pure _
  · split
    · exact H.perform _ _ (by intro c e; cases e)
    · exact .pure _
  · exact (H.perform _ _ (named_closure keyText _ _ fun c e => n c (by rw [e]))).bind fun _ => .pure _
  · exact .pure _
end

/-! ## A game -/

/-- What a result of an operation becomes for one side -/
def Res.through (f : Value → Value) : Res Value → Res Value
  | .ok v => .ok (f v)
  | .thr v => .thr v

def after_ {S : Type} (m : Machine Value S) (s : S) : Res Value → S
  | .ok v => m.deliver s v
  | .thr v => m.raise s v

/-- An operation is another, but for what the result becomes. -/
def IsAsked (o : Op) (args : List Value) (o' : Op) (args' : List Value) (f : Value → Value) : Prop :=
  ∀ {W : Type} (h : Host W) (w : W), perform h o args w = (perform h o' args' w).map fun (r, w) => (r.through f, w)

/-- The operation may give this. -/
def May (o : Op) (args : List Value) (r : Res Value) : Prop := ∃ (W : Type) (h : Host W) (w w' : W), perform h o args w = some (r, w')

section
variable {S₁ S₂ : Type}

/-- From here the two functions do the same until they are at a pair of `Again`, each a step further at least unless `p₁`, or `p₂`, says it
has taken one, or end, with `Fin` of the states they end in. -/
inductive Game (R : Relation W X) (m₁ : Machine Value S₁) (m₂ : Machine Value S₂) (Again : S₁ → St W → S₂ → St W → Prop)
    (Fin : St W → St W → Prop) : Bool → Bool → S₁ → St W → S₂ → St W → Prop where
  | left {p₁ p₂ s₁ a s₂ b s₁' a'} (e : ∀ h, m₁.run1 h s₁ a = .on s₁' a') (g : Game R m₁ m₂ Again Fin true p₂ s₁' a' s₂ b) :
      Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b
  | right {p₁ p₂ s₁ a s₂ b s₂' b'} (e : ∀ h, m₂.run1 h s₂ b = .on s₂' b') (g : Game R m₁ m₂ Again Fin p₁ true s₁ a s₂' b') :
      Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b
  | stop {p₁ p₂ s₁ a s₂ b} (r : Res Value) (e₁ : ∀ h, m₁.run1 h s₁ a = .ends r a) (e₂ : ∀ h, m₂.run1 h s₂ b = .ends r b) (f : Fin a b) :
      Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b
  | ask {p₁ p₂ s₁ a s₂ b o₁ as₁ t₁ o₂ as₂ t₂} (x : X) (o : Op) (args : List Value) (f₁ f₂ : Value → Value) (good : R.good x a b)
      (e₁ : m₁.step s₁ = .op o₁ as₁ t₁) (e₂ : m₂.step s₂ = .op o₂ as₂ t₂) (n : ∀ c, o ≠ .host (.closure c))
      (q₁ : IsAsked o₁ as₁ o args f₁) (q₂ : IsAsked o₂ as₂ o args f₂)
      (g : ∀ r y a' b', May o args r → R.good y a' b' → R.step x a b y a' b' →
        Game R m₁ m₂ Again Fin true true (after_ m₁ t₁ (r.through f₁)) a' (after_ m₂ t₂ (r.through f₂)) b') :
      Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b
  | made {p₁ p₂ s₁ a s₂ b c e₁ e₂ t₁ t₂} (same : a.world.rest = b.world.rest ∧ a.world.made.size = b.world.made.size)
      (q₁ : m₁.step s₁ = .op (.host (.closure c)) e₁ t₁) (q₂ : m₂.step s₂ = .op (.host (.closure c)) e₂ t₂)
      (g : ∀ i w, Game R m₁ m₂ Again Fin true true (m₁.deliver t₁ (.obj i true)) { a with world := ⟨a.world.made.push ⟨c, e₁⟩, w⟩ }
        (m₂.deliver t₂ (.obj i true)) { b with world := ⟨b.world.made.push ⟨c, e₂⟩, w⟩ }) :
      Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b
  | plain {p₁ p₂ s₁ a s₂ b x args t₁ t₂} (same : a.world.rest = b.world.rest)
      (q₁ : m₁.step s₁ = .op (.host (.plain x)) args t₁) (q₂ : m₂.step s₂ = .op (.host (.plain x)) args t₂)
      (g : ∀ v w, Game R m₁ m₂ Again Fin true true (m₁.deliver t₁ v) (a.now w) (m₂.deliver t₂ v) (b.now w)) :
      Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b
  | again {p₁ p₂ s₁ a s₂ b} (l₁ : p₁ = true) (l₂ : p₂ = true) (q : Again s₁ a s₂ b) : Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b

theorem Game.swap {m₁ : Machine Value S₁} {m₂ : Machine Value S₂} {Again : S₁ → St W → S₂ → St W → Prop} {Fin : St W → St W → Prop}
    {p₁ p₂ s₁ a s₂ b} (g : Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b) :
    Game R.swap m₂ m₁ (fun s₂ b s₁ a => Again s₁ a s₂ b) (fun b a => Fin a b) p₂ p₁ s₂ b s₁ a := by
  induction g with
  | left e _ ih => exact .right e ih
  | right e _ ih => exact .left e ih
  | stop r e₁ e₂ f => exact .stop r e₂ e₁ f
  | ask x o args f₁ f₂ good e₁ e₂ n q₁ q₂ _ ih => exact .ask x o args f₂ f₁ good e₂ e₁ n q₂ q₁ fun r y a' b' m g s => ih r y b' a' m g s
  | made same q₁ q₂ _ ih => exact .made ⟨same.1.symm, same.2.symm⟩ q₂ q₁ ih
  | plain same q₁ q₂ _ ih => exact .plain same.symm q₂ q₁ ih
  | again l₁ l₂ q => exact .again l₂ l₁ q

/-- What a host does when a function is made, and at once -/
structure Makes (P : Platform W) (h : Host (St W)) : Prop where
  is : ∀ c args, h.perform (.closure c) args = P.makes c args
  does : ∀ x args, h.perform (.plain x) args = P.does x args

theorem then_pure (m : M (St W) Value) : (m >>= fun v => (Pure.pure v : M (St W) Value)) = m := by
  funext w
  simp only [Bind.bind, M.bind]
  cases q : m w with
  | none => rfl
  | some r => obtain ⟨r, w'⟩ := r; cases r <;> rfl

theorem perform_closure {P : Platform W} {h : Host (St W)} (mk : Makes P h) (c : Nat) (args : List Value) :
    perform h (.host (.closure c)) args = P.makes c args := by
  show (h.perform (.closure c) args >>= fun v => (Pure.pure v : M (St W) Value)) = _
  rw [then_pure, mk.is]

theorem perform_plain {P : Platform W} {h : Host (St W)} (mk : Makes P h) (x : String) (args : List Value) :
    perform h (.host (.plain x)) args = P.does x args := by
  show (h.perform (.plain x) args >>= fun v => (Pure.pure v : M (St W) Value)) = _
  rw [then_pure, mk.does]

/-- Where the first side of a game ends, the second does, alike. -/
theorem game_ends {P : Platform W} {h₁ : Host (St W)} {h₂ : Nat → Host (St W)} (H : HostSim R h₁ h₂) (M₁ : Makes P h₁) (M₂ : ∀ n, Makes P (h₂ n))
    {m₁ : Machine Value S₁} {m₂ : Machine Value S₂} {Again : S₁ → St W → S₂ → St W → Prop} {Fin : St W → St W → Prop}
    : ∀ k, ∀ {p₁ p₂ s₁ a s₂ b}, Game R m₁ m₂ Again Fin p₁ p₂ s₁ a s₂ b →
      (∀ j, j < (if p₁ then k + 1 else k) → ∀ s₁ a s₂ b, Again s₁ a s₂ b → ∀ r a', m₁.run h₁ j s₁ a = some (r, a') →
        ∃ b' N, (∀ n, N ≤ n → ∀ l, N ≤ l → m₂.run (h₂ n) l s₂ b = some (r, b')) ∧ Fin a' b') →
      ∀ r a', m₁.run h₁ k s₁ a = some (r, a') → ∃ b' N, (∀ n, N ≤ n → ∀ l, N ≤ l → m₂.run (h₂ n) l s₂ b = some (r, b')) ∧ Fin a' b' := by
  intro k p₁ p₂ s₁ a s₂ b g
  induction g generalizing k with
  | @left p₁ p₂ s₁ a s₂ b s₁' a' e _ ih =>
    intro ag r a'' run
    cases k with
    | zero => cases run
    | succ k =>
      simp only [Machine.run, e] at run
      refine ih k (fun j l => ag j ?_) r a'' run
      simp only [ite_true] at l
      split <;> omega
  | @right p₁ p₂ s₁ a s₂ b s₂' b' e _ ih =>
    intro ag r a'' run
    obtain ⟨b₂, N, q, f⟩ := ih k ag r a'' run
    refine ⟨b₂, N + 1, fun n l i li => ?_, f⟩
    obtain ⟨i, rfl⟩ : ∃ j, i = j + 1 := ⟨i - 1, by omega⟩
    simp only [Machine.run, e]
    exact q n (by omega) i (by omega)
  | stop r' e₁ e₂ f =>
    intro _ r a'' run
    cases k with
    | zero => cases run
    | succ k =>
      simp only [Machine.run, e₁, Option.some.injEq, Prod.mk.injEq] at run
      obtain ⟨rfl, rfl⟩ := run
      refine ⟨_, 1, fun n _ i li => ?_, f⟩
      obtain ⟨i, rfl⟩ : ∃ j, i = j + 1 := ⟨i - 1, by omega⟩
      simp only [Machine.run, e₂]
  | @ask p₁ p₂ s₁ a s₂ b o₁ as₁ t₁ o₂ as₂ t₂ x o args f₁ f₂ good e₁ e₂ n q₁ q₂ _ ih =>
    intro ag r a'' run
    cases k with
    | zero => cases run
    | succ k =>
      simp only [Machine.run, Machine.run1, e₁, q₁ h₁ a] at run
      cases p : perform h₁ o args a with
      | none => rw [p] at run; cases run
      | some v =>
        obtain ⟨v, a₁⟩ := v
        obtain ⟨y, b₁, N, q, good', st⟩ := sim_perform H o args n x a b good _ _ p
        have run' : m₁.run h₁ k (after_ m₁ t₁ (v.through f₁)) a₁ = some (r, a'') := by
          rw [p] at run; cases v <;> exact run
        obtain ⟨b₂, L, z, f⟩ := ih v y a₁ b₁ ⟨_, h₁, a, a₁, p⟩ good' st k (fun j l => ag j (by simp only [ite_true] at l; split <;> omega)) r a'' run'
        refine ⟨b₂, N + L + 1, fun n l i li => ?_, f⟩
        obtain ⟨i, rfl⟩ : ∃ j, i = j + 1 := ⟨i - 1, by omega⟩
        have z := z n (by omega) i (by omega)
        simp only [Machine.run, Machine.run1, e₂, q₂ (h₂ n) b, q n (by omega)]
        cases v <;> exact z
  | @made p₁ p₂ s₁ a s₂ b c e₁ e₂ t₁ t₂ same q₁ q₂ _ ih =>
    intro ag r a'' run
    cases k with
    | zero => cases run
    | succ k =>
      simp only [Machine.run, Machine.run1, q₁, perform_closure M₁, Platform.makes] at run
      obtain ⟨b₂, N, z, f⟩ := ih _ _ k (fun j l => ag j (by simp only [ite_true] at l; split <;> omega)) r a'' run
      refine ⟨b₂, N + 1, fun n l i li => ?_, f⟩
      obtain ⟨i, rfl⟩ : ∃ j, i = j + 1 := ⟨i - 1, by omega⟩
      simp only [Machine.run, Machine.run1, q₂, perform_closure (M₂ n), Platform.makes, ← same.1, ← same.2]
      exact z n (by omega) i (by omega)
  | @plain p₁ p₂ s₁ a s₂ b x args t₁ t₂ same q₁ q₂ _ ih =>
    intro ag r a'' run
    cases k with
    | zero => cases run
    | succ k =>
      simp only [Machine.run, Machine.run1, q₁, perform_plain M₁, Platform.does] at run
      obtain ⟨b₂, N, z, f⟩ := ih _ _ k (fun j l => ag j (by simp only [ite_true] at l; split <;> omega)) r a'' run
      refine ⟨b₂, N + 1, fun n l i li => ?_, f⟩
      obtain ⟨i, rfl⟩ : ∃ j, i = j + 1 := ⟨i - 1, by omega⟩
      simp only [Machine.run, Machine.run1, q₂, perform_plain (M₂ n), Platform.does, ← same]
      exact z n (by omega) i (by omega)
  | @again p₁ p₂ s₁ a s₂ b l₁ l₂ q =>
    intro ag r a'' run
    exact ag k (by rw [l₁]; simp) s₁ a s₂ b q r a'' run

theorem again_ends {P : Platform W} {h₁ : Host (St W)} {h₂ : Nat → Host (St W)} (H : HostSim R h₁ h₂) (M₁ : Makes P h₁) (M₂ : ∀ n, Makes P (h₂ n))
    {m₁ : Machine Value S₁} {m₂ : Machine Value S₂} {Again : S₁ → St W → S₂ → St W → Prop} {Fin : St W → St W → Prop}
    (again : ∀ s₁ a s₂ b, Again s₁ a s₂ b → Game R m₁ m₂ Again Fin false false s₁ a s₂ b) (k : Nat) :
    ∀ s₁ a s₂ b, Again s₁ a s₂ b → ∀ r a', m₁.run h₁ k s₁ a = some (r, a') →
      ∃ b' N, (∀ n, N ≤ n → ∀ l, N ≤ l → m₂.run (h₂ n) l s₂ b = some (r, b')) ∧ Fin a' b' := by
  induction k using Nat.strongRecOn with
  | _ k ih => exact fun s₁ a s₂ b q => game_ends H M₁ M₂ k (again s₁ a s₂ b q) fun j l => ih j (by simpa using l)

/-! ## Two programs -/

/-- There is a game of every two functions that are the same one, made in scopes that are the same. -/
def Linked (R : Relation W X) (code₁ : Nat → Option (Platform.Coded S₁)) (code₂ : Nat → Option (Platform.Coded S₂)) : Prop :=
  ∀ x a b, R.good x a b → ∀ i : Nat, match a.world.made[i]?, b.world.made[i]? with
    | some m₁, some m₂ => match code₁ m₁.code, code₂ m₂.code with
      | some c₁, some c₂ => ∀ this args, ∃ Again : S₁ → St W → S₂ → St W → Prop,
          let Fin := fun a' b' => ∃ y, R.good y a' b' ∧ R.step x a b y a' b'
          (∀ s₁ a s₂ b, Again s₁ a s₂ b → Game R c₁.machine c₂.machine Again Fin false false s₁ a s₂ b) ∧
            Again (c₁.start m₁.scope this args) a (c₂.start m₂.scope this args) b
      | none, none => True
      | _, _ => False
    | none, none => True
    | _, _ => False

theorem Linked.swap {code₁ : Nat → Option (Platform.Coded S₁)} {code₂ : Nat → Option (Platform.Coded S₂)} (L : Linked R code₁ code₂) :
    Linked R.swap code₂ code₁ := by
  intro x b a g i
  have l := L x a b g i
  revert l
  cases a.world.made[i]? with
  | none => cases b.world.made[i]? <;> exact id
  | some m₁ =>
    cases b.world.made[i]? with
    | none => exact id
    | some m₂ =>
      simp only
      cases code₁ m₁.code with
      | none => cases code₂ m₂.code <;> exact id
      | some c₁ =>
        cases code₂ m₂.code with
        | none => exact id
        | some c₂ =>
          intro l this args
          obtain ⟨Again, again, q⟩ := l this args
          exact ⟨fun s₂ b s₁ a => Again s₁ a s₂ b, fun s₂ b s₁ a q => (again s₁ a s₂ b q).swap, q⟩

variable (P : Platform W)

theorem host_makes (call : CallOf W) (n : Nat) : Makes P (P.host call n) := ⟨fun _ _ => rfl, fun _ _ => rfl⟩

theorem sim_run {call₁ : CallOf W} {call₂ : Nat → CallOf W} (C : ∀ i this args, Sim R (call₁ i this args) (fun n => call₂ n i this args)) :
    ∀ k q, Sim R (P.run call₁ k q) (fun n => P.run (call₂ n) n q) := by
  intro k
  have : ∀ q x a b, R.good x a b → ∀ r a', P.run call₁ k q a = some (r, a') →
      ∃ y b' N, (∀ n, N ≤ n → ∀ l, N ≤ l → P.run (call₂ n) l q b = some (r, b')) ∧ R.good y a' b' ∧ R.step x a b y a' b' := by
    induction k with
    | zero => intro q x a b _ r a' e; cases e
    | succ k ih =>
      intro q x a b g r a' e
      have same := (R.rest g).1
      simp only [Platform.run] at e
      cases m : P.move q a.world.rest with
      | done r' w =>
        rw [m] at e; cases e
        refine ⟨x, b.now w, 1, fun n _ l li => ?_, (R.now w g).1, (R.now w g).2⟩
        obtain ⟨l, rfl⟩ : ∃ j, l = j + 1 := ⟨l - 1, by omega⟩
        simp only [Platform.run, ← same, m]
      | on q' w =>
        rw [m] at e
        obtain ⟨y, b', N, z, g', s⟩ := ih q' x _ _ (R.now w g).1 r a' e
        refine ⟨y, b', N + 1, fun n _ l li => ?_, g', R.trans (R.now w g).2 s⟩
        obtain ⟨l, rfl⟩ : ∃ j, l = j + 1 := ⟨l - 1, by omega⟩
        simp only [Platform.run, ← same, m]
        exact z n (by omega) l (by omega)
      | call i this args w next =>
        rw [m] at e
        simp only at e
        cases c : call₁ i this args (a.now w) with
        | none => rw [c] at e; cases e
        | some v =>
          obtain ⟨v, a₁⟩ := v
          rw [c] at e
          obtain ⟨y, b₁, N, z, g₁, s₁⟩ := C i this args x _ _ (R.now w g).1 _ _ c
          obtain ⟨y', b', L, z', g', s'⟩ := ih (next v) y a₁ b₁ g₁ r a' e
          refine ⟨y', b', N + L + 1, fun n _ l li => ?_, g', R.trans (R.now w g).2 (R.trans s₁ s')⟩
          obtain ⟨l, rfl⟩ : ∃ j, l = j + 1 := ⟨l - 1, by omega⟩
          simp only [Platform.run, ← same, m, z n (by omega)]
          exact z' n (by omega) l (by omega)
  intro q x a b g r a' e
  obtain ⟨y, b', N, z, g', s⟩ := this q x a b g r a' e
  exact ⟨y, b', N, fun n l => z n l n l, g', s⟩

theorem sim_host {call₁ : CallOf W} {call₂ : Nat → CallOf W} (C : ∀ i this args, Sim R (call₁ i this args) (fun n => call₂ n i this args)) (k : Nat) :
    HostSim R (P.host call₁ k) (fun n => P.host (call₂ n) n) where
  toPrimitive v hint := (sim_run P C k _).bind fun r => by
    show Sim R (Platform.noObject r) (fun _ => Platform.noObject r)
    unfold Platform.noObject
    split
    · exact .none _
    · exact .pure _
  instanceOf a b := (sim_run P C k _).bind fun _ => .pure _
  has a b := (sim_run P C k _).bind fun _ => .pure _
  fail kind m := by
    intro x a b g r a' e
    cases e
    refine ⟨x, b.now (P.error kind m a.world.rest).2, 0, fun _ _ => ?_, R.now _ g⟩
    simp only [Js.fail, Platform.host, (R.rest g).1]
  perform op args n := by
    cases op
    case closure c => exact absurd rfl (n c)
    case plain x' =>
      intro x a b g r a' e
      cases e
      refine ⟨x, b.now (P.plain x' args a.world.rest).2, 0, fun _ _ => ?_, R.now _ g⟩
      simp only [Platform.host, Platform.does, (R.rest g).1]
    all_goals exact sim_run P C k _

/-- Of two programs whose functions are linked: where a call ends in the one it does in the other, with one result. -/
theorem forward {code₁ : Nat → Option (Platform.Coded S₁)} {code₂ : Nat → Option (Platform.Coded S₂)} (L : Linked R code₁ code₂) :
    ∀ k i this args, Sim R (P.callOf code₁ k i this args) (fun n => P.callOf code₂ n i this args) := by
  intro k
  induction k with
  | zero => intro i this args x a b _ r a' e; cases e
  | succ k ih =>
    intro i this args x a b g r a' e
    have l := L x a b g i
    simp only [Platform.callOf] at e
    cases q₁ : a.world.made[i]? with
    | none => rw [q₁] at e; cases e
    | some m₁ =>
      rw [q₁] at e l
      cases q₂ : b.world.made[i]? with
      | none => rw [q₂] at l; exact l.elim
      | some m₂ =>
        rw [q₂] at l
        simp only at e l
        cases d₁ : code₁ m₁.code with
        | none => rw [d₁] at e; cases e
        | some c₁ =>
          rw [d₁] at e l
          cases d₂ : code₂ m₂.code with
          | none => rw [d₂] at l; exact l.elim
          | some c₂ =>
            rw [d₂] at l
            obtain ⟨Again, again, q⟩ := l this args
            obtain ⟨b', N, z, y, g', s⟩ := again_ends (sim_host P ih k) (host_makes P _ k) (fun n => host_makes P _ n) again k _ a _ b q r a' e
            refine ⟨y, b', N + 1, fun n l => ?_, g', s⟩
            obtain ⟨n, rfl⟩ : ∃ j, n = j + 1 := ⟨n - 1, by omega⟩
            simp only [Platform.callOf, q₂, d₂]
            exact z n (by omega) n (by omega)
end

/-! ## The definition's program, and the one the source's machine runs -/

/-- Equality, as what holds between two programs -/
def equality (W : Type) : Relation W Unit where
  good _ a b := a = b
  step _ _ _ _ _ _ := True
  refl _ := trivial
  trans _ _ := trivial
  rest e := by rw [e]; exact ⟨rfl, rfl⟩
  now _ e := by rw [e]; exact ⟨rfl, trivial⟩

theorem sim_equality {α : Type} {m₁ : M (St W) α} {m₂ : Nat → M (St W) α} : Sim (equality W) m₁ m₂ ↔
    ∀ a r a', m₁ a = some (r, a') → ∃ N, ∀ n, N ≤ n → m₂ n a = some (r, a') := by
  constructor
  · intro s a r a' e
    obtain ⟨_, b', N, z, g, _⟩ := s () a a rfl r a' e
    cases g
    exact ⟨N, z⟩
  · rintro s x a _ rfl r a' e
    obtain ⟨N, z⟩ := s a r a' e
    exact ⟨(), a', N, z, rfl, trivial⟩

/-- One machine with two hosts that do the same -/
theorem same_run {S : Type} {P : Platform W} (m : Machine Value S) {h₁ : Host (St W)} {h₂ : Nat → Host (St W)}
    (H : HostSim (equality W) h₁ h₂) (M₁ : Makes P h₁) (M₂ : ∀ n, Makes P (h₂ n)) :
    ∀ k s a r a', m.run h₁ k s a = some (r, a') → ∃ N, ∀ n, N ≤ n → ∀ l, N ≤ l → m.run (h₂ n) l s a = some (r, a') := by
  intro k
  induction k with
  | zero => intro s a r a' e; cases e
  | succ k ih =>
    intro s a r a' e
    have one : ∃ N, ∀ n, N ≤ n → m.run1 (h₂ n) s a = m.run1 h₁ s a := by
      cases q : m.step s with
      | op o args t =>
        by_cases c : ∃ c, o = .host (.closure c)
        · obtain ⟨c, rfl⟩ := c
          exact ⟨0, fun n _ => by simp only [Machine.run1, q, perform_closure M₁, perform_closure (M₂ n)]⟩
        · cases p : perform h₁ o args a with
          | none => simp only [Machine.run, Machine.run1, q, p] at e; cases e
          | some v =>
            obtain ⟨N, z⟩ := sim_equality.1 (sim_perform H o args fun d e => c ⟨d, e⟩) a _ _ p
            exact ⟨N, fun n l => by simp only [Machine.run1, q, p, z n l]⟩
      | _ => exact ⟨0, fun n _ => by simp only [Machine.run1, q]⟩
    obtain ⟨N, z⟩ := one
    simp only [Machine.run] at e
    cases ex : m.run1 h₁ s a with
    | hangs => rw [ex] at e; cases e
    | ends r' w =>
      rw [ex] at e; cases e
      refine ⟨N + 1, fun n l i li => ?_⟩
      obtain ⟨i, rfl⟩ : ∃ j, i = j + 1 := ⟨i - 1, by omega⟩
      simp only [Machine.run, z n (by omega), ex]
    | on s' w =>
      rw [ex] at e
      obtain ⟨L, y⟩ := ih s' w r a' e
      refine ⟨N + L + 1, fun n l i li => ?_⟩
      obtain ⟨i, rfl⟩ : ∃ j, i = j + 1 := ⟨i - 1, by omega⟩
      simp only [Machine.run, z n (by omega), ex]
      exact y n (by omega) i (by omega)

section
variable (P : Platform W) (fns : Nat → Option Fn)

theorem defined_machine : ∀ k i this args, Sim (equality W) (P.defined fns k i this args) (fun n => P.callOf (sourceCode fns) n i this args) := by
  intro k
  induction k with
  | zero => intro i this args x a b _ r a' e; cases e
  | succ k ih =>
    intro i this args
    rw [sim_equality]
    intro a r a' e
    simp only [Platform.defined] at e
    cases q : a.world.made[i]? with
    | none => rw [q] at e; cases e
    | some m =>
      rw [q] at e
      simp only at e
      cases d : fns m.code with
      | none => rw [d] at e; cases e
      | some f =>
        rw [d] at e
        obtain ⟨j, e⟩ := (J.machine_eval _ f _ this args a _).1 ⟨k, e⟩
        obtain ⟨N, z⟩ := same_run _ (sim_host P ih k) (host_makes P _ k) (fun n => host_makes P _ n) j _ a r a' e
        refine ⟨N + 1, fun n l => ?_⟩
        obtain ⟨n, rfl⟩ : ∃ j, n = j + 1 := ⟨n - 1, by omega⟩
        simp only [Platform.callOf, q, sourceCode, d, Option.map_some]
        exact z n (by omega) n (by omega)

theorem machine_defined : ∀ k i this args, Sim (equality W) (P.callOf (sourceCode fns) k i this args) (fun n => P.defined fns n i this args) := by
  intro k
  induction k with
  | zero => intro i this args x a b _ r a' e; cases e
  | succ k ih =>
    intro i this args
    rw [sim_equality]
    intro a r a' e
    simp only [Platform.callOf] at e
    cases q : a.world.made[i]? with
    | none => rw [q] at e; cases e
    | some m =>
      rw [q] at e
      simp only [sourceCode] at e
      cases d : fns m.code with
      | none => rw [d] at e; cases e
      | some f =>
        rw [d] at e
        simp only [Option.map_some] at e
        obtain ⟨N, z⟩ := same_run _ (sim_host P ih k) (host_makes P _ k) (fun n => host_makes P _ n) k _ a r a' e
        refine ⟨N + 1, fun n l => ?_⟩
        obtain ⟨n, rfl⟩ : ∃ j, n = j + 1 := ⟨n - 1, by omega⟩
        simp only [Platform.defined, q, d]
        exact J.machine_fuel _ f _ this args a _ n (z n (by omega) n (by omega))

/-- Linked with the source's machine, a program does what ECMA-262 has the source do: a call that ends in one ends in the other, with one
result, in one state of the platform. -/
theorem linked_same {S : Type} {X : Type} {R : Relation W X} {code : Nat → Option (Platform.Coded S)} (L : Linked R (sourceCode fns) code)
    {x : X} {a b : St W} (g : R.good x a b) (i : Nat) (this : Value) (args : List Value) (r : Res Value) (w : W) :
    (∃ n a', P.defined fns n i this args a = some (r, a') ∧ a'.world.rest = w) ↔
      ∃ n b', P.callOf code n i this args b = some (r, b') ∧ b'.world.rest = w := by
  constructor
  · rintro ⟨n, a', e, rfl⟩
    obtain ⟨N, z⟩ := sim_equality.1 (defined_machine P fns n i this args) a r a' e
    obtain ⟨y, b', L', z', g', _⟩ := forward P L N i this args x a b g r a' (z N (Nat.le_refl _))
    exact ⟨L', b', z' _ (Nat.le_refl _), (R.rest g').1.symm⟩
  · rintro ⟨n, b', e, rfl⟩
    obtain ⟨y, a', N, z, g', _⟩ := forward P L.swap n i this args x b a g r b' e
    obtain ⟨L', z'⟩ := sim_equality.1 (machine_defined P fns N i this args) a r a' (z N (Nat.le_refl _))
    exact ⟨L', a', z' _ (Nat.le_refl _), (R.rest g').1⟩
end

end Js

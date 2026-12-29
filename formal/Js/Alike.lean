/-
Two programs on a uniform platform: where a call of a function of the one is
like a call of the other's, so is all that the platform does (`like_run`), and
so are the two as hosts of what their functions ask for (`like_host`).

What more holds between the two, of their records and the functions they made,
is a parameter (`Between`).
-/
import Js.Real
namespace Js

variable {W : Type} {P : Platform W} {named : Nat → Prop}

/-- What holds between two programs, and goes on holding while the platform does things -/
structure Between (U : Uniform P named) (X : Type) where
  names : X → Names
  good : X → St W → St W → Prop
  step : X → St W → St W → X → St W → St W → Prop
  refl : ∀ {x a b}, good x a b → step x a b x a b
  trans : ∀ {x a b y c d z e f}, step x a b y c d → step y c d z e f → step x a b z e f
  grows : ∀ {x a b y c d}, step x a b y c d → (names x).Le (names y)
  rest : ∀ {x a b}, good x a b → U.Alike (names x) a.world.rest b.world.rest
  now : ∀ {x a b π w w'}, good x a b → (names x).Le π → (names x).Keeps π → U.Alike π w w' →
    (∀ o i, U.Is a.world.rest o i → U.Is w o i) → (∀ o i, U.Is b.world.rest o i → U.Is w' o i) →
    ∃ y, names y = π ∧ good y (a.now w) (b.now w') ∧ step x a b y (a.now w) (b.now w')

namespace Between
variable {U : Uniform P named} {X : Type} (B : Between U X)

def likeness : Likeness (St W) (St W) X where
  ren x := (B.names x).ren
  good := B.good
  step := B.step
  refl := B.refl
  trans := B.trans
  grows s := (B.grows s).1

/-- Calls of functions that are each other's are alike. -/
def Calls (call₁ : CallOf W) (call₂ : Nat → CallOf W) : Prop :=
  ∀ x i i' this this' args args', (B.names x).fn i i' → (B.names x).ren.same this this' → (B.names x).ren.all args args' →
    Like B.likeness B.likeness.Same x (call₁ i this args) (fun n => call₂ n i' this' args')

variable {B} {call₁ : CallOf W} {call₂ : Nat → CallOf W}

theorem like_run (C : B.Calls call₁ call₂) (k : Nat) : ∀ x q q', U.AlikeQ (B.names x) q q' →
    Like B.likeness B.likeness.Same x (P.run call₁ k q) (fun n => P.run (call₂ n) n q') := by
  have : ∀ x q q', U.AlikeQ (B.names x) q q' → ∀ a b, B.good x a b → ∀ r a', P.run call₁ k q a = some (r, a') →
      ∃ y r' b' N, (∀ n, N ≤ n → ∀ l, N ≤ l → P.run (call₂ n) l q' b = some (r', b')) ∧ LikeRes (B.likeness.Same y) (B.likeness.ren y) r r' ∧
        B.good y a' b' ∧ B.step x a b y a' b' := by
    induction k with
    | zero => intro x q q' _ a b _ r a' e; cases e
    | succ k ih =>
      intro x q q' h a b g r a' e
      obtain ⟨π, le, keeps, m⟩ := U.move (B.rest g) h
      have s₁ := fun o i => U.is_move (o := o) (i := i) q (w := a.world.rest)
      have s₂ := fun o i => U.is_move (o := o) (i := i) q' (w := b.world.rest)
      simp only [Platform.run] at e
      cases m₁ : P.move q a.world.rest with
      | done r₁ w =>
        cases m₂ : P.move q' b.world.rest with
        | done r₂ w' =>
          rw [m₁, m₂] at m; rw [m₁] at e s₁; rw [m₂] at s₂; cases e
          obtain ⟨y, rfl, g', s⟩ := B.now g le keeps m.2 s₁ s₂
          refine ⟨y, r₂, b.now w', 1, fun n _ l li => ?_, m.1, g', s⟩
          obtain ⟨l, rfl⟩ : ∃ j, l = j + 1 := ⟨l - 1, by omega⟩
          simp only [Platform.run, m₂]
        | on _ _ => rw [m₁, m₂] at m; exact m.elim
        | call _ _ _ _ _ => rw [m₁, m₂] at m; exact m.elim
      | on q₁ w =>
        cases m₂ : P.move q' b.world.rest with
        | on q₂ w' =>
          rw [m₁, m₂] at m; rw [m₁] at e s₁; rw [m₂] at s₂
          obtain ⟨y, rfl, g', s⟩ := B.now g le keeps m.2 s₁ s₂
          obtain ⟨z, r', b', N, z₁, l₁, g₁, t⟩ := ih y q₁ q₂ m.1 _ _ g' r a' e
          refine ⟨z, r', b', N + 1, fun n _ l li => ?_, l₁, g₁, B.trans s t⟩
          obtain ⟨l, rfl⟩ : ∃ j, l = j + 1 := ⟨l - 1, by omega⟩
          simp only [Platform.run, m₂]
          exact z₁ n (by omega) l (by omega)
        | done _ _ => rw [m₁, m₂] at m; exact m.elim
        | call _ _ _ _ _ => rw [m₁, m₂] at m; exact m.elim
      | call i this args w next =>
        cases m₂ : P.move q' b.world.rest with
        | call i' this' args' w' next' =>
          rw [m₁, m₂] at m; rw [m₁] at e s₁; rw [m₂] at s₂
          obtain ⟨f, t, as, al, on⟩ := m
          obtain ⟨y, rfl, g', s⟩ := B.now g le keeps al s₁ s₂
          simp only at e
          cases c : call₁ i this args (a.now w) with
          | none => rw [c] at e; cases e
          | some v =>
            obtain ⟨v, a₁⟩ := v
            rw [c] at e
            obtain ⟨z, v', b₁, N, z₁, l₁, g₁, t₁⟩ := C y i i' this this' args args' f t as _ _ g' _ _ c
            obtain ⟨u, r', b', K, z₂, l₂, g₂, t₂⟩ := ih z _ _ (on _ v v' (B.grows t₁) l₁) _ _ g₁ r a' e
            refine ⟨u, r', b', N + K + 1, fun n _ l li => ?_, l₂, g₂, B.trans s (B.trans t₁ t₂)⟩
            obtain ⟨l, rfl⟩ : ∃ j, l = j + 1 := ⟨l - 1, by omega⟩
            simp only [Platform.run, m₂, z₁ n (by omega)]
            exact z₂ n (by omega) l (by omega)
        | done _ _ => rw [m₁, m₂] at m; exact m.elim
        | on _ _ => rw [m₁, m₂] at m; exact m.elim
  intro x q q' h a b g r a' e
  obtain ⟨y, r', b', N, z, l, g', s⟩ := this x q q' h a b g r a' e
  exact ⟨y, r', b', N, fun n m => z n m n m, l, g', s⟩

/-- What the platform does at once, it does alike. -/
theorem like_does (y : String) {x : X} {args args' : List Value} (h : (B.names x).ren.all args args') :
    Like B.likeness B.likeness.Same x (P.does y args) (fun _ => P.does y args') := by
  intro a b g r a' e
  cases e
  obtain ⟨π, le, keeps, v, w⟩ := U.plain y (B.rest g) h
  obtain ⟨z, rfl, g', s⟩ := B.now g le keeps w (fun _ _ => U.is_plain y args) (fun _ _ => U.is_plain y args')
  exact ⟨z, .ok _, _, 0, fun _ _ => rfl, v, g', s⟩

/-- The two as hosts, each with calls of its own. How they run a function's code by its name does not matter here. -/
theorem like_host (C : B.Calls call₁ call₂) (code₁ : Platform.CodeOf W) (code₂ : Nat → Platform.CodeOf W) (k : Nat) :
    HostLike B.likeness (P.realHost code₁ call₁ k) (fun n => P.realHost (code₂ n) (call₂ n) n) where
  toPrimitive x v v' hint h :=
    (like_run C k x _ _ (U.ask (a := .toPrimitive v hint) (a' := .toPrimitive v' hint) ⟨h, rfl⟩)).bind fun y r r' _ e => by
      show Like B.likeness B.likeness.Same y (Platform.noObject r) (fun _ => Platform.noObject r')
      unfold Platform.noObject
      rw [← Renaming.same_tag e]
      split
      · exact .none _
      · exact .pure e
  instanceOf x a a' b b' h h' :=
    (like_run C k x _ _ (U.ask (a := .instanceOf a b) (a' := .instanceOf a' b') ⟨h, h'⟩)).bind fun _ _ _ _ e =>
      .pure (Renaming.same_boolean e)
  has x a a' b b' h h' :=
    (like_run C k x _ _ (U.ask (a := .has a b) (a' := .has a' b') ⟨h, h'⟩)).bind fun _ _ _ _ e =>
      .pure (Renaming.same_boolean e)
  fail x kind m := by
    intro a b g r a' e
    cases e
    obtain ⟨π, le, keeps, v, w⟩ := U.error kind m (B.rest g)
    obtain ⟨z, rfl, g', s⟩ := B.now g le keeps w (fun _ _ => U.is_error kind m) (fun _ _ => U.is_error kind m)
    exact ⟨z, .thr _, _, 0, fun _ _ => rfl, v, g', s⟩
  perform x op args args' n h := by
    cases op
    case closure c => cases n
    case direct c => cases n
    case plain y => exact like_does y h
    all_goals exact like_run C k x _ _ (U.ask ⟨rfl, h⟩)

end Between

end Js

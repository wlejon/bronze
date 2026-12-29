/-
Two machines that keep meeting: from every pair of states of `R` both end alike,
or both go on for ever, or both go on, at least a step each, to such a pair
again. Then they end alike from every such pair, or neither ends (`meets_ends`).
-/
import Js.Runs
namespace Js

variable {S₁ S₂ W : Type}

abbrev Pairs (S₁ S₂ : Type) := S₁ → Array Rec → S₂ → Array Rec → Prop

/-- From here the two end alike, or neither does, or both come to a pair of `R`;
each by a step at least, unless `p₁`, or `p₂`, says it has taken one. -/
inductive Meets (m₁ : Machine Value S₁) (m₂ : Machine Value S₂) (h : Host (State W)) (R : Pairs S₁ S₂) (p₁ p₂ : Bool)
    (s₁ : S₁) (w₁ : State W) (s₂ : S₂) (w₂ : State W) : Prop where
  | ended (r : Res Value) (k₁ k₂ : Nat) (w₁' w₂' : State W) (a : m₁.run h k₁ s₁ w₁ = some (r, w₁')) (b : m₂.run h k₂ s₂ w₂ = some (r, w₂'))
      (e : w₁'.world = w₂'.world)
  | hung (a : ∀ n, m₁.run h n s₁ w₁ = none) (b : ∀ n, m₂.run h n s₂ w₂ = none)
  | on (k₁ k₂ : Nat) (s₁' : S₁) (w₁' : State W) (s₂' : S₂) (w₂' : State W) (a : Goes m₁ h k₁ s₁ w₁ s₁' w₁') (b : Goes m₂ h k₂ s₂ w₂ s₂' w₂')
      (l₁ : p₁ = true ∨ 0 < k₁) (l₂ : p₂ = true ∨ 0 < k₂) (e : w₁'.world = w₂'.world) (r : R s₁' w₁'.records s₂' w₂'.records)

variable {m₁ : Machine Value S₁} {m₂ : Machine Value S₂} {h : Host (State W)} {R : Pairs S₁ S₂} {p₁ p₂ : Bool}
  {s₁ s₁' : S₁} {w₁ w₁' : State W} {s₂ s₂' : S₂} {w₂ w₂' : State W}

theorem Meets.swap (g : Meets m₁ m₂ h R p₁ p₂ s₁ w₁ s₂ w₂) : Meets m₂ m₁ h (fun a b c d => R c d a b) p₂ p₁ s₂ w₂ s₁ w₁ := by
  cases g with
  | ended r k₁ k₂ w₁' w₂' a b e => exact .ended r k₂ k₁ w₂' w₁' b a e.symm
  | hung a b => exact .hung b a
  | on k₁ k₂ s₁' w₁' s₂' w₂' a b l₁ l₂ e r => exact .on k₂ k₁ s₂' w₂' s₁' w₁' b a l₂ l₁ e.symm r

theorem Meets.left (e : m₁.run1 h s₁ w₁ = .on s₁' w₁') (g : Meets m₁ m₂ h R true p₂ s₁' w₁' s₂ w₂) : Meets m₁ m₂ h R p₁ p₂ s₁ w₁ s₂ w₂ := by
  cases g with
  | ended r k₁ k₂ u₁ u₂ a b e' => exact .ended r (k₁ + 1) k₂ u₁ u₂ (by simp only [Machine.run, e, a]) b e'
  | hung a b => exact .hung (fun n => by cases n <;> simp only [Machine.run, e, a]) b
  | on k₁ k₂ t₁ u₁ t₂ u₂ a b l₁ l₂ e' r => exact .on (k₁ + 1) k₂ t₁ u₁ t₂ u₂ (.step e a) b (.inr (Nat.succ_pos _)) l₂ e' r

theorem Meets.right (e : m₂.run1 h s₂ w₂ = .on s₂' w₂') (g : Meets m₁ m₂ h R p₁ true s₁ w₁ s₂' w₂') : Meets m₁ m₂ h R p₁ p₂ s₁ w₁ s₂ w₂ :=
  (Meets.left e g.swap).swap

theorem Meets.end (r : Res Value) (a : m₁.run1 h s₁ w₁ = .ends r w₁) (b : m₂.run1 h s₂ w₂ = .ends r w₂) (e : w₁.world = w₂.world) :
    Meets m₁ m₂ h R p₁ p₂ s₁ w₁ s₂ w₂ :=
  .ended r 1 1 w₁ w₂ (by simp only [Machine.run, a]) (by simp only [Machine.run, b]) e

theorem Meets.hang (a : m₁.run1 h s₁ w₁ = .hangs) (b : m₂.run1 h s₂ w₂ = .hangs) : Meets m₁ m₂ h R p₁ p₂ s₁ w₁ s₂ w₂ :=
  .hung (fun n => by cases n <;> simp only [Machine.run, a]) (fun n => by cases n <;> simp only [Machine.run, b])

theorem run_unique {S : Type} {m : Machine Value S} {s : S} {w : State W} {n k : Nat} {a b : Res Value × State W}
    (x : m.run h n s w = some a) (y : m.run h k s w = some b) : a = b := by
  have x := run_some (k := k) x
  have y := run_some (k := n) y
  rw [Nat.add_comm, y] at x
  cases x; rfl

theorem meets_forward (closed : ∀ s₁ (w₁ : State W) s₂ (w₂ : State W), R s₁ w₁.records s₂ w₂.records → w₁.world = w₂.world →
      Meets m₁ m₂ h R false false s₁ w₁ s₂ w₂) (n : Nat) : ∀ s₁ (w₁ : State W) s₂ (w₂ : State W), R s₁ w₁.records s₂ w₂.records → w₁.world = w₂.world →
      ∀ r w₁', m₁.run h n s₁ w₁ = some (r, w₁') → ∃ k w₂', m₂.run h k s₂ w₂ = some (r, w₂') ∧ w₁'.world = w₂'.world := by
  induction n using Nat.strongRecOn with
  | _ n ih =>
    intro s₁ w₁ s₂ w₂ q e r w₁' run
    cases closed s₁ w₁ s₂ w₂ q e with
    | ended r' k₁ k₂ u₁ u₂ a b e' =>
      have := run_unique run a
      cases this
      exact ⟨k₂, u₂, b, e'⟩
    | hung a _ => rw [a n] at run; cases run
    | on k₁ k₂ t₁ u₁ t₂ u₂ a b l₁ _ e' q' =>
      have l : 0 < k₁ := by rcases l₁ with l | l; cases l; exact l
      rcases Nat.lt_or_ge n k₁ with lt | ge
      · have x := run_some (k := k₁ - n) run
        have y := a.run 0
        rw [Nat.zero_add, show k₁ = n + (k₁ - n) by omega, x] at y
        cases y
      · have y := a.run (n - k₁)
        rw [Nat.sub_add_cancel ge, run] at y
        obtain ⟨k, u, z, e''⟩ := ih (n - k₁) (by omega) t₁ u₁ t₂ u₂ q' e' r w₁' y.symm
        exact ⟨k + k₂, u, by rw [b.run k, z], e''⟩

/-- The two end alike: with one result, in one state of the world. -/
theorem meets_ends (closed : ∀ s₁ (w₁ : State W) s₂ (w₂ : State W), R s₁ w₁.records s₂ w₂.records → w₁.world = w₂.world →
      Meets m₁ m₂ h R false false s₁ w₁ s₂ w₂) (q : R s₁ w₁.records s₂ w₂.records) (e : w₁.world = w₂.world) (r : Res Value) (w : W) :
    (∃ n recs, m₁.run h n s₁ w₁ = some (r, ⟨recs, w⟩)) ↔ ∃ n recs, m₂.run h n s₂ w₂ = some (r, ⟨recs, w⟩) := by
  constructor
  · rintro ⟨n, recs, a⟩
    obtain ⟨k, ⟨recs', w'⟩, b, e'⟩ := meets_forward closed n s₁ w₁ s₂ w₂ q e r _ a
    cases e'
    exact ⟨k, recs', b⟩
  · rintro ⟨n, recs, a⟩
    obtain ⟨k, ⟨recs', w'⟩, b, e'⟩ := meets_forward (R := fun a b c d => R c d a b) (fun s₂ w₂ s₁ w₁ q e => (closed s₁ w₁ s₂ w₂ q e.symm).swap)
      n s₂ w₂ s₁ w₁ q e.symm r _ a
    cases e'
    exact ⟨k, recs', b⟩

end Js

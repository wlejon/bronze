/-
Runs of a machine put together from parts: what the proofs that a machine does
what the evaluator does are made with.
-/
import Js.Machine
namespace Js

variable {S W : Type} {m : Machine Value S} {h : Host (State W)}

/-- `k` steps lead from one state to another. -/
inductive Goes (m : Machine Value S) (h : Host (State W)) : Nat → S → State W → S → State W → Prop where
  | refl {s w} : Goes m h 0 s w s w
  | step {k s w s₁ w₁ s₂ w₂} : m.run1 h s w = .on s₁ w₁ → Goes m h k s₁ w₁ s₂ w₂ → Goes m h (k + 1) s w s₂ w₂

theorem Goes.trans {k l s w s₁ w₁ s₂ w₂} (a : Goes m h k s w s₁ w₁) (b : Goes m h l s₁ w₁ s₂ w₂) :
    Goes m h (l + k) s w s₂ w₂ := by
  induction a with
  | refl => exact b
  | step e _ ih => exact .step e (ih b)

theorem Goes.run {k s w s₁ w₁} (a : Goes m h k s w s₁ w₁) (n : Nat) : m.run h (n + k) s w = m.run h n s₁ w₁ := by
  induction a with
  | refl => rfl
  | @step k s w _ _ _ _ e _ ih =>
    show m.run h ((n + k) + 1) s w = _
    simp only [Machine.run, e, ih]

theorem run_mono {n : Nat} : ∀ {k s w}, m.run h (n + k) s w = none → m.run h n s w = none := by
  induction n with
  | zero => intros; rfl
  | succ n ih =>
    intro k s w e
    rw [Nat.succ_add] at e
    simp only [Machine.run] at e ⊢
    cases q : m.run1 h s w <;> simp only [q] at e ⊢
    · exact ih e
    · cases e

theorem run_some {n k : Nat} {s w r} (e : m.run h n s w = some r) : m.run h (n + k) s w = some r := by
  induction n generalizing s w with
  | zero => simp [Machine.run] at e
  | succ n ih =>
    rw [Nat.succ_add]
    simp only [Machine.run] at e ⊢
    split at e <;> simp_all

/-- What a part of a run does, begun in `s`: it gives what `r` says, in a state
that `post` holds of, or throws it, or goes on for more than `n` steps. `fall`
holds of the states of a throw. -/
def Gives {α : Type} (m : Machine Value S) (h : Host (State W)) (n : Nat) (s : S) (w : State W)
    (r : Option (Res α × State W)) (fall : Value → S → Prop) (post : α → S → Prop) : Prop :=
  match r with
  | some (.ok a, w') => ∃ s', post a s' ∧ ∃ k, Goes m h k s w s' w'
  | some (.thr v, w') => ∃ s', fall v s' ∧ ∃ k, Goes m h k s w s' w'
  | none => m.run h n s w = none

section
variable {α β : Type} {n : Nat} {s s₁ : S} {w w₁ : State W} {r : Option (Res α × State W)}
  {fall fall' : Value → S → Prop} {post post' : α → S → Prop}

theorem Gives.less {k : Nat} (g : Gives m h (n + k) s w r fall post) : Gives m h n s w r fall post := by
  unfold Gives at *
  split <;> simp_all
  exact run_mono g

theorem Gives.on (e : m.run1 h s w = .on s₁ w₁) (g : Gives m h n s₁ w₁ r fall post) :
    Gives m h (n + 1) s w r fall post := by
  unfold Gives at *
  split at g
  · obtain ⟨s', p, k, g⟩ := g; exact ⟨s', p, k + 1, .step e g⟩
  · obtain ⟨s', p, k, g⟩ := g; exact ⟨s', p, k + 1, .step e g⟩
  · simp only [Machine.run, e]; exact g

theorem Gives.after {k : Nat} (e : Goes m h k s w s₁ w₁) (g : Gives m h n s₁ w₁ r fall post) :
    Gives m h n s w r fall post := by
  induction e with
  | refl => exact g
  | step e _ ih => exact ((ih g).on e).less

theorem Gives.hangs (e : m.run1 h s w = .hangs) : Gives m h n s w (none : Option (Res α × State W)) fall post := by
  cases n <;> simp [Gives, Machine.run, e]

theorem Gives.ok {a : α} (p : post a s) : Gives m h n s w (some (.ok a, w)) fall post := ⟨s, p, 0, .refl⟩
theorem Gives.thr {v : Value} (p : fall v s) : Gives m h n s w (some (.thr v, w) : Option (Res α × State W)) fall post :=
  ⟨s, p, 0, .refl⟩

theorem Gives.imp (g : Gives m h n s w r fall post) (p : ∀ a s, post a s → post' a s) : Gives m h n s w r fall post' := by
  unfold Gives at *
  split at g
  · obtain ⟨s', q, g⟩ := g; exact ⟨s', p _ _ q, g⟩
  · exact g
  · exact g

/-- A throw goes on, through frames that let it, before anything else. -/
theorem Gives.falls (g : Gives m h n s w r fall' post)
    (f : ∀ v s w, fall' v s → ∃ s', fall v s' ∧ ∃ k, Goes m h k s w s' w) : Gives m h n s w r fall post := by
  unfold Gives at *
  split at g
  · exact g
  · obtain ⟨s', q, k, g⟩ := g
    obtain ⟨s₂, q, l, g₂⟩ := f _ s' _ q
    exact ⟨s₂, q, _, g.trans g₂⟩
  · exact g

theorem Gives.bind {a : M (State W) β} {b : β → M (State W) α} {mid : β → S → Prop}
    (g : Gives m h n s w (a w) fall' mid)
    (f : ∀ v s w, fall' v s → ∃ s', fall v s' ∧ ∃ k, Goes m h k s w s' w)
    (rest : ∀ x s w, mid x s → Gives m h n s w (b x w) fall post) :
    Gives m h n s w ((a >>= b) w) fall post := by
  show Gives m h n s w (M.bind a b w) fall post
  unfold M.bind
  replace g := g.falls f
  cases e : a w with
  | none => rw [e] at g; exact g
  | some p =>
    obtain ⟨p, w'⟩ := p
    rw [e] at g
    cases p with
    | ok x => obtain ⟨s', q, k, g⟩ := g; exact (rest x s' w' q).after g
    | thr v => exact g

/-- An operation that is asked for -/
theorem Gives.perform {o : Op} {args : List Value} {s' : S} {post : Value → S → Prop} (e : m.step s = .op o args s')
    (p : ∀ v, post v (m.deliver s' v)) (f : ∀ v, fall v (m.raise s' v)) :
    Gives m h n s w (perform h o args w) fall post := by
  cases q : Js.perform h o args w with
  | none => exact .hangs (by simp only [Machine.run1, e, q])
  | some r =>
    obtain ⟨r, w'⟩ := r
    cases r with
    | ok v => exact ⟨_, p v, 1, .step (by simp only [Machine.run1, e, q]) .refl⟩
    | thr v => exact ⟨_, f v, 1, .step (by simp only [Machine.run1, e, q]) .refl⟩
end

end Js

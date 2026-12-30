/-
What is asked of a platform for steps to be moved (`Settled`) can be had too:
the small platform of Uniform.lean has it.
-/
import Js.Settled
import Js.Uniform
namespace Js.Moves
open Js.Small

/-- A thing that only the second has: a function's object that is no one's, or nothing, which is all else that is made here -/
def Unnamed (π : Names) (w : Array Nat) (e : Thing × Value) : Prop := match e.1 with
  | .function i _ => ∃ o, e.2 = .obj o true ∧ w[o]? = some i ∧ ∀ a, ¬π.ren.obj a o
  | .plain .. => e.2 = .undef

/-- They are not each other. -/
def Apart (e e' : Thing × Value) : Prop := ∀ o c, e.2 = .obj o c → e'.2 ≠ .obj o c

def Unmade (L : List (Thing × Value)) (π : Names) (w : Array Nat) : Prop := (∀ e ∈ L, Unnamed π w e) ∧ L.Pairwise Apart

theorem Unnamed.lt {π : Names} {w : Array Nat} {e : Thing × Value} (h : Unnamed π w e) {o : Nat} {c : Bool} (q : e.2 = .obj o c) : o < w.size := by
  obtain ⟨t, v⟩ := e
  cases t with
  | function i _ =>
    obtain ⟨o', e, k, _⟩ := h
    simp only at q; rw [q] at e; cases e
    exact Erase.got k
  | plain _ _ => simp only [Unnamed] at h; rw [h] at q; cases q

theorem Unnamed.imp {π π' : Names} {w w' : Array Nat} {e : Thing × Value} (h : Unnamed π w e) (k : ∀ (o i : Nat), w[o]? = some i → w'[o]? = some i)
    (n : ∀ a o, o < w.size → π'.ren.obj a o → π.ren.obj a o) : Unnamed π' w' e := by
  obtain ⟨t, v⟩ := e
  cases t with
  | function i _ =>
    obtain ⟨o, e, m, u⟩ := h
    exact ⟨o, e, k o i m, fun a q => u a (n a o (Erase.got m) q)⟩
  | plain _ _ => exact h

def small : Settled platform where
  late L := uniformWith _ (Unmade L) (fun h u => ⟨fun e m => Unnamed.imp (u.1 e m) (fun _ _ => id) fun a b _ => (h a b).1, u.2⟩)
    fun i h u => ⟨fun e m => Unnamed.imp (u.1 e m) (fun _ _ => kept) fun a o l q => (h a o q).resolve_right (Nat.ne_of_lt l), u.2⟩
  early := by
    intro L₁ L₂ π w w' t _ ⟨g, u, p⟩
    have old : ∀ e ∈ L₁ ++ L₂, Unnamed π (t.make platform w').2 e := fun e m => Unnamed.imp (u e m) (fun o i q => by
      cases t with
      | function _ _ => exact kept q
      | plain _ _ => exact q) fun _ _ _ => id
    refine ⟨fun o o' h => ?_, fun e m => ?_, ?_⟩
    · obtain ⟨i, i', e, e', f⟩ := g o o' h
      cases t with
      | function _ _ => exact ⟨i, i', e, kept e', f⟩
      | plain _ _ => exact ⟨i, i', e, e', f⟩
    · rcases List.mem_append.1 m with m | m
      · exact old e (List.mem_append_left _ m)
      · rcases List.mem_cons.1 m with rfl | m
        · cases t with
          | function i _ => exact ⟨w'.size, rfl, newest _ _, fun a q => by obtain ⟨_, _, _, e, _⟩ := g _ _ q; exact Nat.lt_irrefl _ (Erase.got e)⟩
          | plain _ _ => exact rfl
        · exact old e (List.mem_append_right _ m)
    · -- The new one is none of the others.
      have new : ∀ e ∈ L₁ ++ L₂, Apart e (t, (t.make platform w').1) ∧ Apart (t, (t.make platform w').1) e := by
        intro e m
        cases t with
        | function i _ =>
          refine ⟨fun o c q r => ?_, fun o c q r => ?_⟩
          · cases r; exact Nat.lt_irrefl _ ((u e m).lt q)
          · cases q; exact Nat.lt_irrefl _ ((u e m).lt r)
        | plain _ _ => exact ⟨fun o c _ r => (by cases r), fun o c q => (by cases q)⟩
      rw [List.pairwise_append] at p ⊢
      refine ⟨p.1, List.pairwise_cons.2 ⟨fun e m => (new e (List.mem_append_right _ m)).2, p.2.1⟩, fun e m e' m' => ?_⟩
      rcases List.mem_cons.1 m' with rfl | m'
      · exact (new e (List.mem_append_left _ m)).1
      · exact p.2.2 e m e' m'
  made := by
    intro L π w w' t t' v' _ l ⟨g, u, p⟩ _
    have mine := u _ List.mem_cons_self
    have others := fun e m => u e (List.mem_cons_of_mem _ m)
    obtain ⟨p₁, p₂⟩ := List.pairwise_cons.1 p
    match t, t', l with
    | .plain x args, .plain x' args', _ =>
      refine ⟨π, .refl π, fun _ _ => ⟨.inl, fun h => h.resolve_right id⟩, fun _ _ => .rfl, ?_, g, others, p₂⟩
      rw [show v' = .undef from mine]; exact rfl
    | .function i c, .function i' _, _ =>
      obtain ⟨o', rfl, k, n'⟩ := mine
      have n : ∀ b, ¬π.ren.obj w.size b := fun b h => by obtain ⟨_, _, e, _⟩ := g _ _ h; exact Nat.lt_irrefl _ (Erase.got e)
      refine ⟨more π w.size o' i i' n n', ⟨⟨fun _ _ => .inl, fun _ _ => id⟩, fun _ _ => .inl⟩, fun _ _ => .rfl, fun _ _ => .rfl, ⟨.inr ⟨rfl, rfl⟩, rfl⟩, ?_, fun e m => ?_, p₂⟩
      · rintro a b (h | ⟨rfl, rfl⟩)
        · obtain ⟨j, j', e, e', f⟩ := g a b h
          exact ⟨j, j', kept e, e', .inl f⟩
        · exact ⟨i, i', newest w i, k, .inr ⟨rfl, rfl⟩⟩
      · obtain ⟨t, v⟩ := e
        cases t with
        | plain _ _ => exact others _ m
        | function j d =>
          obtain ⟨q, rfl, k', u'⟩ := others _ m
          refine ⟨q, rfl, k', fun a h => ?_⟩
          rcases h with h | ⟨_, rfl⟩
          · exact u' a h
          · exact p₁ _ m _ _ rfl rfl
  drop := by
    intro L e π w w' ⟨g, u, p⟩
    exact ⟨g, fun e m => u e (List.mem_cons_of_mem _ m), (List.pairwise_cons.1 p).2⟩
  builtIn := by intro x _ w; exact ⟨.undef, rfl, fun m => ⟨.undef, fun _ _ => rfl⟩⟩
  class_ := by intro x _ o args w; exact ⟨.undef, rfl, fun _ _ => rfl⟩

end Js.Moves

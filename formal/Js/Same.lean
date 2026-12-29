/-
Whether two pieces of syntax, or two states of the source's machine, are the
same: decided, and at once where they are one object.
-/
import Js.Machine
namespace Js

mutual
def Expr.same : Expr → Expr → Bool
  | .lit v, .lit v' => v = v'
  | .ident x, .ident x' => x = x'
  | .typeofName x, .typeofName x' => x = x'
  | .func i, .func i' => i = i'
  | .opr op args, .opr op' args' => op = op' && sameExprs args args'
  | .logic k a b, .logic k' a' b' => k = k' && a.same a' && b.same b'
  | .cond c a b, .cond c' a' b' => c.same c' && a.same a' && b.same b'
  | .seq a b, .seq a' b' => a.same a' && b.same b'
  | .assign x e, .assign x' e' => x = x' && e.same e'
  | .assignOp op x e, .assignOp op' x' e' => op = op' && x = x' && e.same e'
  | .assignLogic k x e, .assignLogic k' x' e' => k = k' && x = x' && e.same e'
  | .update u p x, .update u' p' x' => u = u' && p = p' && x = x'
  | .steps ss g, .steps ss' g' => sameSteps ss ss' && g = g'
  | .scope xs e, .scope xs' e' => xs = xs' && e.same e'
  | .init x e, .init x' e' => x = x' && e.same e'
  | .throw e, .throw e' => e.same e'
  | .caught e x h, .caught e' x' h' => e.same e' && x = x' && h.same h'
  | _, _ => false
def Step.same : Step → Step → Bool
  | .eval e, .eval e' => e.same e'
  | .op o args, .op o' args' => o = o' && args = args'
  | .only c w g, .only c' w' g' => c = c' && w = w' && g = g'
  | _, _ => false
def sameSteps : List Step → List Step → Bool
  | [], [] => true
  | a :: as, b :: bs => a.same b && sameSteps as bs
  | _, _ => false
def sameExprs : List Expr → List Expr → Bool
  | [], [] => true
  | a :: as, b :: bs => a.same b && sameExprs as bs
  | _, _ => false
end

mutual
theorem Expr.same_iff (a b : Expr) : a.same b = true ↔ a = b := by
  cases a <;> cases b <;>
    simp [Expr.same, Expr.same_iff, sameExprs_iff, sameSteps_iff, and_assoc]
termination_by structural a
theorem Step.same_iff (a b : Step) : a.same b = true ↔ a = b := by
  cases a <;> cases b <;> simp [Step.same, Expr.same_iff, and_assoc]
termination_by structural a
theorem sameSteps_iff (a b : List Step) : sameSteps a b = true ↔ a = b := by
  cases a <;> cases b <;> simp [sameSteps, Step.same_iff, sameSteps_iff]
termination_by structural a
theorem sameExprs_iff (a b : List Expr) : sameExprs a b = true ↔ a = b := by
  cases a <;> cases b <;> simp [sameExprs, Expr.same_iff, sameExprs_iff]
termination_by structural a
end

instance : DecidableEq Expr := fun a b =>
  decidable_of_iff (withPtrEq a b (fun _ => a.same b) (fun e => (Expr.same_iff a b).2 e) = true) (Expr.same_iff a b)

instance : DecidableEq Step := fun a b =>
  decidable_of_iff (withPtrEq a b (fun _ => a.same b) (fun e => (Step.same_iff a b).2 e) = true) (Step.same_iff a b)

mutual
def Stmt.same: Stmt → Stmt → Bool
  | .expr e, .expr e' => e = e'
  | .let x e, .let x' e' => x = x' && e = e'
  | .const x e, .const x' e' => x = x' && e = e'
  | .var x e, .var x' e' => x = x' && e = e'
  | .declare x k, .declare x' k' => x = x' && k = k'
  | .block b, .block b' => sameStmts b b'
  | .ite c a b, .ite c' a' b' => c = c' && sameStmts a a' && sameStmts b b'
  | .while c b, .while c' b' => c = c' && sameStmts b b'
  | .doWhile b c, .doWhile b' c' => sameStmts b b' && c = c'
  | .for i c u b, .for i' c' u' b' => sameStmts i i' && c = c' && u = u' && sameStmts b b'
  | .brk l, .brk l' => l = l'
  | .cont l, .cont l' => l = l'
  | .ret e, .ret e' => e = e'
  | .throw e, .throw e' => e = e'
  | .labeled l s, .labeled l' s' => l = l' && s.same s'
  | .tryCatch b x h, .tryCatch b' x' h' => sameStmts b b' && x = x' && sameStmts h h'
  | .tryFinally b f, .tryFinally b' f' => sameStmts b b' && sameStmts f f'
  | .switch e cs, .switch e' cs' => e = e' && sameCases cs cs'
  | _, _ => false
def sameStmts : List Stmt → List Stmt → Bool
  | [], [] => true
  | a :: as, b :: bs => a.same b && sameStmts as bs
  | _, _ => false
def sameCases : List (Option Expr × List Stmt) → List (Option Expr × List Stmt) → Bool
  | [], [] => true
  | (e, a) :: as, (e', b) :: bs => e = e' && sameStmts a b && sameCases as bs
  | _, _ => false
end

mutual
theorem Stmt.same_iff : ∀ a b : Stmt, a.same b = true ↔ a = b := by
  intro a b
  cases a <;> cases b <;>
    simp [Stmt.same, Stmt.same_iff, sameStmts_iff, sameCases_iff, and_assoc]
theorem sameStmts_iff : ∀ a b : List Stmt, sameStmts a b = true ↔ a = b := by
  intro a b
  cases a <;> cases b <;> simp [sameStmts, Stmt.same_iff, sameStmts_iff]
theorem sameCases_iff : ∀ a b : List (Option Expr × List Stmt), sameCases a b = true ↔ a = b := by
  intro a b
  match a, b with
  | [], [] => simp [sameCases]
  | [], _ :: _ => simp [sameCases]
  | _ :: _, [] => simp [sameCases]
  | (e, a) :: as, (e', b) :: bs => simp [sameCases, sameStmts_iff, sameCases_iff]
end

instance : DecidableEq Stmt := fun a b =>
  decidable_of_iff (withPtrEq a b (fun _ => a.same b) (fun e => (Stmt.same_iff a b).2 e) = true) (Stmt.same_iff a b)

deriving instance DecidableEq for RefUse
deriving instance DecidableEq for Frame
deriving instance DecidableEq for Ctl
deriving instance DecidableEq for J

end Js

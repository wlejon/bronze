/-
The syntax the definition is given for. A form whose evaluation is only to
evaluate its operands from left to right and then do one operation on their
values (`a + b`, `a.k`, `f(x)`, `a.k = v`, `new C(x)`, a template's
substitution) is `opr`; `this` is the name "this".

A form that does more with the values it has (`a.k(x)`, `a.k += v`, `a?.b`) is
the list of its steps, as the standard writes them.
-/
import Js.Operation
namespace Js

/-- What has the language's values in it -/
class Lit (V : Type) where
  lit : Value → V
export Lit (lit)
instance : Lit Value := ⟨id⟩

inductive Cond (V : Type) where
  | truthy (v : V)
  | nullish (v : V)
  | same (a b : V)      -- IsStrictlyEqual
  deriving DecidableEq, Repr

def Cond.map {V V' : Type} (g : V → V') : Cond V → Cond V'
  | .truthy v => .truthy (g v)
  | .nullish v => .nullish (g v)
  | .same a b => .same (g a) (g b)

/-- Whether the condition holds of values -/
def Cond.holds : Cond Value → Bool
  | .truthy v => toBoolean v
  | .nullish v => isNullish v
  | .same a b => strictEqual a b

/-- The value of a step before -/
def pick {V : Type} [Lit V] (vs : List V) (i : Nat) : V := vs.getD i (lit .undef)

inductive LogicOp where
  | and | or | nullish
  deriving DecidableEq, Repr, Hashable

mutual
inductive Expr where
  | lit (v : Value)
  | ident (x : String)
  | typeofName (x : String)                                  -- `typeof x`
  | func (i : Nat)                                           -- the `i`th function of the program, made here (15.2.5, 15.3.4)
  | opr (op : Op) (args : List Expr)
  | logic (k : LogicOp) (a b : Expr)
  | cond (c a b : Expr)
  | seq (a b : Expr)
  | assign (x : String) (e : Expr)
  | assignOp (op : BinOp) (x : String) (e : Expr)            -- `x += e`
  | assignLogic (k : LogicOp) (x : String) (e : Expr)        -- `x ??= e`
  | update (up isPrefix : Bool) (x : String)                 -- `++x`, `x--`
  | steps (ss : List Step) (gives : Nat)                     -- the value of step `gives`, the first being 0
  -- Four that no source has in it: the steps of a pattern, a class and the like are written with them.
  | scope (names : List (String × Bool)) (e : Expr)          -- in a new record with these bindings, none with a value; whether each is constant
  | init (x : String) (e : Expr)                             -- InitializeBinding (9.1.1.1.4), and the value
  | throw (e : Expr)
  | caught (e : Expr) (x : String) (handler : Expr)          -- `e`, or where it throws `handler`, with what was thrown as `x`
  deriving Repr, BEq
/-- One step. Each has a value but `only`. -/
inductive Step where
  | eval (e : Expr)
  | op (o : Op) (args : List Nat)                            -- of the values of steps before
  | only (c : Cond Nat) (want : Bool) (gives : Nat)          -- goes on if the condition is so, and else gives that value
  deriving Repr, BEq
end
instance : Inhabited Expr := ⟨.lit .undef⟩

inductive Stmt where
  | expr (e : Expr)
  | «let» (x : String) (e : Option Expr)
  | const (x : String) (e : Expr)
  | var (x : String) (e : Option Expr)
  | declare (x : String) (constant : Bool)                  -- a `let` or `const` that `init` gives its value, as those of a pattern
  | block (body : List Stmt)
  | ite (c : Expr) (a b : List Stmt)
  | while (c : Expr) (body : List Stmt)
  | doWhile (body : List Stmt) (c : Expr)
  | for (init : List Stmt) (c u : Option Expr) (body : List Stmt)
  | brk (l : Option String)
  | cont (l : Option String)
  | ret (e : Option Expr)
  | throw (e : Expr)
  | labeled (l : String) (s : Stmt)
  | tryCatch (body : List Stmt) (x : Option String) (handler : List Stmt)
  | tryFinally (body final : List Stmt)                      -- one with a `catch` too is that inside this
  | switch (e : Expr) (cases : List (Option Expr × List Stmt))
  deriving Inhabited, Repr, BEq

/-- 8.2.4 LexicallyScopedDeclarations of a statement list: the names, and whether each is a `const`. -/
def lexical : List Stmt → List (String × Bool)
  | [] => []
  | .let x _ :: rest => (x, false) :: lexical rest
  | .const x _ :: rest => (x, true) :: lexical rest
  | .declare x constant :: rest => (x, constant) :: lexical rest
  | _ :: rest => lexical rest

mutual
/-- 8.2.6 VarDeclaredNames -/
def Stmt.vars : Stmt → List String
  | .var x _ => [x]
  | .block body => varsOf body
  | .ite _ a b => varsOf a ++ varsOf b
  | .while _ body => varsOf body
  | .doWhile body _ => varsOf body
  | .for init _ _ body => varsOf init ++ varsOf body
  | .labeled _ s => s.vars
  | .tryCatch body _ handler => varsOf body ++ varsOf handler
  | .tryFinally body final => varsOf body ++ varsOf final
  | .switch _ cases => varsOfCases cases
  | _ => []
def varsOf : List Stmt → List String
  | [] => []
  | s :: rest => s.vars ++ varsOf rest
def varsOfCases : List (Option Expr × List Stmt) → List String
  | [] => []
  | (_, body) :: rest => varsOf body ++ varsOfCases rest
end

/-- A function with parameters that are names. -/
structure Fn where
  params : List String
  body : List Stmt
  strict : Bool
  deriving Inhabited, Repr, BEq

/-- What a binding is found by: a name, or in compiled code a slot. -/
inductive Key where
  | name (x : String)
  | slot (i : Nat)
  deriving DecidableEq, Repr, Hashable

/-- A binding of a record; one with no value is not initialized. -/
structure Cell (V : Type) where
  value : Option V
  constant : Bool := false
  deriving DecidableEq, Repr

end Js

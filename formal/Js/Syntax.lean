/-
The syntax the definition is given for. A form whose evaluation is only to
evaluate its operands from left to right and then do one operation on their
values (`a + b`, `a.k`, `f(x)`, `a.k = v`, `new C(x)`, a template's
substitution) is `opr`; `this` is the name "this".
-/
import Js.Operation
namespace Js

inductive LogicOp where
  | and | or | nullish
  deriving DecidableEq, Repr, Hashable

inductive Expr where
  | lit (v : Value)
  | ident (x : String)
  | typeofName (x : String)                                  -- `typeof x`
  | opr (op : Op) (args : List Expr)
  | logic (k : LogicOp) (a b : Expr)
  | cond (c a b : Expr)
  | seq (a b : Expr)
  | assign (x : String) (e : Expr)
  | assignOp (op : BinOp) (x : String) (e : Expr)            -- `x += e`
  | assignLogic (k : LogicOp) (x : String) (e : Expr)        -- `x ??= e`
  | update (up isPrefix : Bool) (x : String)                 -- `++x`, `x--`
  | callMember (o : Expr) (key : String) (args : List Expr)  -- `o.key(...)`
  | callAt (o k : Expr) (args : List Expr)                   -- `o[k](...)`
  deriving Inhabited, Repr, BEq

inductive Stmt where
  | expr (e : Expr)
  | «let» (x : String) (e : Option Expr)
  | const (x : String) (e : Expr)
  | var (x : String) (e : Option Expr)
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

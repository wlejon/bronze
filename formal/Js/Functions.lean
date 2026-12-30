/-
Functions that bronze wrote out, in the terms of the definition: their
parameters (10.2.11), `this`, what a constructor of a class does besides what
is in its body, and the bodies of generators. Source.lean reads what is in them.
-/
import Js.Source
namespace Js.Read

mutual
/-- Statements with each in them that `f` has another for replaced, and `g` of the expressions of the others -/
partial def allOver (f : Stmt → Option Stmt) (body : List Stmt) (g : Expr → Expr := id) : List Stmt := body.map (over f g)
partial def over (f : Stmt → Option Stmt) (g : Expr → Expr) (s : Stmt) : Stmt :=
  let go (body : List Stmt) := allOver f body g
  match f s, s with
  | some s, _ => s
  | _, .expr e => .expr (g e)
  | _, .let x e => .let x (e.map g)
  | _, .const x e => .const x (g e)
  | _, .var x e => .var x (e.map g)
  | _, .ret e => .ret (e.map g)
  | _, .throw e => .throw (g e)
  | _, .block body => .block (go body)
  | _, .ite c a b => .ite (g c) (go a) (go b)
  | _, .while c body => .while (g c) (go body)
  | _, .doWhile body c => .doWhile (go body) (g c)
  | _, .for init c u body => .for (go init) (c.map g) (u.map g) (go body)
  | _, .labeled l s => .labeled l (over f g s)
  | _, .tryCatch body x handler => .tryCatch (go body) x (go handler)
  | _, .tryFinally body final => .tryFinally (go body) (go final)
  | _, .switch e cases => .switch (g e) (cases.map fun (t, body) => (t.map g, go body))
  | _, s => s
end

/-- Statements whose `var`s are bound already -/
def withoutVars : List Stmt → List Stmt := allOver fun
  | .var _ none => some (.block [])
  | .var x (some e) => some (.expr (.assign x e))
  | _ => none

/-- The body of a constructor of a class that extends another (10.2.2, 10 to 13): what it returns is looked at outside of all of it, and is
`this` if there is nothing. -/
def ofDerived (this : Expr) (body : List Stmt) : List Stmt :=
  let returned := "%returned"
  let body := allOver (fun
    | .ret e => some (.block (e.toList.map (fun e => .expr (.assign returned e)) ++ [.brk (some "%body")]))
    | _ => none) body
  [.let returned none, .labeled "%body" (.block body),
    .ite (.opr .isObject [.ident returned]) [.ret (some (.ident returned))] [
      .ite (.opr .isUndef [.ident returned]) [.ret (some this)]
        [.expr (.opr (.raise .type "Derived constructors may only return object or undefined") [])]]]

/-- The body of a generator, which is made to return by a throw: no `catch` of the program's gets that. What an async generator returns is
awaited (14.10.1). -/
partial def ofGenerator (async : Bool) : List Stmt → List Stmt := allOver fun
  | .ret (some e) => some (.ret (some (if async then other "await" [e] else e)))
  | .tryCatch body x handler =>
    let thrown := .ident "%thrown"
    let binds := match x with
      | some x => [.let x (some thrown)]
      | none => []
    some (.tryCatch (ofGenerator async body) (some "%thrown")
      [.ite (other "is a return" [thrown]) [.throw thrown] [], .block (binds ++ [.block (ofGenerator async handler)])])
  | _ => none

/-- An expression with each in it that `f` has another for replaced -/
partial def exprOver (f : Expr → Option Expr) (e : Expr) : Expr :=
  let go := exprOver f
  match f e, e with
  | some e, _ => e
  | _, .opr op args => .opr op (args.map go)
  | _, .logic k a b => .logic k (go a) (go b)
  | _, .cond c a b => .cond (go c) (go a) (go b)
  | _, .seq a b => .seq (go a) (go b)
  | _, .assign x e => .assign x (go e)
  | _, .assignOp op x e => .assignOp op x (go e)
  | _, .assignLogic k x e => .assignLogic k x (go e)
  | _, .steps ss gives => .steps (ss.map fun
    | .eval e => .eval (go e)
    | s => s) gives
  | _, .scope names e => .scope names (go e)
  | _, .init x e => .init x (go e)
  | _, .throw e => .throw (go e)
  | _, .caught e x handler => .caught (go e) x (go handler)
  | _, e => e

/-- What a pattern does with its iterator at a throw, where that is a return: it is closed, and what that throws goes on instead. -/
def closesLoudly : Expr → Expr := exprOver fun
  | .opr (.host (.other "close quietly")) args =>
    let set (b : Bool) : Expr := .assign isReturning (.lit (.bool b))
    some (.seq (set false) (.seq (other "close the iterator" args) (set true)))
  | _ => none

/-- The expressions of a body that can stop: where a pattern's iterator is closed at a throw -/
partial def exprStops : Expr → Expr := exprOver fun
  | .caught e "%error" handler => some (.caught (exprStops e) "%error" (.cond (.ident isReturning) (closesLoudly handler) (exprStops handler)))
  | _ => none

/-- The body of a compiled function that can stop, where a return that no statement says is a throw with `%returning` true: no `catch` of the
program's gets that, and what a `finally` does instead of it is no return. -/
partial def stopping (async : Bool) (body : List Stmt) : List Stmt := (allOver · body exprStops) fun
  | .ret (some e) => some (.ret (some (if async then awaited (exprStops e) else exprStops e)))      -- 14.10.1
  -- A loop's: at a return the `finally` in it closes the iterator, as at a `break`.
  | .tryCatch body (some "%error") handler =>
    some (.tryCatch (stopping async body) (some "%error") [.ite (.ident isReturning) [.throw (.ident "%error")] (stopping async handler)])
  | .tryCatch body x handler =>
    let thrown := .ident "%thrown"
    let binds := match x with
      | some x => [.let x (some thrown)]
      | none => []
    some (.tryCatch (stopping async body) (some "%thrown")
      [.ite (.ident isReturning) [.throw thrown] [], .block (binds ++ [.block (stopping async handler)])])
  | .tryFinally body final =>
    let was := "%was returning"
    some (.tryFinally (stopping async body) [.const was (.ident isReturning), .expr (.assign isReturning (.lit (.bool false))),
      .block (stopping async final), .expr (.assign isReturning (.ident was))])
  | _ => none

structure Params where
  names : List String
  rest : Option String
  body : List Stmt
  length : Nat              -- how many a call is expected to give (15.1.5)
  simple : Bool             -- 15.1.3 IsSimpleParameterList

/-- The parameters and the body of a function (10.2.11). Where a parameter is more than a name, the arguments have names of their own, the
parameters are bindings that get their values one after the other, and the body's `var`s are a scope inside that. -/
def withParams (strict usesArguments : Bool) (params : List Sx) (rest : Sx) (body : List Stmt) : R Params := do
  let plain (p : Sx) : Bool := match p with
    | .text _ => true
    | _ => false
  let names ← params.filterMapM fun
    | .text x => some <$> named x
    | _ => .ok none
  if params.all plain && !(rest matches .list _) then
    let rest ← label rest
    return ⟨names, rest, body, params.length, rest.isNone⟩
  let given (i : Nat) : String := s!"%argument{i}"
  let targets ← params.mapM fun
    | .text x => return (.list [.word "name", .text x], .word "none")
    | .list [.word "param", target, filler] => return (target, filler)
    | _ => .error "a parameter of another kind"
  let binds ← targets.zipIdx.mapM fun ((target, filler), i) => return Stmt.expr (← goesTo strict .new 0 target (.ident (given i)) filler)
  let last ← match rest with
    | .word "none" => pure none
    | .text x => pure (some (Sx.list [.word "name", .text x]))
    | p => pure (some p)
  let bindLast ← match last with
    | some target => pure [Stmt.expr (← goesTo strict .new 0 target (.ident "%rest") (.word "none"))]
    | none => pure []
  let all := (← (targets.map (·.1) ++ last.toList).mapM bound).flatten
  let known := if usesArguments then "arguments" :: all else all
  let vars := (varsOf body).eraseDups
  let kept (x : String) : String := "%parameter " ++ x
  let inner : List Stmt :=
    (vars.filter known.contains).map (fun x => .const (kept x) (.ident x)) ++
    [.block (vars.map (fun x => .let x (if known.contains x then some (.ident (kept x)) else none)) ++ [.block (withoutVars body)])]
  let length := (targets.takeWhile fun (_, filler) => filler matches .word "none").length
  return ⟨(List.range params.length).map given, last.map fun _ => "%rest", all.map (.declare · false) ++ binds ++ bindLast ++ inner, length, false⟩

/-- A compiled function. `usesThis` is whether `this` is in it, or in an arrow in it: it is bound to only then where it is not in strict mode,
as nothing can tell. What the parameters are given is given by the call, an array of the rest among it.

One that can stop is two: a call of the first starts the second, its body, with what it was given (27.5.3.2, 27.7.5.1, 27.6.3.2). -/
partial def functionOf (kind : String) : Sx → R Fn
  | .list [.word "starts", .word kind, .word usesThis, .nat params, .nat body] =>
    let given := (List.range params).map fun i => s!"%argument{i}"
    let this := if usesThis = "this" then ["this"] else []
    .ok ⟨given, [.ret (some (other ("start " ++ kind) (.func body :: (this ++ given).map .ident)))], true⟩
  | .list [.word "coroutine", .word kind, f] => functionOf kind f
  -- Its `arguments` come before its parameters. Where they may be how many there are, it has `n` parameters for what it is given, more than the
  -- source has names for.
  | .list [.word "with-arguments", .word "list", f] => do
    let f ← functionOf (kind ++ "+") f
    return { f with params := "arguments" :: f.params }
  | .list [.word "with-arguments", .nat n, f] => do
    let f ← functionOf (kind ++ "+") f
    if n < f.params.length then throw "a function with fewer parameters than its source"
    let f := { f with params := f.params ++ (List.range (n - f.params.length)).map fun i => s!"%more {i}" }
    let came (i : Nat) : String := s!"%came {i}"
    let array := if n = 0 then plain "array" [] else other "array of length" [.lit (.num (Num.ofNat n))]
    let list := holding "%list" array (inTurn ((List.range n).map (fun i =>
        other "define" [.ident "%list", .lit (.str (Str.of (toString i))), .ident (came i)]) ++
      [.opr (.host (.set (Str.of "length") false)) [.ident "%list", .ident "arguments"], .ident "%list"]))
    let filled := allOver (fun _ => none) f.body (exprOver fun
      | .opr (.host (.other "%list of arguments")) [] => some list
      | _ => none)
    return { f with params := "arguments" :: f.params, body := f.params.zipIdx.map (fun (x, i) => .const (came i) (.ident x)) ++ filled }
  | .list [.word mode, .word usesThis, .list params, rest, body, .list first] => do
    let strict := mode = "strict"
    let usesArguments := kind.endsWith "+"
    let kind := (kind.dropEndWhile (· == '+')).toString
    let body ← stmts strict body
    let starts : Stmt := .expr (other "suspend start" [undefined])
    let p ← withParams strict usesArguments params rest (if kind.endsWith "generator" then starts :: body else body)
    let p := if !kind.endsWith "generator" then p else
      { p with body := [.let isReturning (some (.lit (.bool false))), .tryCatch (stopping (kind = "async-generator") p.body) (some "%thrown")
        [.ite (.ident isReturning) [.ret (some (.ident "%thrown"))] [.throw (.ident "%thrown")]]] }
    -- What an arrow in it reads as its `new.target`
    let isTarget : Sx → Bool | .list [.word "bind-new-target"] => true | _ => false
    let target : List Stmt := if first.any isTarget then [.const "new.target" (other "new target" [])] else []
    -- What a `super()` that may run after another asks
    let isAllocated : Sx → Bool | .list [.word "bind-allocated"] => true | _ => false
    let target := target ++ if first.any isAllocated then [.const allocated (.ident "this"), .let isGiven (some (.lit (.bool false)))] else []
    let isFlagged : Sx → Bool | .list [.word "bind-flagged"] => true | _ => false
    let flagged := first.any isFlagged
    let first ← (first.filter fun e => !isTarget e && !isAllocated e && !isFlagged e).mapM fun e => return Stmt.expr (← expr strict e)
    let sloppy ← bindsThis
    let this : List Stmt := match usesThis with
      | "none" => if first.isEmpty then [] else [.const sloppyThis (.ident "this")]
      | "derived" => [if flagged then .let sloppyThis (some undefined) else .declare sloppyThis true, .let isBound (some (.lit (.bool false)))]
      | _ => [.const sloppyThis (if strict then .ident "this" else sloppy)]
    return ⟨p.names ++ p.rest.toList, this ++ target ++ first ++ (if usesThis = "derived" then ofDerived (if flagged then flaggedThis else .ident sloppyThis) p.body else p.body), strict⟩
  | _ => .error "a function of another kind"
def function : Sx → R Fn := functionOf ""

end Js.Read

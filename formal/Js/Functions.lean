/-
Functions that bronze wrote out, in the terms of the definition: their
parameters (10.2.11), `this`, what a constructor of a class does besides what
is in its body, and the bodies of generators. Source.lean reads what is in them.
-/
import Js.Source
namespace Js.Read

mutual
/-- Statements with each in them that `f` has another for replaced -/
partial def allOver (f : Stmt → Option Stmt) (body : List Stmt) : List Stmt := body.map (over f)
partial def over (f : Stmt → Option Stmt) (s : Stmt) : Stmt := match f s, s with
  | some s, _ => s
  | _, .block body => .block (allOver f body)
  | _, .ite c a b => .ite c (allOver f a) (allOver f b)
  | _, .while c body => .while c (allOver f body)
  | _, .doWhile body c => .doWhile (allOver f body) c
  | _, .for init c u body => .for (allOver f init) c u (allOver f body)
  | _, .labeled l s => .labeled l (over f s)
  | _, .tryCatch body x handler => .tryCatch (allOver f body) x (allOver f handler)
  | _, .tryFinally body final => .tryFinally (allOver f body) (allOver f final)
  | _, .switch e cases => .switch e (cases.map fun (t, body) => (t, allOver f body))
  | _, s => s
end

/-- Statements whose `var`s are bound already -/
def withoutVars : List Stmt → List Stmt := allOver fun
  | .var _ none => some (.block [])
  | .var x (some e) => some (.expr (.assign x e))
  | _ => none

/-- The body of a constructor of a class that extends another (10.2.2, 10 to 13): what it returns is looked at outside of all of it, and is
`this` if there is nothing. -/
def ofDerived (body : List Stmt) : List Stmt :=
  let returned := "%returned"
  let body := allOver (fun
    | .ret e => some (.block (e.toList.map (fun e => .expr (.assign returned e)) ++ [.brk (some "%body")]))
    | _ => none) body
  [.let returned none, .labeled "%body" (.block body),
    .ite (.opr .isObject [.ident returned]) [.ret (some (.ident returned))] [
      .ite (.opr .isUndef [.ident returned]) [.ret (some (.ident sloppyThis))]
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
as nothing can tell. What the parameters are given is given by the call, an array of the rest among it. -/
def function : Sx → R Fn
  | .list [.word mode, .word usesThis, .list params, rest, body, .list first] => do
    let strict := mode = "strict"
    let p ← withParams strict false params rest (← stmts strict body)
    let first ← first.mapM fun e => return Stmt.expr (← expr strict e)
    let sloppy ← bindsThis
    let this : List Stmt := match usesThis with
      | "none" => if first.isEmpty then [] else [.const sloppyThis (.ident "this")]
      | "derived" => [.declare sloppyThis true, .let isBound (some (.lit (.bool false)))]
      | _ => [.const sloppyThis (if strict then .ident "this" else sloppy)]
    return ⟨p.names ++ p.rest.toList, this ++ first ++ (if usesThis = "derived" then ofDerived p.body else p.body), strict⟩
  | _ => .error "a function of another kind"

end Js.Read

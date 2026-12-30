/-
Expressions made of others, that Source.lean writes forms of the language with,
and what stops a function: `await`, `yield` and `yield*`.

A name that starts with `%` is one no source can have.
-/
import Js.Text
import Js.Syntax
namespace Js.Read

/-- The pieces of a template joined, one after the other -/
def joined : List Expr → Expr
  | [] => .lit (text "")
  | e :: rest => rest.foldl (fun a b => .opr .concat [a, b]) e

def undefined : Expr := .lit .undef
def other (name : String) (args : List Expr) : Expr := .opr (.host (.other name)) args
/-- What is done without a throw or a call, whatever it is given here -/
def plain (name : String) (args : List Expr) : Expr := .opr (.host (.plain name)) args
def getOf (key : String) (e : Expr) : Expr := .opr (.host (.get (Str.of key))) [e]

/-- One after the other; the value of the last -/
def inTurn : List Expr → Expr
  | [] => undefined
  | [e] => e
  | e :: rest => .seq e (inTurn rest)

/-- `body`, where `x` is the value of `v` -/
def holding (x : String) (v body : Expr) : Expr := .scope [(x, true)] (.seq (.init x v) body)

/-- Whether `arguments` is a number: how many there are -/
def isCount : Expr := .opr (.bin .seq) [.opr (.un .typeOf) [.ident "arguments"], .lit (.str (Str.of "number"))]

/-! ## What stops a compiled function

The platform is asked for it, and gives what the function goes on with, and then says how: with the next value (0), a throw (1) or a
return (2). -/

/-- A stop, and what is done after it with what it gave, `sent`, and how, `%how` -/
def stops (how sent : String) (e after : Expr) : Expr :=
  holding sent (other ("suspend " ++ how) [e]) (holding "%how" (other "resumption" []) after)
def isHow (n : Nat) : Expr := .opr (.bin .seq) [.ident "%how", .lit (.num (Num.ofNat n))]

/-- 27.7.5.3 Await -/
def awaited (e : Expr) : Expr :=
  let settled := Expr.ident "%settled"
  stops "await" "%settled" e (.cond (isHow 1) (.throw settled) settled)

/-- 7.4.13 AsyncIteratorClose. Quietly: a throw is on its way. -/
def closesAsync (quietly : Bool) (it : Expr) : Expr :=
  let closing := Expr.ident "%closing"
  holding "%closing" (other (if quietly then "async iterator close quietly" else "async iterator close") [it])
    (.cond (.opr .nullish [closing]) undefined (if quietly then awaited closing else other "check iterator result" [awaited closing]))

/-- Whether what is thrown is no throw but a return: no expression can return but one that stops. Functions.lean has what catches it. -/
def isReturning : String := "%returning"
def returning (v : Expr) : Expr := holding "%given" v (.seq (.assign isReturning (.lit (.bool true))) (.throw (.ident "%given")))

/-- 27.5.3.7 Yield, 27.6.3.8 AsyncGeneratorYield -/
def yielded (async : Bool) (e : Expr) : Expr :=
  let sent := Expr.ident "%sent"
  stops "yield" "%sent" (if async then awaited e else e)
    (.cond (isHow 0) sent (.cond (isHow 1) (.throw sent) (returning (if async then awaited sent else sent))))

/-- 15.5.5, `yield*`: the statements that come to its value, in `%out` -/
def handsOn (async : Bool) (e : Expr) : List Stmt :=
  let name (x : String) : Expr := .ident x
  let set (x : String) (v : Expr) : Stmt := .expr (.assign x v)
  let number (n : Nat) : Expr := .lit (.num (Num.ofNat n))
  let returned := Expr.opr (.bin .seq) [name "%way", number 2]
  let result := name "%result"
  let again : List Stmt := if async then [
      .const "%sent" (other "suspend yield" [getOf "value" result]), .const "%how" (other "resumption" []),
      -- 27.6.3.7: a return of what fails is a throw.
      .ite (isHow 2)
        [.const "%settled" (other "suspend await" [name "%sent"]), .const "%as" (other "resumption" []),
          set "%way" (.cond (.opr (.bin .seq) [name "%as", number 1]) (name "%as") (name "%how")), set "%received" (name "%settled")]
        [set "%way" (name "%how"), set "%received" (name "%sent")]]
    else [.const "%sent" (other "suspend delegate" [result]), .const "%how" (other "resumption" []), set "%way" (name "%how"), set "%received" (name "%sent")]
  let given := other "delegate to iterator" [name "%iterator", name "%way", name "%received"]
  [.const "%iterator" (other (if async then "async iterate" else "iterate") [e]), .let "%way" (some (number 0)), .let "%received" none, .let "%out" none,
    .while (.lit (.bool true)) ([
      .let "%result" (some given),
      .ite (.logic .and returned (.opr .nullish [result])) [.ret (some (name "%received"))] []] ++
      (if async then [set "%result" (other "check iterator result" [awaited result])] else []) ++ [
      -- What the inner iterator returned is not awaited, as what a `return` of an async generator's gives is.
      .ite (getOf "done" result) [.const "%last" (getOf "value" result),
        .ite returned [if async then .expr (returning (name "%last")) else .ret (some (name "%last"))] [], set "%out" (name "%last"), .brk none] []] ++ again)]

/-! ## What stops a function of a script

The definition runs it by itself (Coroutine.lean): a return comes as a throw of what no code of the program's has. -/

/-- 27.6.3.8 AsyncGeneratorYield; 27.6.3.7: what it is made to return with is awaited. -/
def asyncYield (e : Expr) : Expr :=
  let given := .ident "%given"
  .caught (other "yield" [e]) "%given" (.throw (.cond (other "is a return" [given])
    (other "return of" [other "await" [other "value of return" [given]]]) given))

/-- The iterator of `e`, and its `next`, handed to an operation -/
def through (gets does_ : String) (e : Expr) : Expr :=
  .scope [("%it", true), ("%next", true)] (inTurn [.init "%it" (other gets [e]), .init "%next" (getOf "next" (.ident "%it")),
    other does_ [.ident "%it", .ident "%next"]])

/-- 7.4.13 AsyncIteratorClose, of a completion that is no throw -/
def asyncClose (it : Expr) : Expr :=
  holding "%return" (other "method" [it, .lit (text "return")]) (.cond (.opr .isUndef [.ident "%return"]) undefined
    (other "check iterator result" [other "await" [.opr (.host .call) [.ident "%return", it]]]))

/-- 15.5.5, `yield*`: what is done with the iterator `it` until it is done -/
def delegated (async : Bool) : List Stmt :=
  let wait (e : Expr) : Expr := if async then other "await" [e] else e
  let name (x : String) : Expr := .ident x
  let how (is : String) : Expr := .opr (.bin .seq) [name "how", .lit (text is)]
  let set (x : String) (e : Expr) : Stmt := .expr (.assign x e)
  let method (k : String) : Stmt := .const "f" (other "method" [name "it", .lit (text k)])
  let call (f : String) : Stmt := set "r" (wait (.opr (.host .call) [name f, name "it", name "got"]))
  [.let "got" none, .let "how" (some (.lit (text "next"))),
   .while (.lit (.bool true)) [
    .let "r" none,
    .ite (how "next") [call "next"] [.ite (how "throw")
      [method "throw",
       .ite (.opr .isUndef [name "f"])
         [.expr (if async then asyncClose (name "it") else other "close" [name "it"]), .expr (.opr (.raise .type "The iterator does not provide a throw method") [])] [],
       call "f"]
      [method "return",
       .ite (.opr .isUndef [name "f"]) [.throw (other "return of" [wait (name "got")])] [],
       call "f"]],
    .expr (other "check iterator result" [name "r"]),
    .ite (getOf "done" (name "r"))
      [.ite (how "return") [.throw (other "return of" [getOf "value" (name "r")])] [], .ret (some (getOf "value" (name "r")))] [],
    .const "v" (if async then getOf "value" (name "r") else undefined),
    .tryCatch [set "got" (if async then asyncYield (name "v") else other "yield whole" [name "r"]), set "how" (.lit (text "next"))] (some "e")
      [.ite (other "is a return" [name "e"]) [set "how" (.lit (text "return")), set "got" (other "value of return" [name "e"])]
        [set "how" (.lit (text "throw")), set "got" (name "e")]]]]

/-- An expression that does nothing before a `yield*` in it: whether that is an async one, what it goes through, and the expression with its
value, `%out`, in its place -/
def delegates : Sx → Option (Bool × Sx × Sx)
  | .list [.word "delegated", e] => some (false, e, .list [.word "name", .text (Str.of "%out")])
  | .list [.word "async-delegated", e] => some (true, e, .list [.word "name", .text (Str.of "%out")])
  | .list [.word "binary", .word op, .list [.word "string", s], e] =>
    if ["&&", "||", "??"].contains op then none else
    (delegates e).map fun (async, e, v) => (async, e, .list [.word "binary", .word op, .list [.word "string", s], v])
  | _ => none

/-- The same of a statement, which is that expression, returns it or gives it to a name -/
def delegating : Sx → Option (Bool × Sx × Sx)
  | .list [.word "expr", .list [.word "binary", .word "=", .list [.word "name", x], e]] =>
    (delegates e).map fun (async, e, v) => (async, e, .list [.word "expr", .list [.word "binary", .word "=", .list [.word "name", x], v]])
  | .list [.word how, e] =>
    if how = "expr" || how = "return" then (delegates e).map fun (async, e, v) => (async, e, .list [.word how, v]) else none
  | .list [.word how, .text x, e] =>
    if ["let", "const", "var"].contains how then (delegates e).map fun (async, e, v) => (async, e, .list [.word how, .text x, v]) else none
  | _ => none

/-- Whether an expression, as it is written out, has a `?.` that ends it (13.3.9) -/
partial def isChain : Sx → Bool
  | .list (.word "maybe-member" :: _) | .list (.word "maybe-index" :: _) | .list (.word "maybe-call" :: _) | .list (.word "maybe-private" :: _)
  | .list (.word "maybe-private-kept" :: _) => true
  | .list [.word "member", o, _] | .list [.word "index", o, _] | .list [.word "call", o, _] | .list [.word "private", o, _]
  | .list [.word "private-kept", o, _, _] => isChain o
  | _ => false

/-- `call`, of the last link of a chain in parentheses on `%on`, what is before it. `object` sets `%live` if the chain comes to that. -/
def calledOnChain (object call : Expr) : Expr :=
  .scope [("%live", false), ("%on", true)] (inTurn [.init "%live" (.lit (.bool false)), .init "%on" object, call])

/-- What a list declares, for a scope around it, and the list with a value given to each where it was declared -/
def declaredAhead (body : List Stmt) : List Stmt × List Stmt :=
  (body.filterMap fun
    | .let x _ => some (Stmt.declare x false)
    | .const x _ => some (.declare x true)
    | .declare x constant => some (.declare x constant)
    | _ => none,
  body.filterMap fun
    | .let x e => some (Stmt.expr (.init x (e.getD undefined)))
    | .const x e => some (.expr (.init x e))
    | .declare .. => none
    | s => some s)

/-- 14.12.4 of a `switch` with functions declared in it, which are made (`functions`) before a case is looked for -/
def switching (e : Expr) (functions : List Stmt) (cases : List (Option Expr × List Stmt)) : List Stmt :=
  let ahead := cases.map fun (test, body) => (test, declaredAhead body)
  let (names, makes) := declaredAhead functions
  [.block [.const "%switched" e,
    .block (names ++ ahead.flatMap (fun (_, names, _) => names) ++ makes ++ [.switch (.ident "%switched") (ahead.map fun (test, _, runs) => (test, runs))])]]

/-- The texts of a tagged template, cooked and raw, each as `u` or `s` and its code units, in the name of the operation that gives its object -/
def templateName (which : Nat) (texts : List (Option Str)) : String :=
  s!"template {which}" ++ String.join (texts.map fun
    | none => " u"
    | some s => " s" ++ ".".intercalate (s.toList.map fun u => toString u.toNat))

def templateNamed (name : String) : Option (Nat × List (Option Str)) := do
  let "template" :: which :: texts := name.splitOn " " | none
  let texts ← texts.mapM fun t => match t.toList with
    | ['u'] => some none
    | 's' :: [] => some (some #[])
    | 's' :: rest => do
      let units ← ((String.ofList rest).splitOn ".").mapM (·.toNat?)
      return some (units.map (·.toUInt16)).toArray
    | _ => none
  return (← which.toNat?, texts)

/-! ## `using` (14.3.1, 9.5) -/

/-- 9.5.8 DisposeResources where something is awaited, of the resources in `%disposed`: `thrown` is whether `%error` was. -/
def disposesAsync (thrown : Bool) : List Stmt :=
  let name (x : String) : Expr := .ident x
  let set (x : String) (e : Expr) : Stmt := .expr (.assign x e)
  let bool (b : Bool) : Expr := .lit (.bool b)
  let isHow (how : String) : Expr := .opr (.bin .seq) [getOf "0" (name "%one"), .lit (text how)]
  let wait (e : Expr) : Stmt := .expr (other "await" [e])
  let one : Expr := other "dispose one" [name "%one"]
  let toWait : Expr := .logic .and (name "%needs") (.opr (.un .not) [name "%waited"])
  [.let "%failed" (some (bool thrown)), .let "%reason" (if thrown then some (name "%error") else none),
   .let "%needs" (some (bool false)), .let "%waited" (some (bool false)),
   .while (bool true) [
    .const "%one" (other "dispose take" [name "%disposed"]),
    .ite (.opr .isUndef [name "%one"]) [.brk none] [],
    .ite (.logic .and (isHow "sync") toWait) [wait undefined, set "%needs" (bool false)] [],
    .ite (isHow "none") [set "%needs" (bool true)] [
      .tryCatch [.ite (isHow "fallback")
          -- What it throws is a promise's that is rejected, and awaited as any other.
          [.tryCatch [.expr one] (some "%first") [set "%waited" (bool true), wait undefined, .throw (name "%first")],
            set "%waited" (bool true), wait undefined]
          [.const "%result" one, .ite (isHow "async") [set "%waited" (bool true), wait (name "%result")] []]]
        (some "%caught") [
          set "%reason" (.cond (name "%failed") (other "suppressing" [name "%caught", name "%reason"]) (name "%caught")),
          set "%failed" (bool true)]]],
   .ite toWait [wait undefined] [],
   .ite (name "%failed") [.throw (name "%reason")] []]

/-- `body`, which declares by `using`, and then what that says is disposed of, however it ends. `how` is `sync`, `async`, or `async-made` in a
compiled function, whose runtime does it all and gives a promise if there is something to await. -/
def disposing (how : String) (body : List Stmt) : List Stmt :=
  let scope := Expr.ident "%disposed"
  let closes (thrown : Bool) : List Stmt :=
    let given := scope :: if thrown then [.ident "%error"] else []
    let after := if thrown then " after a throw" else ""
    if how = "sync" then [.expr (other ("dispose" ++ after) given)]
    else if how = "async" then [.block (disposesAsync thrown)]
    else [.expr (holding "%disposal" (other ("dispose async" ++ after) given)
      (.cond (.opr .nullish [.ident "%disposal"]) undefined (awaited (.ident "%disposal"))))]
  -- What it declares is of the scope around all of it, as the functions declared there are.
  let (declares, runs) := declaredAhead body
  let left (b : Bool) : Expr := .lit (.bool b)
  declares ++ [.const "%disposed" (other "dispose open" []), .let "%undisposed" (some (left true)),
    .tryFinally [.tryCatch runs (some "%error") (.expr (.assign "%undisposed" (left false)) :: closes true ++ [.throw (.ident "%error")])]
      [.ite (.ident "%undisposed") (closes false) []]]

/-- The value of a name declared by `using`, which is one more to dispose of before the name has it -/
def resource (async : Bool) (e : Expr) : Expr :=
  holding "%resource" e (.seq (other (if async then "dispose add async" else "dispose add") [.ident "%disposed", .ident "%resource"]) (.ident "%resource"))

end Js.Read

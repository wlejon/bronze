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
      .ite (getOf "done" result) [.const "%last" (getOf "value" result), .ite returned [.ret (some (name "%last"))] [], set "%out" (name "%last"), .brk none] []] ++ again)]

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

end Js.Read

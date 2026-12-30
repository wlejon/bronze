/-
Source that bronze wrote out (src/check/js_export.cpp), in the terms of the
definition. What Syntax.lean has no form for is written here as the steps the
standard has it do: patterns (8.6.2, 13.15.5, 14.3.3), spread, `for`-`of` and
`for`-`in` (14.7.5), default parameters (10.2.11), `super` (13.3.7) and classes
(15.7.14). So this is a part of the definition, and test262 is run against both.

A name that starts with `%` is one no source can have.
-/
import Js.Eval
import Js.Forms
namespace Js.Read

abbrev R := Except String

def named (s : Str) : R String :=
  let x := s.shown
  if Str.of x = s then .ok x else .error "a name that is no text"

def binary? : String → Option BinOp
  | "+" => some .add | "-" => some .sub | "*" => some .mul | "/" => some .div | "%" => some .mod | "**" => some .exp
  | "&" => some .band | "|" => some .bor | "^" => some .bxor | "<<" => some .shl | ">>" => some .shr | ">>>" => some .ushr
  | "<" => some .lt | ">" => some .gt | "<=" => some .le | ">=" => some .ge
  | "==" => some .eq | "!=" => some .ne | "===" => some .seq | "!==" => some .sne
  | "in" => some .«in» | "instanceof" => some .instanceOf
  | _ => none

def compound? : String → Option BinOp
  | "+=" => some .add | "-=" => some .sub | "*=" => some .mul | "/=" => some .div | "%=" => some .mod | "**=" => some .exp
  | "&=" => some .band | "|=" => some .bor | "^=" => some .bxor | "<<=" => some .shl | ">>=" => some .shr | ">>>=" => some .ushr
  | _ => none

def logic? : String → Option LogicOp
  | "&&" => some .and | "||" => some .or | "??" => some .nullish
  | _ => none

def compoundLogic? : String → Option LogicOp
  | "&&=" => some .and | "||=" => some .or | "??=" => some .nullish
  | _ => none

def unary? : String → Option UnOp
  | "-" => some .neg | "+" => some .pos | "!" => some .not | "~" => some .bnot | "typeof" => some .typeOf | "void" => some .void
  | _ => none

def update? : String → Option (Bool × Bool)
  | "++pre" => some (true, true) | "--pre" => some (false, true) | "++post" => some (true, false) | "--post" => some (false, false)
  | _ => none

/-- The steps of an expression, one after the other: `next` is what the value of the next one is called. -/
structure Doing where
  steps : Array Step := #[]
  next : Nat := 0

abbrev B := StateT Doing R

def step (s : Step) : B Nat := modifyGet fun b => (b.next, ⟨b.steps.push s, b.next + 1⟩)
def only (c : Cond Nat) (want : Bool) (gives : Nat) : B Unit := modify fun b => { b with steps := b.steps.push (.only c want gives) }
def eval (e : Expr) : B Nat := step (.eval e)
def host (o : HostOp) (args : List Nat) : B Nat := step (.op (.host o) args)
def steps (b : B Nat) : R Expr := do
  let (gives, b) ← b {}
  return .steps b.steps.toList gives

/-- Goes on where `x op= y` does more than read `x`, whose value is that of step `old`. -/
def goesOn (k : LogicOp) (old : Nat) : B Unit := match k with
  | .and => only (.truthy old) true old
  | .or => only (.truthy old) false old
  | .nullish => only (.nullish old) true old

/-- 13.3.9: a nullish value before a `?.` ends the chain, which has the value of step `ended` then. -/
def ends (ended : Option Nat) (v : Nat) : B Unit := match ended with
  | some e => only (.nullish v) false e
  | none => throw "a `?.` that ends nothing"

/-- The name `this` is bound to in a compiled function, where arrows in it find it -/
def sloppyThis : String := "%this"
/-- Whether that is bound yet, in a constructor that `super()` binds it in -/
def isBound : String := "%this is bound"
/-- The object that `new` made for a constructor whose `super()` may run more than once, and whether a base has been given that -/
def allocated : String := "%allocated"
def isGiven : String := "%allocated is given"
/-- `this` where a `super()` is in an arrow: a variable, which has its value once `isBound` says so (9.1.1.3.4) -/
def flaggedThis : Expr := .cond (.ident isBound) (.ident sloppyThis) (.opr (.raise .reference (uninitializedMessage sloppyThis)) [])

/-- What has the `prototype` of the class `x`. That is neither writable nor configurable (15.7.14, step 16), so it is what it was at first,
and a compiled function reads it once. -/
def prototypeName (x : String) : String := "%prototype of " ++ x

/-- 10.2.1.2: what is no object is made one. -/
def bindsThis : R Expr := steps do
  let given ← eval (.ident "this")
  let is ← step (.op .isObject [given])
  only (.truthy is) false given
  host .thisOf [given]

/-- 6.1.7: what an array's elements are found by -/
def isIndex (s : Str) : Bool :=
  s.size > 0 && s.all (fun u => 48 ≤ u && u ≤ 57) && (s.size = 1 || s[0]? != some 48) &&
    s.size ≤ 10 && s.foldl (fun n u => n * 10 + (u.toNat - 48)) 0 < 2 ^ 32 - 1

/-- As many elements or properties as bronze makes at once -/
def mostAtOnce : Nat := 64

/-- An object made with its properties: the operation is one that no code of the program's can tell from making it empty and then giving it
each, once their values are there. -/
def objectOf (keys : List String) : String := keys.foldl (fun s k => s!"{s} {k.utf8ByteSize}:{k}") "object"

def isSpread : Sx → Bool
  | .list [.word "spread", _] => true
  | _ => false

/-- What a reference to a property is of, by the steps that gave it (13.3.2.1) -/
inductive Ref where
  | prop (o : Nat) (key : Str)
  | at_ (o key : Nat)
  | hidden (o name : Nat)              -- a private name's (6.2.12)
  | kept (o : Nat) (x how : String)    -- the same in a compiled function, of a `method`, or of an accessor with a `get`, a `set` or `both`
  | above (base this key : Nat)        -- `super.x`: found from `base`, and of `this` (13.3.7.3)

/-- What a pattern's names are: bindings that have no value yet, or whatever the name finds -/
inductive Into where
  | new | assigned
  deriving DecidableEq

/-- The names a pattern or a name binds (8.2.1) -/
partial def bound : Sx → R (List String)
  | .list [.word "name", .text x] => return [← named x]
  | .list (.word "object-pattern" :: es) | .list (.word "array-pattern" :: es) => return (← es.mapM bound).flatten
  | .list (.word "array-record" :: _ :: es) => return (← es.mapM bound).flatten
  | .list [.word "element", _, target, _] | .list [.word "element", target, _] | .list [.word "rest", target] => bound target
  | _ => return []

mutual
/-- `none` where that has no `?.` around it that could end it -/
partial def place (strict : Bool) (undef : Option Nat) : Sx → B (Option Ref)
  | .list [.word "member", o, .text key] => return some (.prop (← link strict undef o) key)
  | .list [.word "prototype-of", .text x] => return some (.prop (← eval (.ident (← named x))) (Str.of "prototype"))
  | .list [.word "index", o, k] => do
    let o ← link strict undef o
    return some (.at_ o (← eval (← expr strict k)))
  | .list [.word "maybe-member", o, .text key] => do
    let o ← link strict undef o
    ends undef o
    return some (.prop o key)
  | .list [.word "maybe-index", o, k] => do
    let o ← link strict undef o
    ends undef o
    return some (.at_ o (← eval (← expr strict k)))
  | .list [.word "private", o, .text x] => do
    let o ← link strict undef o
    return some (.hidden o (← eval (.ident (← named x))))
  | .list [.word "maybe-private", o, .text x] => do
    let o ← link strict undef o
    ends undef o
    return some (.hidden o (← eval (.ident (← named x))))
  | .list [.word "private-kept", o, .text x, .word how] => do
    let o ← link strict undef o
    return some (.kept o (← named x) how)
  | .list [.word "maybe-private-kept", o, .text x, .word how] => do
    let o ← link strict undef o
    ends undef o
    return some (.kept o (← named x) how)
  | .list [.word "super", .text home, key] => do
    let this ← eval (.ident "this")
    let key ← eval (← expr strict key)
    return some (.above (← host (.other "super base") [← eval (.ident (← named home))]) this key)
  | .list [.word "super-of", self, .text home, key] => do
    let this ← eval (← expr strict self)
    let key ← eval (← expr strict key)
    return some (.above (← host (.other "super base") [← eval (.ident (← named home))]) this key)
  | _ => return none

partial def readAt : Ref → B Nat
  | .prop o key => host (.get key) [o]
  | .at_ o key => host .getAt [o, key]
  | .hidden o name => host (.other "private get") [o, name]
  -- An accessor is two private names there, whose values are its functions: an object has both, whichever the class has (6.2.10).
  | .kept o x how => do
    let f ← host (.other "private get") [o, ← eval (.ident x)]
    match how with
    | "method" => return f
    | "set" => step (.op (.raise .type s!"'{x}' was defined without a getter") [])
    | _ => host .call [f, o]
  | .above base this key => host (.other "super get") [base, this, key]

partial def writeAt (strict : Bool) (v : Nat) : Ref → B Nat
  | .prop o key => host (.set key strict) [o, v]
  | .at_ o key => host (.setAt strict) [o, key, v]
  | .hidden o name => do
    let _ ← host (.other "private set") [o, name, v]
    return v
  | .kept o x how => do
    let f ← host (.other "private get") [o, ← eval (.ident (if how = "method" then x else x ++ "\x01set"))]
    match how with
    | "method" => step (.op (.raise .type s!"Cannot write to private method {x}") [])
    | "get" => step (.op (.raise .type s!"'{x}' was defined without a setter") [])
    | _ =>
      let _ ← host .call [f, o, v]
      return v
  | .above base this key => do
    let _ ← host (.other (if strict then "super set strict" else "super set")) [base, this, key, v]
    return v

/-- Of a place that is used twice, whose key is made a property key once (13.15.2, 13.4) -/
partial def keyed : Ref → B Ref
  | .at_ o key => return .at_ o (← step (.op .toKey [o, key]))
  | .above base this key => return .above base this (← step (.op .toKey [key]))
  | p => return p

/-- What is called, and what it is called on (13.3.6.1) -/
partial def called (strict : Bool) (undef : Option Nat) (f : Sx) : B (Nat × Nat) := do
  if let some p ← place strict undef f then
    let f ← readAt p
    return (f, match p with
      | .prop o _ | .at_ o _ | .hidden o _ | .kept o _ _ => o
      | .above _ this _ => this)
  -- `(a?.b)?.()` is called on `a` too: what is called and that are handed out of the chain in an array nothing else sees.
  if let .list [.word "parenthesized", g] := f then
    if !isChain g then return ← called strict none g
    let both ← eval (← onChain strict (fun f on_ => return plain "array" [f, on_]) g)
    return (← host (.get (Str.of "0")) [both], ← host (.get (Str.of "1")) [both])
  let f ← link strict undef f
  return (f, ← eval (.lit .undef))

/-- What a chain in parentheses gives where it is called, and what it is called on, in `use` -/
partial def onChain (strict : Bool) (use : Expr → Expr → R Expr) : Sx → R Expr
  | f@(.list (.word "call" :: _)) | f@(.list (.word "maybe-call" :: _)) => do use (← expr strict f) undefined
  | .list (.word how :: o :: rest) => do
    let object ← steps do
      let undef ← eval undefined
      let o ← link strict (some undef) o
      if how.startsWith "maybe-" then ends undef o
      let _ ← eval (.assign "%live" (.lit (.bool true)))
      return o
    let last := if how.startsWith "maybe-" then (how.drop 6).toString else how
    let reads ← expr strict (.list (.word last :: .list [.word "name", .text (Str.of "%on")] :: rest))
    return calledOnChain object (← use (.cond (.ident "%live") reads undefined) (.ident "%on"))
  | _ => .error "a call of a chain of another kind"

/-- 13.3.8.1 of arguments with a spread among them, as an array no code of the program's sees -/
partial def argumentArray (strict : Bool) (args : List Sx) : B Nat := do
  let all ← host (.plain "array") []
  for x in args do
    let _ ← match x with
      | .list [.word "spread", x] => do host (.other "append each") [all, ← eval (← expr strict x)]
      | .word "none" => do host (.set (Str.of "length") true) [all, ← step (.op (.step true) [← host (.get (Str.of "length")) [all]])]
      | x => do host (.other "append") [all, ← eval (← expr strict x)]
  return all

partial def callWith (strict : Bool) (f on_ : Nat) (args : List Sx) : B Nat := do
  if args.any isSpread then host (.other "call with each") [f, on_, ← argumentArray strict args]
  else host .call (f :: on_ :: (← args.mapM fun a => do eval (← expr strict a)))

/-- A link of a chain; `undef` is the step whose value it has where a `?.` ends it. -/
partial def link (strict : Bool) (undef : Option Nat) (e : Sx) : B Nat := do
  if undef.isNone || !isChain e then return ← eval (← expr strict e)
  match e with
  | .list [.word "call", f, .list given] =>
    let (f, on_) ← called strict undef f
    callWith strict f on_ given
  | .list [.word "maybe-call", f, .list given] =>
    let (f, on_) ← called strict undef f
    ends undef f
    callWith strict f on_ given
  | e => match ← place strict undef e with
    | some p => readAt p
    | none => eval (← expr strict e)

partial def expr (strict : Bool) : Sx → R Expr
  | .num n => .ok (.lit (.num n))
  | .word "true" => .ok (.lit (.bool true))
  | .word "false" => .ok (.lit (.bool false))
  | .word "null" => .ok (.lit .null)
  | .word "undefined" => .ok (.lit .undef)
  | .list [.word "string", .text s] => .ok (.lit (.str s))
  | .list [.word "bigint", .text s] => match stringToBigInt s with
    | some i => .ok (.lit (.big i))
    | none => .error "a BigInt that is none"
  | .list [.word "name", .text x] => return .ident (← named x)
  | .list (.word "template" :: parts) => do
    let pieces ← parts.filterMapM fun
      | .list [.word "string", .text s] => return if s.isEmpty then none else some (.lit (.str s))
      | e => return some (.opr .toStr [← expr strict e])
    return joined pieces
  | .list [.word "unary", .word "typeof", .list [.word "name", .text x]] => return .typeofName (← named x)
  -- Of a name that some scope binds: a binding without a value is no `undefined` then (13.5.3.1).
  | .list [.word "typeof-bound", .text x] => return .opr (.un .typeOf) [.ident (← named x)]
  | .list [.word "unary", .word "delete", a] => match a with
    | .list [.word "name", _] => .error "`delete` of a name"
    | a => steps do
      -- 13.5.1.2; a `?.` that ends it gives true.
      let ended ← if isChain a then some <$> eval (.lit (.bool true)) else pure none
      let how := if strict then "delete strict" else "delete"
      -- A Number written as the key is its text.
      let a := match a with
        | .list [.word how, o, .num n] => .list [.word how, o, .list [.word "string", .text (Str.of n.toText)]]
        | a => a
      match ← place strict ended a with
      | some (.prop o key) => host (.other how) [o, ← eval (.lit (.str key))]
      | some (.at_ o key) => host (.other how) [o, key]
      | some (.above ..) => step (.op (.raise .reference "Unsupported reference to 'super'") [])
      | some (.hidden ..) | some (.kept ..) => throw "`delete` of a private name"
      | none =>
        let _ ← eval (← expr strict a)
        eval (.lit (.bool true))
  | .list [.word "unary", .word op, a] => match unary? op, update? op with
    | some op, _ => return .opr (.un op) [← expr strict a]
    | _, some (up, isPrefix) => match a with
      | .list [.word "name", .text x] => return .update up isPrefix (← named x)
      | a => steps do
        let some p ← place strict none a | throw s!"`{op}` of this"
        let p ← keyed p
        let old ← step (.op .toNumeric [← readAt p])
        let now ← step (.op (.step up) [old])
        let _ ← writeAt strict now p
        return if isPrefix then now else old
    | _, _ => .error s!"`{op}`"
  -- `=` to a name that nothing binds, in a class: that is strict code (11.2.2) where the function around it is not.
  | .list [.word "strict-global", .text x, e] => steps do
    let v ← eval (← expr strict e)
    let _ ← step (.op (.host (.setGlobal (← named x) true)) [v])
    return v
  | .list [.word "binary", .word op, a, b] => do
    if op = "," then return .seq (← expr strict a) (← expr strict b)
    if let some op := binary? op then return .opr (.bin op) [← expr strict a, ← expr strict b]
    if let some k := logic? op then return .logic k (← expr strict a) (← expr strict b)
    match a with
    | .list [.word "name", .text x] =>
      let x ← named x
      if op = "=" then return .assign x (← expr strict b)
      if let some op := compound? op then return .assignOp op x (← expr strict b)
      if let some k := compoundLogic? op then return .assignLogic k x (← expr strict b)
      .error s!"`{op}`"
    | a => steps do
      let some p ← place strict none a | throw s!"`{op}` of this"
      if op = "=" then return ← writeAt strict (← eval (← expr strict b)) p
      let p ← keyed p
      let old ← readAt p
      if let some op := compound? op then
        return ← writeAt strict (← step (.op (.bin op) [old, ← eval (← expr strict b)])) p
      if let some k := compoundLogic? op then
        goesOn k old
        return ← writeAt strict (← eval (← expr strict b)) p
      throw s!"`{op}`"
  | .list [.word "cond", c, a, b] => return .cond (← expr strict c) (← expr strict a) (← expr strict b)
  -- What parentheses are around is no link of a chain that goes on after them, but `a` is what `(a?.b)()` is called on.
  | .list [.word "parenthesized", e] => expr strict e
  | .list [.word "dead", .text x, e] => return .scope [(← named x, false)] (← expr strict e)
  | .list [.word "call", .list [.word "parenthesized", f], .list args] =>
    if !isChain f then expr strict (.list [.word "call", f, .list args]) else
    onChain strict (fun f on_ => steps do callWith strict (← eval f) (← eval on_) args) f
  | .list [.word "array", .list items] => return plain "array" (← items.mapM (expr strict))
  | .list [.word "array-each", .list items] => steps (argumentArray strict items)
  | .list [.word "array-of", .nat n, .list items] => steps do
    let made ← host (.other "array of length") [← eval (.lit (.num (Num.ofNat n)))]
    for (x, i) in items.zipIdx do
      if let .word "none" := x then continue
      let _ ← host (.other "define") [made, ← eval (.lit (text (toString i))), ← eval (← expr strict x)]
    return made
  | .list [.word "object", .list items] => do
    let plain ← items.mapM fun
      | .list [.word "is", .text key, v] | .list [.word "method", .list [.word "string", .text key], v] => return some (key, v)
      | _ => .ok none
    if plain.all Option.isSome then
      let plain := plain.filterMap id
      let keys := plain.map (·.1)
      if plain.length ≤ mostAtOnce && keys.eraseDups.length = keys.length && keys.all (fun k => !isIndex k && k ≠ Str.of "__proto__") then
        return .opr (.host (.plain (objectOf (← keys.mapM named)))) (← plain.mapM fun p => expr strict p.2)
      return ← steps do
        let vs ← plain.mapM fun p => do eval (← expr strict p.2)
        let made ← host (.plain "object") []
        for (k, v) in keys.zip vs do
          let _ ← host (.other "define") [made, ← eval (.lit (.str k)), v]
        return made
    steps do
      let made ← host (.plain "object") []
      properties strict made items
      return made
  -- One whose methods have `super`: they find the object by a binding of its own.
  | .list [.word "object-home", .text home, .list items] => do
    let home ← named home
    let given ← steps do
      let made ← eval (.ident home)
      properties strict made items
      return made
    return holding home (plain "object" []) given
  | .list [.word "function", .nat i] => .ok (.func i)
  | .list [.word "regexp", .text p, .text f] => return .opr (.host (.other "regular expression")) [.lit (.str p), .lit (.str f)]
  | .list [.word "member", o, .text key] => do
    if isChain o then return ← chain (.list [.word "member", o, .text key])
    return .opr (.host (.get key)) [← expr strict o]
  | .list [.word "index", o, k] => do
    if isChain o then return ← chain (.list [.word "index", o, k])
    return .opr (.host .getAt) [← expr strict o, ← expr strict k]
  | .list [.word "private", o, x] => do
    if isChain o then return ← chain (.list [.word "private", o, x])
    readPlace (.list [.word "private", o, x])
  | .list [.word "private-kept", o, x, how] => do
    if isChain o then return ← chain (.list [.word "private-kept", o, x, how])
    readPlace (.list [.word "private-kept", o, x, how])
  | .list [.word "super", home, key] => readPlace (.list [.word "super", home, key])
  | .list [.word "super-of", self, home, key] => readPlace (.list [.word "super-of", self, home, key])
  | .list [.word "private-in", .text x, o] => return other "private in" [.ident (← named x), ← expr strict o]
  | .list [.word "call", f, .list args] => do
    if isChain f then return ← chain (.list [.word "call", f, .list args])
    match f with
    | .list (.word "member" :: _) | .list (.word "index" :: _) | .list (.word "private" :: _) | .list (.word "super" :: _)
    | .list (.word "private-kept" :: _) | .list (.word "super-of" :: _) => steps do
      let (f, on_) ← called strict none f
      callWith strict f on_ args
    | f =>
      if args.any isSpread then return ← steps do
        let (f, on_) ← called strict none f
        callWith strict f on_ args
      return .opr (.host .call) ((← expr strict f) :: .lit .undef :: (← args.mapM (expr strict)))
  | .list [.word "new", f, .list args] => do
    if args.any isSpread then return ← steps do
      let f ← eval (← expr strict f)
      host (.other "new with each") [f, ← argumentArray strict args]
    return .opr (.host .new) ((← expr strict f) :: (← args.mapM (expr strict)))
  -- 13.3.11
  | .list [.word "tagged", f, .list [.word "function", .nat which], .list cooked, .list raw, .list args] => steps do
    let (f, on_) ← called strict none f
    let texts ← (cooked ++ raw).mapM fun s => do eval (← expr strict s)
    let t ← host (.other s!"template {which}") texts
    host .call (f :: on_ :: t :: (← args.mapM fun a => do eval (← expr strict a)))
  -- Of a compiled function: the object is made before the tag is looked at, which nothing can tell, and `which` is the place of it.
  | .list [.word "tagged-made", f, .nat which, .list cooked, .list raw, .list args] => steps do
    let texts ← (cooked ++ raw).mapM fun
      | .list [.word "string", .text s] => pure (some s)
      | .word "undefined" => pure none
      | _ => throw "a template's text that is none"
    let t ← host (.other (templateName which texts)) []
    let (f, on_) ← called strict none f
    host .call (f :: on_ :: t :: (← args.mapM fun a => do eval (← expr strict a)))
  | .list [.word "print-each", .list args] => return .opr (.un .void) [other "print each" [← steps (argumentArray strict args)]]
  | .list [.word "printerr-each", .list args] => return .opr (.un .void) [other "print error each" [← steps (argumentArray strict args)]]
  -- A function that uses the name it has in itself (15.2.5)
  | .list [.word "function", .nat i, .text x] => return holding (← named x) (.func i) (.ident (← named x))
  | .list [.word "print", .list args] => return .opr (.un .void) [.opr (.host (.other "print")) (← args.mapM (expr strict))]
  | .list [.word "printerr", .list args] => return .opr (.un .void) [.opr (.host (.other "print error")) (← args.mapM (expr strict))]
  | e@(.list (.word "maybe-member" :: _)) | e@(.list (.word "maybe-index" :: _)) | e@(.list (.word "maybe-call" :: _))
  | e@(.list (.word "maybe-private" :: _)) | e@(.list (.word "maybe-private-kept" :: _)) => chain e
  -- 13.15.5.2
  | .list [.word "assign-pattern", p, e] => return holding "%from" (← expr strict e) (.seq (← pattern strict .assigned 0 "%from" p) (.ident "%from"))
  -- 13.3.7.1: SuperCall
  | .list [.word "super-call", .text home, .list args] => do
    let home ← named home
    superCall home (← steps do
      let f ← host (.other "super constructor") [← eval (.ident home)]
      let args ← argumentArray strict args
      host (.other "construct") [f, args, ← eval (.ident "new.target")])
  -- What a constructor that is not written does (15.7.14, 14.a)
  | .list [.word "super-all", .text home] => do
    let home ← named home
    superCall home (← steps do
      let f ← host (.other "super constructor") [← eval (.ident home)]
      host (.other "construct") [f, ← eval (.ident "%args"), ← eval (.ident "new.target")])
  | .list [.word "class", name, base, .text suffix, ctor, its, ofClass, .list elements] => classOf name base suffix ctor its ofClass elements
  -- 7.3.33 DefineField, 7.3.28 PrivateMethodOrAccessorAdd, 7.3.27 PrivateFieldAdd: on what the function they are in is called on
  | .list [.word "define-field", key, .word how, v] => steps do
    let this ← eval (.ident "this")
    let key ← eval (← expr strict key)
    let v ← eval (← expr strict v)
    if how = "named" then let _ ← host (.plain "name") [v, key, ← eval (.lit (text ""))]
    host (.other "define") [this, key, v]
  | .list [.word "add-private", .text x, v] => return other "private add" [.ident "this", .ident (← named x), ← expr strict v]
  | .list [.word "add-private-method", .text x, f] => return other "private add method" [.ident "this", .ident (← named x), ← expr strict f]
  | .list [.word "add-private-accessor", .text x, g, s] =>
    return other "private add accessor" [.ident "this", .ident (← named x), ← expr strict g, ← expr strict s]
  -- Of compiled functions, whose constructors do themselves what a class gives an object
  | .list [.word "new-target"] => return other "new target" []
  | .list [.word "own-keys", of, e] => steps do
    let of ← eval (← expr strict of)
    host (.other "own keys to visit") [← eval (← expr strict e), of]
  | .list [.word "define-on", key, v] => return other "define" [.ident sloppyThis, ← expr strict key, ← expr strict v]
  | .list [.word "define-on-named", key, v] => steps do
    let this ← eval (.ident sloppyThis)
    let key ← eval (← expr strict key)
    let v ← eval (← expr strict v)
    let _ ← host (.plain "name") [v, key, ← eval (.lit (text ""))]
    host (.other "define") [this, key, v]
  | .list [.word "private-on", .text x, v] => return other "private add" [.ident sloppyThis, .ident (← named x), ← expr strict v]
  | .list [.word "super-made", .text home, .list args, .list its] => do
    let home := Expr.ident (← named home)
    let made ← steps do
      let base ← host (.plain "super constructor") [← eval home]
      if args.any isSpread then host (.other "super call with each") [base, ← argumentArray strict args]
      else host (.other "super call") (base :: (← args.mapM fun a => do eval (← expr strict a)))
    return bindsMade (.ident isBound) sloppyThis made (.assign isBound (.lit (.bool true)) :: (← its.mapM (expr strict)))
  -- The same where it may run after another, which may have thrown, or in an arrow. Compiled code gives the first base the object there is; any
  -- other makes a new one.
  | .list [.word "this-flagged"] => return flaggedThis
  | .list [.word "super-asked", .word how, .text home, .list args, .list its] => do
    let base := plain "super constructor" [.ident (← named home)]
    let args ← steps (argumentArray strict args)
    let made := holding "%super base" base <| holding "%super args" args <| .cond (.ident isGiven)
      (other "construct" [.ident "%super base", .ident "%super args", .ident "new.target"])
      (.seq (.assign isGiven (.lit (.bool true)))
        (other "super call of" [.ident "%super base", .ident allocated, .ident "%super args", .ident "new.target"]))
    let its := .assign isBound (.lit (.bool true)) :: (← its.mapM (expr strict))
    if how = "bound" then return bindsMade (.ident isBound) sloppyThis made its
    return holding "%made" made <| inTurn <|
      [.cond (.ident isBound) (.opr (.raise .reference "Super constructor may only be called once") []) undefined,
        .assign sloppyThis (.ident "%made")] ++ its ++ [.ident "%made"]
  | .list [.word "class-made", name, base, .text suffix, ctor, .list tables, .list elements, .list its] =>
    classMade none name base suffix ctor tables elements its
  | .list [.word "prototype-of", .text x] => return .seq (.ident (← named x)) (.ident (prototypeName (← named x)))
  | .list [.word "await", e] => return other "await" [← expr strict e]
  | .list [.word "yield", e] => return other "yield" [← expr strict e]
  | .list [.word "async-yield", e] => return asyncYield (other "await" [← expr strict e])      -- 27.5.3.7, 27.6.3.8
  -- In a compiled function that may be given how many arguments there are instead of a list of them: then what its parameters came with, which
  -- `%came` has in turn, is that many of them.
  | .list [.word "arguments-length"] => return .cond isCount (.ident "arguments") (getOf "length" (.ident "arguments"))
  | .list [.word "arguments-list"] => return .cond isCount (.opr (.host (.other "%list of arguments")) []) (.ident "arguments")
  | .list [.word "awaited", e] => return awaited (← expr strict e)
  | .list [.word "yielded", e] => return yielded false (← expr strict e)
  | .list [.word "async-yielded", e] => return yielded true (← expr strict e)
  | .list [.word "delegated", _] | .list [.word "async-delegated", _] => .error "a `yield*` inside another expression"
  -- 20.1.2.3, 20.1.2.4 and 6.2.6.5, where each descriptor is a literal: the values first, and then each property.
  | .list (.word "define-own" :: o :: all) => steps do
    let o ← eval (← expr strict o)
    let all ← all.mapM fun
      | .list [.text key, .text how, v] => return (key, how, ← eval (← expr strict v))
      | _ => throw "a property that is defined, of another kind"
    for (key, how, v) in all do
      let _ ← host (.other (← named how)) [o, ← eval (.lit (.str key)), v]
    return o
  | .list [.word "yield-each", e] => return through "iterator" "yield each" (← expr strict e)
  | .list [.word "async-yield-each", e] => return through "async iterator" "async yield each" (← expr strict e)
  | .list [.word "call-on", f, on_] => return .opr (.host .call) [← expr strict f, ← expr strict on_]
  | .list (.word k :: _) => .error s!"an expression `{k}`"
  | _ => .error "an expression of another kind"
where
  chain (e : Sx) : R Expr := steps do
    let undef ← eval (.lit .undef)
    link strict (some undef) e
  readPlace (e : Sx) : R Expr := steps do
    let some p ← place strict none e | throw "a place that is none"
    readAt p
  /-- 13.3.7.1 from step 7 on: `this` is bound, which may be done once, and the object gets the elements of the class. -/
  superCall (home : String) (made : Expr) : R Expr :=
    return bindsMade (.caught (.seq (.ident "this") (.lit (.bool true))) "%error" (.lit (.bool false))) "this" made
      [other "initialize elements" [.ident "%made", .ident home]]
  bindsMade (isBound : Expr) (this : String) (made : Expr) (its : List Expr) : Expr := holding "%made" made <| inTurn <| [
      .cond isBound (.opr (.raise .reference "Super constructor may only be called once") []) undefined,
      .init this (.ident "%made")] ++ its ++ [.ident "%made"]

/-- 13.2.5.5 PropertyDefinitionEvaluation of each -/
partial def properties (strict : Bool) (made : Nat) (items : List Sx) : B Unit := do
  for x in items do
    let _ ← match x with
      | .list [.word "is", .text key, v] => do host (.other "define") [made, ← eval (.lit (.str key)), ← eval (← expr strict v)]
      | .list [.word "computed", k, v] => do
        let k ← step (.op .toKey [← eval (← expr strict k)])
        host (.other "define") [made, k, ← eval (← expr strict v)]
      | .list [.word how, .list [.word "string", .text key], f] => do      -- 15.4.5
        host (.other (defines how)) [made, ← eval (.lit (.str key)), ← eval (← expr strict f)]
      | .list [.word how, .word "computed", k, f] => computed strict (defines how) how made k f
      | .list [.word "spread", v] => do host (.other "copy properties") [made, ← eval (← expr strict v)]
      | .list [.word "proto", v] => do host (.other "set prototype") [made, ← eval (← expr strict v)]
      | _ => throw "a property of another kind"
where
  defines (how : String) : String := if how = "get" then "getter" else if how = "set" then "setter" else "define"

/-- A function that has its name from a key there is only now -/
partial def computed (strict : Bool) (defines how : String) (on_ : Nat) (k f : Sx) : B Nat := do
  let k ← step (.op .toKey [← eval (← expr strict k)])
  let f ← eval (← expr strict f)
  let _ ← host (.plain "name") [f, k, ← eval (.lit (text (if how = "method" then "" else how)))]
  host (.other defines) [on_, k, f]

/-- 15.7.14 steps 6 to 14: what is extended is looked at before there is a constructor. -/
partial def madeOf (base ctor : Sx) : R Expr := do
  let ctor ← expr true ctor
  match base with
  | .word "none" => return plain "class" [ctor]
  | _ => return holding "%parent" (other "what a class extends" [.ident "%base"]) (plain "class extending" [ctor, .ident "%base", .ident "%parent"])

/-- 15.7.14 ClassDefinitionEvaluation -/
partial def classOf (name base : Sx) (suffix : Str) (ctor its ofClass : Sx) (elements : List Sx) : R Expr := do
  let suffix ← named suffix
  let ctorName := "%class.ctor" ++ suffix
  let protoName := "%class.proto" ++ suffix
  let hidden ← elements.filterMapM fun
    | .list [.word "private-name", .text x] | .list [.word "field-key", .text x, _] => return some (← named x)
    | .list [.word "private", _, .word how, .text x, _] => return some s!"%{how}{← named x}"
    | _ => return none
  let home (where_ : String) : Expr := .ident (if where_ = "static" then ctorName else protoName)
  let defined ← elements.filterMapM fun
    | .list [.word "private-name", _] => return none
    | .list [.word "field-key", .text x, k] => return some (.init (← named x) (.opr .toKey [← expr true k]))
    | .list [.word "private", _, .word how, .text x, f] => return some (.init s!"%{how}{← named x}" (← expr true f))
    | .list [.word how, .word where_, .list [.word "string", .text key], f] =>
      return some (plain s!"class {how}" [home where_, .lit (.str key), ← expr true f])
    | .list [.word how, .word where_, .word "computed", k, f] => return some (← steps do computed true s!"class {how}" how (← eval (home where_)) k f)
    | _ => .error "an element of a class of another kind"
  let names ← elements.filterMapM fun
    | .list [.word "private-name", .text x] => return some (.init (← named x) (plain "private name" [.lit (.str x)]))
    | _ => return none
  let name ← match name with
    | .text x => some <$> named x
    | _ => .ok none
  let made ← madeOf base ctor
  let init : List Expr := match name with
    | some x => [.init x (.ident ctorName)]
    | none => []
  let fields ← match its with
    | .word "none" => pure []
    | f => pure [other "elements of" [.ident ctorName, ← expr true f]]
  let statics ← match ofClass with
    | .word "none" => pure []
    | f => pure [.opr (.host .call) [← expr true f, .ident ctorName]]
  let inner : Expr := .scope ((ctorName :: protoName :: hidden).map (·, true)) <| inTurn <|
    names ++ [.init ctorName made, .init protoName (plain "prototype of the class" [.ident ctorName])] ++ defined ++ init ++ fields ++ statics ++ [.ident ctorName]
  let whole ← match base with
    | .word "none" => pure inner
    | b => pure (holding "%base" (← expr true b) inner)
  return match name with
    | some x => .scope [(x, true)] whole
    | none => whole

/-- The same in a compiled function: the constructor does itself what an object gets of the class, and what the class gets is done here. The
names of its bindings are those that bronze's own comparison has for them. `held` is a variable that gets its `prototype`. -/
partial def classMade (held : Option String) (name base : Sx) (suffix : Str) (ctor : Sx) (tables elements its : List Sx) : R Expr := do
  let suffix ← named suffix
  let ctorName := "%class.ctor" ++ suffix
  let protoName := "%class.proto" ++ suffix
  let tables ← tables.mapM fun
    | .text x => named x
    | _ => .error "a private name of another kind"
  let home (where_ : String) : Expr := .ident (if where_ = "static" then ctorName else protoName)
  let mut hidden := tables
  let mut defined : List Expr := []
  for e in elements do
    match e with
    | .list [.word "key", .text x, k] =>
      hidden := (← named x) :: hidden
      defined := .init (← named x) (.opr .toKey [← expr true k]) :: defined
    | .list [.word "function-of", .text x, f] =>
      hidden := (← named x) :: hidden
      defined := .init (← named x) (← expr true f) :: defined
    | .list [.word how, .word where_, .list [.word "string", .text key], f] =>
      defined := plain s!"class {how}" [home where_, .lit (.str key), ← expr true f] :: defined
    | .list [.word how, .word where_, .list [.word "computed", k], f] =>
      defined := other s!"class {how}" [home where_, .opr .toKey [← expr true k], ← expr true f] :: defined
    | _ => throw "an element of a class of another kind"
  let (scope, init) ← match name with
    | .text x => pure ([(← named x, true)], [.init (← named x) (.ident ctorName)])
    | _ => pure ([], [])
  let made ← madeOf base ctor
  let its ← its.mapM (expr true)
  let statics := if its.isEmpty then [] else [Expr.scope [(sloppyThis, true)] (inTurn (.init sloppyThis (.ident ctorName) :: its))]
  let inner : Expr := .scope ((ctorName :: protoName :: hidden).map (·, true)) <| inTurn <|
    tables.map (fun x => .init x (plain "private name" [])) ++
    [.init ctorName made, .init protoName (plain "prototype of the class" [.ident ctorName])] ++
    held.toList.map (.assign · (.ident protoName)) ++ defined.reverse ++ init ++ statics ++ [.ident ctorName]
  let whole ← match base with
    | .word "none" => pure inner
    | b => return .scope scope (holding "%base" (← expr true b) inner)
  return .scope scope whole

/-- 8.6.2 and 13.15.5.6: a value, or what fills in for undefined, to where it goes. `d` tells the names of patterns inside each other apart. -/
partial def goesTo (strict : Bool) (into : Into) (d : Nat) (target : Sx) (v : Expr) (filler : Sx) : R Expr := do
  let v ← match filler with
    | .word "none" => pure v
    | e => do
      let given := s!"%given{d}"
      pure (holding given v (.cond (.opr (.bin .seq) [.ident given, undefined]) (← expr strict e) (.ident given)))
  match target with
  | .list [.word "name", .text x] => do
    let x ← named x
    return if into = .new then .init x v else .assign x v
  | .list (.word "object-pattern" :: _) | .list (.word "array-pattern" :: _) | .list (.word "array-record" :: _) =>
    let of := s!"%of{d}"
    return holding of v (← pattern strict into (d + 1) of target)
  | target => steps do          -- What it is a property of comes before the value (13.15.5.5, 13.15.5.6).
    let some p ← place strict none target | throw "a pattern with a target of another kind"
    writeAt strict (← eval v) p

/-- 8.6.2 BindingInitialization and 13.15.5.2 DestructuringAssignmentEvaluation, of the value of `from_` -/
partial def pattern (strict : Bool) (into : Into) (d : Nat) (from_ : String) : Sx → R Expr
  | .list (.word "object-pattern" :: elements) => do
    let hasRest := elements.any fun
      | .list [.word "rest", _] => true
      | _ => false
    let taken := s!"%taken{d}"
    let take (k : Expr) : List Expr := if hasRest then [other "append" [.ident taken, k]] else []
    let all ← elements.mapM fun
      | .list [.word "element", .list [.word "string", .text key], target, filler] => do
        return inTurn (take (.lit (.str key)) ++ [← goesTo strict into d target (.opr (.host (.get key)) [.ident from_]) filler])
      | .list [.word "element", .list [.word "computed", k], target, filler] => do
        let key := s!"%key{d}"
        return holding key (.opr .toKey [← expr strict k]) (inTurn (take (.ident key) ++
          [← goesTo strict into d target (.opr (.host .getAt) [.ident from_, .ident key]) filler]))
      | .list [.word "rest", target] => goesTo strict into d target (other "rest of" [.ident from_, .ident taken]) (.word "none")
      | _ => .error "an element of a pattern of another kind"
    let all := inTurn (other "check for a pattern" [.ident from_] :: all)
    return if hasRest then holding taken (plain "array" []) all else all
  | .list (.word "array-pattern" :: elements) => do
    let it := s!"%iterator{d}"
    let next := s!"%next{d}"
    let done := s!"%done{d}"
    let r := s!"%result{d}"
    let v := s!"%value{d}"
    -- 7.4.8 IteratorStepValue: it is done where it throws, and then is not closed.
    let stepped : Expr := .cond (.ident done) undefined <| .seq (.assign done (.lit (.bool true))) <|
      holding r (other "iterator next" [.ident it, .ident next]) <| .cond (getOf "done" (.ident r)) undefined <|
        holding v (getOf "value" (.ident r)) (.seq (.assign done (.lit (.bool false))) (.ident v))
    let all ← elements.mapM fun
      | .word "none" => .ok stepped
      | .list [.word "element", target, filler] => goesTo strict into d target stepped filler
      | .list [.word "rest", target] => goesTo strict into d target
          (.cond (.ident done) (plain "array" []) (.seq (.assign done (.lit (.bool true))) (other "iterator rest" [.ident it, .ident next]))) (.word "none")
      | _ => .error "an element of a pattern of another kind"
    return .scope [(it, true), (next, true), (done, false)] <| inTurn [
      .init it (other "iterator" [.ident from_]), .init next (getOf "next" (.ident it)), .init done (.lit (.bool false)),
      .caught (inTurn (all ++ [undefined])) "%error"
        (.seq (.cond (.ident done) undefined (other "close after a throw" [.ident it, .ident "%error"])) (.throw (.ident "%error"))),
      .cond (.ident done) undefined (other "close" [.ident it])]
  -- The same in a compiled function. The iterator knows whether it is done: a step of one that is gives nothing, and closing it does nothing. A
  -- short pattern reads the elements of an array, that has them all and is gone through as arrays are, at once.
  | .list (.word "array-record" :: .word reads :: elements) => do
    let once := reads.startsWith "once"
    let closes := reads.endsWith "closing"
    let it := s!"%iterator{d}"
    let was := s!"%read{d}"
    let place (i : Nat) : String := s!"%read{d} {i}"
    let places := if once then (List.range elements.length) else []
    let unlessRead (e : Expr) : Expr := if once then .cond (.ident was) undefined e else e
    let readAll : Expr := inTurn (places.map (fun i => .init (place i) (.opr (.host (.get (Str.of (toString i)))) [.ident from_])) ++
      [.init it undefined, .init was (.lit (.bool true))])
    let begins : Expr := inTurn (.init it (other "iterate" [.ident from_]) :: places.map (fun i => .init (place i) undefined) ++
      [.init was (.lit (.bool false))])
    let start : Expr := if once then
        .cond (other "is a dense array to" [.ident from_, .lit (.num (Num.ofNat (elements.length - 1)))]) readAll
          (.cond (other "is a Float32Array as made" [.ident from_]) readAll begins)
      else begins
    let at_ (i : Nat) (e : Expr) : Expr := if once then .cond (.ident was) (.ident (place i)) e else e
    -- An iterator that throws is done, and is not closed (8.6.2, 7.4.8). Closing it does nothing, so that this says so only where nothing but
    -- its steps is likely to throw: compiled code has no close there, most often. `closing` is the pattern written with one.
    let isName : Sx → Bool
      | .list [.word "name", _] => true
      | _ => false
    let isPlain : Sx → Bool
      | .word "none" => true
      | .list [.word "element", target, filler] => isName target && (match filler with
        | .list _ => false
        | _ => true)
      | .list [.word "rest", target] => isName target
      | _ => false
    let onlySteps := !closes && elements.all isPlain
    let steps_ := s!"%stepping{d}"
    let set (b : Bool) : Expr := .assign steps_ (.lit (.bool b))
    let stepped (e : Expr) : Expr := if onlySteps then .steps [.eval (.seq (set true) e), .eval (set false)] 0 else e
    let quietly : Expr := other "close quietly" [.ident it]
    let all ← elements.zipIdx.mapM fun
      | (.word "none", i) => .ok (at_ i (stepped (other "iterator skip" [.ident it])))
      | (.list [.word "element", target, filler], i) =>
        goesTo strict into d target (at_ i (stepped (.seq (other "iterator step" [.ident it]) (other "iterator value" [.ident it])))) filler
      | (.list [.word "rest", target], _) => goesTo strict into d target (stepped (other "iterator rest" [.ident it])) (.word "none")
      | _ => .error "an element of a pattern of another kind"
    let drained := elements.any fun
      | .list [.word "rest", _] => true
      | _ => false
    return .scope ((steps_, false) :: (it :: was :: places.map place).map (·, true)) <| inTurn <|
      [other "check for a pattern" [.ident from_], start, .init steps_ (.lit (.bool false)),
      .caught (inTurn (all ++ [undefined])) "%error"
        (.seq (unlessRead (if onlySteps then .cond (.ident steps_) undefined quietly else quietly)) (.throw (.ident "%error")))] ++
      if drained then [] else [unlessRead (other "close the iterator" [.ident it])]
  | _ => .error "a pattern of another kind"

partial def optional (strict : Bool) : Sx → R (Option Expr)
  | .word "none" => .ok none
  | e => some <$> expr strict e
end

/-! ## Statements -/

def label : Sx → R (Option String)
  | .word "none" => .ok none
  | .text l => some <$> named l
  | _ => .error "a label that is none"

/-- Where a pass of a `for`-`of` ends. Only a loop with a label is gone on with from inside another one, so the label tells it from that one. -/
def nextPass (labels : List String) : String := "%next pass " ++ labels.headD ""

mutual
/-- The statements of a loop's body, whose `continue`s of that loop end the pass. `inside` is whether another loop is around them. -/
partial def endsPass (labels : List String) (inside : Bool) (body : List Stmt) : List Stmt := body.map (endPass labels inside)
partial def endPass (labels : List String) (inside : Bool) : Stmt → Stmt
  | .cont none => if inside then .cont none else .brk (some (nextPass labels))
  | .cont (some l) => if labels.contains l then .brk (some (nextPass labels)) else .cont (some l)
  | .block body => .block (endsPass labels inside body)
  | .ite c a b => .ite c (endsPass labels inside a) (endsPass labels inside b)
  | .while c body => .while c (endsPass labels true body)
  | .doWhile body c => .doWhile (endsPass labels true body) c
  | .for init c u body => .for init c u (endsPass labels true body)
  | .labeled l s => .labeled l (endPass labels inside s)
  | .tryCatch body x handler => .tryCatch (endsPass labels inside body) x (endsPass labels inside handler)
  | .tryFinally body final => .tryFinally (endsPass labels inside body) (endsPass labels inside final)
  | .switch e cases => .switch e (cases.map fun (t, body) => (t, endsPass labels inside body))
  | s => s
end

/-- What the head of a `for`-`of` or `for`-`in` binds in each pass: the declarations, and what gives them the value of `%value` -/
def head (strict : Bool) (kind : String) (target : Sx) : R (List Stmt × List Stmt × Expr) := do
  let names ← bound target
  let declares := kind = "let" || kind = "const"
  return (if kind = "var" then names.map (.var · none) else [], if declares then names.map (.declare · (kind = "const")) else [],
    ← goesTo strict (if declares then .new else .assigned) 0 target (.ident "%value") (.word "none"))

mutual
/-- A statement; `labels` are those right before it. A declaration with a pattern is more than one. -/
partial def stmt (strict : Bool) (labels : List String) : Sx → R (List Stmt)
  -- A `yield*` is a loop: a statement that is no more than one, or that gives its value to a name or returns it, is that and then the rest.
  | .list [.word "expr", .list [.word "delegated", e]] => return [.block (handsOn false (← expr strict e))]
  | .list [.word "expr", .list [.word "async-delegated", e]] => return [.block (handsOn true (← expr strict e))]
  | .list [.word "return", .list [.word "delegated", e]] => return [.block (handsOn false (← expr strict e) ++ [.ret (some (.ident "%out"))])]
  | .list [.word "return", .list [.word "async-delegated", e]] => return [.block (handsOn true (← expr strict e) ++ [.ret (some (.ident "%out"))])]
  | .list [.word "expr", .list [.word "binary", .word "=", .list [.word "name", .text x], .list [.word "delegated", e]]] =>
    return [.block (handsOn false (← expr strict e) ++ [.expr (.assign (← named x) (.ident "%out"))])]
  | .list [.word how, .text x, .list [.word "delegated", e]] => do
    let x ← named x
    let run := handsOn false (← expr strict e)
    match how with
    | "let" => return [.declare x false, .block (run ++ [.expr (.init x (.ident "%out"))])]
    | "const" => return [.declare x true, .block (run ++ [.expr (.init x (.ident "%out"))])]
    | "var" => return [.var x none, .block (run ++ [.expr (.assign x (.ident "%out"))])]
    | _ => .error "a statement of another kind"
  | .list [.word "expr", e] => return [.expr (← expr strict e)]
  -- A class whose name is bound to nothing else, in the function that declares it
  | .list [.word "let-class", .text x, .list [.word "class-made", name, base, .text suffix, ctor, .list tables, .list elements, .list its]] => do
    let x ← named x
    return [.let (prototypeName x) none, .let x (some (← classMade (some (prototypeName x)) name base suffix ctor tables elements its))]
  | .list [.word "let", .text x, e] => return [.let (← named x) (← optional strict e)]
  | .list [.word "var", .text x, e] => return [.var (← named x) (← optional strict e)]
  | .list [.word "const", .text x, e] => return [.const (← named x) (← expr strict e)]
  | .list [.word "let-pattern", p, e] => return (← bound p).map (.declare · false) ++ [.expr (← declared .new p e)]
  | .list [.word "const-pattern", p, e] => return (← bound p).map (.declare · true) ++ [.expr (← declared .new p e)]
  | .list [.word "var-pattern", p, e] => return (← bound p).map (.var · none) ++ [.expr (← declared .assigned p e)]
  | .list [.word "using", .word how, .text x, e] => return [.const (← named x) (resource (how = "async") (← expr strict e))]
  | .list [.word "block", body] => return [.block (← stmts strict body)]
  | .list [.word "if", c, a, b] => return [.ite (← expr strict c) (← stmts strict a) (← stmts strict b)]
  | .list [.word "while", c, body] => return [.while (← expr strict c) (← stmts strict body)]
  | .list [.word "do", body, c] => return [.doWhile (← stmts strict body) (← expr strict c)]
  | .list [.word "for", init, c, u, body] =>
    return [.for (← stmts strict init) (← optional strict c) (← optional strict u) (← stmts strict body)]
  -- 14.7.5.6, 14.7.5.7: the names of the head have no value yet where it says what the loop goes through.
  | .list [.word "for-of", .word kind, target, e, body] => do
    let async := kind.startsWith "await-"                        -- `for await`
    let (vars, declares, bind) ← head strict (if async then (kind.drop 6).toString else kind) target
    let around (e : Expr) : Expr := if declares.isEmpty then e else .scope (lexical declares) e
    let body := endsPass labels false (← stmts strict body)
    let it := Expr.ident "%iterator"
    let close := if async then asyncClose it else other "close" [it]
    let closeAfter := if async then .caught (asyncClose it) "%ignored" undefined else other "close after a throw" [it, .ident "%error"]
    let open_ (is : Bool) : Stmt := .expr (.assign "%open" (.lit (.bool is)))
    return vars ++ [.block [
      .const "%iterator" (other (if async then "async iterator" else "iterator") [around (← expr strict e)]),
      .const "%next" (getOf "next" it),
      .while (.lit (.bool true)) [
        .const "%result" (if async then other "check iterator result" [other "await" [.opr (.host .call) [.ident "%next", it]]]
          else other "iterator next" [it, .ident "%next"]),
        .ite (getOf "done" (.ident "%result")) [.brk none] [],
        .const "%value" (getOf "value" (.ident "%result")),
        .let "%open" (some (.lit (.bool true))),
        .tryFinally [
          .tryCatch (declares ++ [.expr bind, .labeled (nextPass labels) (.block body)]) (some "%error")
            [open_ false, .expr closeAfter, .throw (.ident "%error")],
          open_ false]
          [.ite (.ident "%open") [.expr close] []]]]]
  | .list [.word "for-in", .word kind, target, e, body] => do
    let (vars, declares, bind) ← head strict kind target
    let around (e : Expr) : Expr := if declares.isEmpty then e else .scope (lexical declares) e
    let body := endsPass labels false (← stmts strict body)
    return vars ++ [.block [
      .const "%keys" (other "enumerate" [around (← expr strict e)]),
      .while (.lit (.bool true)) [
        .const "%value" (other "next key" [.ident "%keys"]),
        .ite (.opr .isUndef [.ident "%value"]) [.brk none] [],
        .block (declares ++ [.expr bind, .labeled (nextPass labels) (.block body)])]]]
  -- `for await` in a compiled function. An iterator whose own step fails is not closed.
  | .list [.word "await-values", .word kind, target, e, body] => do
    let (vars, declares, bind) ← head strict kind target
    let around (e : Expr) : Expr := if declares.isEmpty then e else .scope (lexical declares) e
    let body := endsPass labels false (← stmts strict body)
    let it := Expr.ident "%iterator"
    let open_ (is : Bool) : Stmt := .expr (.assign "%open" (.lit (.bool is)))
    return vars ++ [.block [
      .const "%iterator" (other "async iterate" [around (← expr strict e)]),
      .while (.lit (.bool true)) [
        .const "%result" (other "check iterator result" [awaited (other "async iterator next" [it])]),
        .ite (getOf "done" (.ident "%result")) [.brk none] [],
        .const "%value" (getOf "value" (.ident "%result")),
        .let "%open" (some (.lit (.bool true))),
        .tryCatch [.tryFinally [
          .tryCatch (declares ++ [.expr bind, .labeled (nextPass labels) (.block body)]) (some "%error") [open_ false, .throw (.ident "%error")],
          open_ false]
          [.ite (.ident "%open") [.expr (closesAsync false it)] []]]
          (some "%error") [.expr (closesAsync true it), .throw (.ident "%error")]]]]
  -- The same in a compiled function: arrays, and typed arrays that are as they were made, are gone through by index, and the keys of an object
  -- are listed first, and each asked for again if anything was removed since.
  | .list [.word through, .word kind, target, e, body] => do
    let keys := through = "through-keys"
    if !keys && through ≠ "through-values" then .error s!"a statement `{through}`"
    let (vars, declares, bind) ← head strict kind target
    let around (e : Expr) : Expr := if declares.isEmpty then e else .scope (lexical declares) e
    let body := endsPass labels false (← stmts strict body)
    let name (x : String) : Expr := .ident x
    let set (x : String) (v : Expr) : Stmt := .expr (.assign x v)
    let bool (b : Bool) : Expr := .lit (.bool b)
    let begin_ (by_ view : Expr) (it : Expr) : List Stmt := [set "%iterator" it, set "%by index" by_, set "%view" view]
    let iterate := other "iterate" [name "%from"]
    let begins : List Stmt := if keys then
        [.const "%plain" (other "is a plain array" [name "%from"]),
         .ite (name "%plain") (begin_ (name "%plain") (bool false) undefined) (begin_ (name "%plain") (bool false) iterate)]
      else [.ite (other "is a plain array" [name "%from"]) (begin_ (bool true) (bool false) undefined)
        [.ite (other "is a typed array as made" [name "%from"]) (begin_ (bool true) (bool true) undefined) (begin_ (bool false) (bool false) iterate)]]
    let length := Expr.opr (.un .pos) [getOf "length" (name "%from")]
    let position := Expr.opr (.bin .ushr) [name "%index", .lit (.num (Num.ofNat 0))]
    let unlessIndexed (e : Expr) : Stmt := .ite (name "%by index") [] [.expr e]
    let out : Stmt := .brk (some "%through")
    -- A step past the end of a view that lost its buffer throws (23.1.5.1).
    let ends : List Stmt := if keys then [out] else [set "%ended" (bool true), out]
    let after : List Stmt := if keys then [] else
      [.ite (.logic .and (name "%ended") (name "%view"))
        [.ite (.opr (.bin .seq) [length, .lit (.num (Num.ofNat 0))]) [.expr (other "iterator step" [iterate])] []] []]
    let visits : List Stmt := if keys then
        [.ite (other "is without removals since" [name "%mark"]) []
          [.ite (other "still has" [name "%object", name "%value"]) [] [.brk (some "%pass")]]]
      else []
    let pass : List Stmt := [
      .let "%open" (some (bool false)),
      .tryCatch [.tryFinally [
        .tryCatch [
          .ite (.cond (name "%by index") (.steps [.eval length, .eval position, .op (.bin .lt) [1, 0]] 2) (other "iterator step" [name "%iterator"])) [] ends,
          .const "%value" (.cond (name "%by index") (.opr (.host .getAt) [name "%from", position]) (other "iterator value" [name "%iterator"])),
          .labeled "%pass" (.block (visits ++ [set "%open" (bool true), .block (declares ++ [.expr bind, .labeled (nextPass labels) (.block body)])]))]
          (some "%error") [set "%open" (bool false), .throw (name "%error")],
        set "%open" (bool false)]
        [.ite (name "%open") [unlessIndexed (other "close the iterator" [name "%iterator"])] []]]
        -- One that is closed, whatever that threw, is not closed again.
        (some "%error") [unlessIndexed (other "close quietly" [name "%iterator"]), .throw (name "%error")],
      set "%index" (.opr (.bin .add) [name "%index", .lit (.num (Num.ofNat 1))])]
    let subject ← expr strict e
    let given : List Stmt := if keys then [.const "%object" (around subject), .const "%from" (other "keys to visit" [name "%object"]),
        .const "%mark" (other "removals before" [name "%from"])]
      else [.const "%from" (around subject)]
    return vars ++ [.block (given ++ [.let "%iterator" none, .let "%by index" none, .let "%view" none, .let "%ended" (some (bool false))] ++ begins ++
      [.let "%index" (some (.lit (.num (Num.ofNat 0)))), .labeled "%through" (.while (bool true) pass)] ++ after)]
  | .list [.word "break", l] => return [.brk (← label l)]
  | .list [.word "continue", l] => return [.cont (← label l)]
  | .list [.word "return", e] => return [.ret (← optional strict e)]
  | .list [.word "throw", e] => return [.throw (← expr strict e)]
  | .list [.word "label", .text l, s] => do
    let l ← named l
    match ← stmt strict (l :: labels) s with
    | [s] => return [.labeled l s]
    -- A `var` before the statement it was written in is no part of what the label is of.
    | many => return many.dropLast ++ [.labeled l (many.getLastD (.block []))]
  | .list [.word "try", body, caught, final] => do
    let body ← stmts strict body
    let inner ← match caught with
      | .list [p@(.list _), handler] => do
        let bind ← pattern strict .new 0 "%caught" p
        pure (some (Stmt.tryCatch body (some "%caught") ((← bound p).map (.declare · false) ++ [.expr bind, .block (← stmts strict handler)])))
      | .list [x, handler] => pure (some (Stmt.tryCatch body (← label x) (← stmts strict handler)))
      | _ => pure none
    match final, inner with
    | .list [final], some inner => return [.tryFinally [inner] (← stmts strict final)]
    | .list [final], none => return [.tryFinally body (← stmts strict final)]
    | _, some inner => return [inner]
    | _, none => .error "a `try` without either"
  | .list [.word "switch", e, .list cases] => do
    let cases ← cases.mapM fun
      | .list [test, body] => return (← optional strict test, ← stmts strict body)
      | _ => .error "a case of another kind"
    return [.switch (← expr strict e) cases]
  | .list [.word "switch-declares", functions, e, .list cases] => do
    let [.switch e cases] ← stmt strict labels (.list [.word "switch", e, .list cases]) | throw "a `switch` of another kind"
    return switching e (← stmts strict functions) cases
  | .list (.word k :: _) => .error s!"a statement `{k}`"
  | _ => .error "a statement of another kind"
where
  declared (into : Into) (p e : Sx) : R Expr := return holding "%from" (← expr strict e) (← pattern strict into 0 "%from" p)

partial def stmts (strict : Bool) : Sx → R (List Stmt)
  | .list body => do
    let all (part : List Sx) : R (List Stmt) := return (← part.mapM (stmt strict [])).flatten
    let isMark : Sx → Bool | .list [.word "disposes", _] => true | _ => false
    match body.dropWhile (!isMark ·) with
    | .list [_, .word how] :: rest => return (← all (body.takeWhile (!isMark ·))) ++ disposing how (← all rest)
    | _ => all body
  | _ => .error "a list of statements that is none"
end

end Js.Read

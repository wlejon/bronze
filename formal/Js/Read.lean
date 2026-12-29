/-
What a function bronze wrote out is in the terms of the definition: its source
as a function of Syntax.lean, and its compiled code as one of Il.lean. This says
what each instruction of bronze's means, so it is among what is trusted.

A form there is no meaning for here is not covered, and is never guessed at.
-/
import Js.Text
import Js.Il
import Std.Data.HashSet
namespace Js.Read

abbrev R := Except String

def named (s : Str) : R String :=
  let x := s.shown
  if Str.of x = s then .ok x else .error "a name that is no text"

/-! ## The source -/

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

/-- The pieces of a template joined, one after the other -/
def joined : List Expr → Expr
  | [] => .lit (text "")
  | e :: rest => rest.foldl (fun a b => .opr .concat [a, b]) e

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

/-- The name `this` is bound to in a function that is not in strict mode -/
def sloppyThis : String := "%this"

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

/-- Whether an expression has a `?.` that ends it (13.3.9) -/
partial def isChain : Sx → Bool
  | .list (.word "maybe-member" :: _) | .list (.word "maybe-index" :: _) | .list (.word "maybe-call" :: _) => true
  | .list [.word "member", o, _] | .list [.word "index", o, _] | .list [.word "call", o, _] => isChain o
  | _ => false

mutual
/-- What a reference to a property is of, and its key (13.3.2.1); `none` where that has no `?.` around it that could end it -/
partial def place (strict : Bool) (undef : Option Nat) : Sx → B (Option (Nat × (Nat ⊕ Str)))
  | .list [.word "member", o, .text key] => return some (← link strict undef o, .inr key)
  | .list [.word "index", o, k] => do
    let o ← link strict undef o
    return some (o, .inl (← eval (← expr strict k)))
  | .list [.word "maybe-member", o, .text key] => do
    let o ← link strict undef o
    ends undef o
    return some (o, .inr key)
  | .list [.word "maybe-index", o, k] => do
    let o ← link strict undef o
    ends undef o
    return some (o, .inl (← eval (← expr strict k)))
  | _ => return none

partial def readAt : Nat × (Nat ⊕ Str) → B Nat
  | (o, .inr key) => host (.get key) [o]
  | (o, .inl key) => host .getAt [o, key]

partial def writeAt (strict : Bool) (v : Nat) : Nat × (Nat ⊕ Str) → B Nat
  | (o, .inr key) => host (.set key strict) [o, v]
  | (o, .inl key) => host (.setAt strict) [o, key, v]

/-- Of a place that is used twice, whose key is made a property key once (13.15.2, 13.4) -/
partial def keyed : Nat × (Nat ⊕ Str) → B (Nat × (Nat ⊕ Str))
  | (o, .inl key) => return (o, .inl (← step (.op .toKey [o, key])))
  | p => return p

/-- What is called, and what it is called on (13.3.6.1) -/
partial def called (strict : Bool) (undef : Option Nat) (f : Sx) : B (Nat × Nat) := do
  if let some p ← place strict undef f then return (← readAt p, p.1)
  let f ← link strict undef f
  return (f, ← eval (.lit .undef))

/-- A link of a chain; `undef` is the step whose value it has where a `?.` ends it. -/
partial def link (strict : Bool) (undef : Option Nat) (e : Sx) : B Nat := do
  if undef.isNone || !isChain e then return ← eval (← expr strict e)
  let args (args : List Sx) : B (List Nat) := args.mapM fun a => do eval (← expr strict a)
  match e with
  | .list [.word "call", f, .list given] =>
    let (f, on_) ← called strict undef f
    host .call (f :: on_ :: (← args given))
  | .list [.word "maybe-call", f, .list given] =>
    let (f, on_) ← called strict undef f
    ends undef f
    host .call (f :: on_ :: (← args given))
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
      | some (o, .inr key) => host (.other how) [o, ← eval (.lit (.str key))]
      | some (o, .inl key) => host (.other how) [o, key]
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
  | .word "this" => return .ident (if strict then "this" else sloppyThis)
  -- What parentheses are around is no link of a chain that goes on after them, but `a` is what `(a?.b)()` is called on.
  | .list [.word "parenthesized", e] => expr strict e
  | .list [.word "call", .list [.word "parenthesized", f], .list args] =>
    if isChain f then .error "a call of a chain in parentheses" else expr strict (.list [.word "call", f, .list args])
  | .list [.word "array", .list items] => return .opr (.host (.other "array")) (← items.mapM (expr strict))
  | .list [.word "array-each", .list items] => steps do
    let all ← host (.other "array") []
    for x in items do
      let _ ← match x with
        | .list [.word "spread", x] => do host (.other "append each") [all, ← eval (← expr strict x)]
        | x => do host (.other "append") [all, ← eval (← expr strict x)]
    return all
  | .list [.word "array-of", .nat n, .list items] => steps do
    let made ← host (.other "array of length") [← eval (.lit (.num (Num.ofNat n)))]
    for (x, i) in items.zipIdx do
      if let .word "none" := x then continue
      let _ ← host (.other "define") [made, ← eval (.lit (text (toString i))), ← eval (← expr strict x)]
    return made
  | .list [.word "object", .list items] => do
    let plain ← items.mapM fun
      | .list [.word "is", .text key, v] => return some (key, v)
      | _ => .ok none
    if plain.all Option.isSome then
      let plain := plain.filterMap id
      let keys := plain.map (·.1)
      if plain.length ≤ mostAtOnce && keys.eraseDups.length = keys.length && keys.all (fun k => !isIndex k && k ≠ Str.of "__proto__") then
        return .opr (.host (.other (objectOf (← keys.mapM named)))) (← plain.mapM fun p => expr strict p.2)
      return ← steps do
        let vs ← plain.mapM fun p => do eval (← expr strict p.2)
        let made ← host (.other "object") []
        for (k, v) in keys.zip vs do
          let _ ← host (.other "define") [made, ← eval (.lit (.str k)), v]
        return made
    steps do
      let made ← host (.other "object") []
      for x in items do
        let _ ← match x with
          | .list [.word "is", .text key, v] => do host (.other "define") [made, ← eval (.lit (.str key)), ← eval (← expr strict v)]
          | .list [.word "computed", k, v] => do
            let k ← step (.op .toKey [← eval (← expr strict k)])
            host (.other "define") [made, k, ← eval (← expr strict v)]
          | .list [.word how, .list [.word "string", .text key], f] => do      -- 15.4.5
            let how := if how = "get" then "getter" else if how = "set" then "setter" else "define"
            host (.other how) [made, ← eval (.lit (.str key)), ← eval (← expr strict f)]
          | .list [.word how, .word "computed", k, f] => do
            let k ← step (.op .toKey [← eval (← expr strict k)])
            let f ← eval (← expr strict f)
            let _ ← host (.other "name") [f, k, ← eval (.lit (text (if how = "method" then "" else how)))]
            host (.other (if how = "get" then "getter" else if how = "set" then "setter" else "define")) [made, k, f]
          | .list [.word "spread", v] => do host (.other "copy properties") [made, ← eval (← expr strict v)]
          | .list [.word "proto", v] => do host (.other "set prototype") [made, ← eval (← expr strict v)]
          | _ => throw "a property of another kind"
      return made
  | .list [.word "function", .nat i] => .ok (.func i)
  | .list [.word "regexp", .text p, .text f] => return .opr (.host (.other "regular expression")) [.lit (.str p), .lit (.str f)]
  | .list [.word "member", o, .text key] => do
    if isChain o then return ← chain (.list [.word "member", o, .text key])
    return .opr (.host (.get key)) [← expr strict o]
  | .list [.word "index", o, k] => do
    if isChain o then return ← chain (.list [.word "index", o, k])
    return .opr (.host .getAt) [← expr strict o, ← expr strict k]
  | .list [.word "call", f, .list args] => do
    if isChain f then return ← chain (.list [.word "call", f, .list args])
    let args ← args.mapM (expr strict)
    match f with
    | .list (.word "member" :: _) | .list (.word "index" :: _) => steps do
      let (f, on_) ← called strict none f
      host .call (f :: on_ :: (← args.mapM eval))
    | f => return .opr (.host .call) ((← expr strict f) :: .lit .undef :: args)
  | .list [.word "new", f, .list args] => return .opr (.host .new) ((← expr strict f) :: (← args.mapM (expr strict)))
  | .list [.word "print", .list args] => return .opr (.un .void) [.opr (.host (.other "print")) (← args.mapM (expr strict))]
  | .list [.word "printerr", .list args] => return .opr (.un .void) [.opr (.host (.other "print error")) (← args.mapM (expr strict))]
  | e@(.list (.word "maybe-member" :: _)) | e@(.list (.word "maybe-index" :: _)) | e@(.list (.word "maybe-call" :: _)) => chain e
  | .list (.word k :: _) => .error s!"an expression `{k}`"
  | _ => .error "an expression of another kind"
where
  chain (e : Sx) : R Expr := steps do
    let undef ← eval (.lit .undef)
    link strict (some undef) e

partial def optional (strict : Bool) : Sx → R (Option Expr)
  | .word "none" => .ok none
  | e => some <$> expr strict e
end

def label : Sx → R (Option String)
  | .word "none" => .ok none
  | .text l => some <$> named l
  | _ => .error "a label that is none"

mutual
partial def stmt (strict : Bool) : Sx → R Stmt
  | .list [.word "expr", e] => .expr <$> expr strict e
  | .list [.word "let", .text x, e] => return .let (← named x) (← optional strict e)
  | .list [.word "var", .text x, e] => return .var (← named x) (← optional strict e)
  | .list [.word "const", .text x, e] => return .const (← named x) (← expr strict e)
  | .list [.word "block", body] => .block <$> stmts strict body
  | .list [.word "if", c, a, b] => return .ite (← expr strict c) (← stmts strict a) (← stmts strict b)
  | .list [.word "while", c, body] => return .while (← expr strict c) (← stmts strict body)
  | .list [.word "do", body, c] => return .doWhile (← stmts strict body) (← expr strict c)
  | .list [.word "for", init, c, u, body] =>
    return .for (← stmts strict init) (← optional strict c) (← optional strict u) (← stmts strict body)
  | .list [.word "break", l] => .brk <$> label l
  | .list [.word "continue", l] => .cont <$> label l
  | .list [.word "return", e] => .ret <$> optional strict e
  | .list [.word "throw", e] => .throw <$> expr strict e
  | .list [.word "label", .text l, s] => return .labeled (← named l) (← stmt strict s)
  | .list [.word "try", body, caught, final] => do
    let body ← stmts strict body
    let inner ← match caught with
      | .list [x, handler] => some <$> (Stmt.tryCatch body <$> label x <*> stmts strict handler)
      | _ => .ok none
    match final, inner with
    | .list [final], some inner => return .tryFinally [inner] (← stmts strict final)
    | .list [final], none => return .tryFinally body (← stmts strict final)
    | _, some inner => return inner
    | _, none => .error "a `try` without either"
  | .list [.word "switch", e, .list cases] => do
    let cases ← cases.mapM fun
      | .list [test, body] => return (← optional strict test, ← stmts strict body)
      | _ => .error "a case of another kind"
    return .switch (← expr strict e) cases
  | .list (.word k :: _) => .error s!"a statement `{k}`"
  | _ => .error "a statement of another kind"

partial def stmts (strict : Bool) : Sx → R (List Stmt)
  | .list body => body.mapM (stmt strict)
  | _ => .error "a list of statements that is none"
end

/-- A function; `usesThis` is whether `this` is in it, which it is bound to only then where it is not in strict mode, as nothing can tell. -/
def function : Sx → R Fn
  | .list [.word mode, .word usesThis, .list params, body] => do
    let strict := mode = "strict"
    let params ← params.mapM fun
      | .text x => named x
      | _ => .error "a parameter that is no name"
    let body ← stmts strict body
    let this ← bindsThis
    return ⟨params, if usesThis = "this" && !strict then .const sloppyThis this :: body else body, strict⟩
  | _ => .error "a function of another kind"

/-! ## Names -/

/-- The names an expression looks up, wherever they are bound -/
partial def namesOf : Expr → List String
  | .lit _ | .func _ => []
  | .ident x | .typeofName x | .update _ _ x => [x]
  | .opr _ args => args.flatMap namesOf
  | .logic _ a b | .seq a b => namesOf a ++ namesOf b
  | .cond c a b => namesOf c ++ namesOf a ++ namesOf b
  | .assign x e | .assignOp _ x e | .assignLogic _ x e => x :: namesOf e
  | .steps ss _ => ss.flatMap fun
    | .eval e => namesOf e
    | _ => []

mutual
/-- The names looked up from outside the statements of a list, which `own` are bound around -/
partial def freeOf (own : List String) (body : List Stmt) : List String :=
  let own := (lexical body).map (·.1) ++ own
  body.flatMap (freeIn own)
partial def freeIn (own : List String) : Stmt → List String
  | .expr e | .throw e | .ret (some e) => out (namesOf e)
  | .let _ (some e) | .const _ e => out (namesOf e)
  | .var x (some e) => out (x :: namesOf e)
  | .block body => freeOf own body
  | .ite c a b => out (namesOf c) ++ freeOf own a ++ freeOf own b
  | .while c body | .doWhile body c => out (namesOf c) ++ freeOf own body
  | .for init c u body =>
    let own := (lexical init).map (·.1) ++ own
    init.flatMap (freeIn own) ++ (c.toList ++ u.toList).flatMap (fun e => (namesOf e).filter (!own.contains ·)) ++ freeOf own body
  | .labeled _ s => freeIn own s
  | .tryCatch body x handler => freeOf own body ++ freeOf (x.toList ++ own) handler
  | .tryFinally body final => freeOf own body ++ freeOf own final
  | .switch e cases =>
    let own' := (lexical (cases.flatMap (·.2))).map (·.1) ++ own
    out (namesOf e) ++ cases.flatMap fun (t, body) =>
      (t.toList.flatMap namesOf).filter (!own'.contains ·) ++ body.flatMap (freeIn own')
  | _ => []
where
  out (xs : List String) : List String := xs.filter (!own.contains ·)
end

mutual
/-- The names that something is assigned to, wherever they are bound -/
partial def writtenIn : Expr → List String
  | .update _ _ x => [x]
  | .opr _ args => args.flatMap writtenIn
  | .logic _ a b | .seq a b => writtenIn a ++ writtenIn b
  | .cond c a b => writtenIn c ++ writtenIn a ++ writtenIn b
  | .assign x e | .assignOp _ x e | .assignLogic _ x e => x :: writtenIn e
  | .steps ss _ => ss.flatMap fun
    | .eval e => writtenIn e
    | _ => []
  | _ => []
partial def writtenOf (body : List Stmt) : List String := body.flatMap fun
  | .expr e | .throw e | .ret (some e) | .let _ (some e) | .const _ e | .var _ (some e) => writtenIn e
  | .block body => writtenOf body
  | .ite c a b => writtenIn c ++ writtenOf a ++ writtenOf b
  | .while c body | .doWhile body c => writtenIn c ++ writtenOf body
  | .for init c u body => writtenOf init ++ (c.toList ++ u.toList).flatMap writtenIn ++ writtenOf body
  | .labeled _ s => writtenOf [s]
  | .tryCatch body _ handler => writtenOf body ++ writtenOf handler
  | .tryFinally body final => writtenOf body ++ writtenOf final
  | .switch e cases => writtenIn e ++ cases.flatMap fun (t, body) => t.toList.flatMap writtenIn ++ writtenOf body
  | _ => []
end

/-- The names a function has from around it -/
def freeNames (f : Fn) : List String := freeOf (f.params ++ varsOf f.body) f.body

/-! ## The compiled function -/

structure Raw where
  op : String
  type : String
  boxed : String
  result : Option Nat
  number : Num
  integer : Int
  depth : Nat
  slot : Nat
  key : Option Str
  args : List Nat
  yes : Option Il.Target
  no : Option Il.Target

def nat : Sx → R Nat
  | .nat n => .ok n
  | _ => .error "no count where there should be one"

def nats (xs : List Sx) : R (List Nat) := xs.mapM nat

def target : Sx → R (Option Il.Target)
  | .word "none" => .ok none
  | .list (b :: args) => return some ⟨← nat b, ← nats args⟩
  | _ => .error "a target of another kind"

def raw : Sx → R Raw
  | .list [.word op, .word type, .word boxed, result, .num number, integer, .nat depth, .nat slot, key, .list args, yes, no] => do
    let result ← match result with
      | .nat n => .ok (some n)
      | .word "none" => .ok none
      | _ => .error "a result of another kind"
    let integer ← match integer with
      | .nat n => .ok (n : Int)
      | .int i => .ok i
      | _ => .error "an integer of another kind"
    let key ← match key with
      | .text s => .ok (some s)
      | .word "none" => .ok none
      | _ => .error "a text of another kind"
    return ⟨op, type, boxed, result, number, integer, depth, slot, key, ← nats args, ← target yes, ← target no⟩
  | _ => .error "an instruction of another kind"

def operator? : String → Option BinOp
  | "add" => some .add | "sub" => some .sub | "mul" => some .mul | "div" => some .div | "mod" => some .mod | "pow" => some .exp
  | "and" => some .band | "or" => some .bor | "xor" => some .bxor | "shl" => some .shl | "shr" => some .shr | "ushr" => some .ushr
  | "rel.lt" | "cmp.lt" => some .lt | "rel.gt" | "cmp.gt" => some .gt | "rel.le" | "cmp.le" => some .le | "rel.ge" | "cmp.ge" => some .ge
  | "strict.eq" | "cmp.eq" => some .seq | "cmp.ne" => some .sne | "loose.eq" => some .eq
  | "in" => some .«in» | "instanceof" => some .instanceOf
  | "concat.begin" | "concat.append" => some .add
  | _ => none

/-! ### The scopes around the function -/

/-- Where compiled code has a binding from around the function: a slot of a record so many up from the one it is given, or from the module's;
or, of a function of the module, that function. -/
inductive Place where
  | closure (up slot : Nat)
  | module (up slot : Nat)
  | function (which : Nat)
  deriving DecidableEq, Repr

/-- A name of a scope around the function, and what is taken for granted of it: whether it has a value whenever the function runs
(`initialized`) and is not written while it does (`fixed`), and the number it always is, if it is one. -/
structure Outer where
  name : String
  initialized : Bool
  fixed : Bool
  number : Option Num
  places : List Place

def outer : Sx → R Outer
  | .list [.text x, .word asks, .word moves, number, .list places] => do
    let number ← match number with
      | .num n => .ok (some n)
      | .word "none" => .ok none
      | _ => .error "a number of another kind"
    let places ← places.filterMapM fun
      | .list [.word "closure", .nat up, .nat slot] => .ok (some (.closure up slot))
      | .list [.word "module", .nat up, .nat slot] => .ok (some (.module up slot))
      | .list [.word "function", .nat which] => .ok (some (.function which))
      | .list [.word "global"] => .ok none
      | _ => .error "a place of another kind"
    return ⟨← named x, asks = "unasked", moves = "fixed", number, places⟩
  | _ => .error "a name of a scope around it of another kind"

/-- What the compiled function's instructions are read with -/
structure Around where
  strict : Bool
  outer : List Outer
  params : List (String × Nat)            -- the names that are given as parameters, and the values they are
  scopes : List (Nat × Bool × Nat)        -- of a value that is a record: whether it is from the module's, and how many of its own are before that
  free : Nat                              -- two values the function does not have
  free' : Nat

/-- The binding at a place, read. One that never changes is a value there is from the start. -/
def Around.read (a : Around) (d : Nat) (p : Place) : R (List Il.Ins) := match a.outer.find? (·.places.contains p) with
  | none => .error "a place of a scope around it that no name is known for"
  | some o => match o.number, a.params.lookup o.name with
    | some n, _ => .ok [.const d (.num n)]
    | none, some i => .ok [.move d i]
    | none, none => .ok [.op d (.host (.global o.name)) []]

/-- Where a record's slot is: in a record of the function's own (`none`), or around it -/
def Around.placeOf (a : Around) (record up slot : Nat) : Option Place := match a.scopes.lookup record with
  | none => none
  | some (ofModule, own) => if up < own then none else some (if ofModule then .module (up - own) slot else .closure (up - own) slot)

/-- An instruction, as those of the machine -/
def ins (around : Around) (r : Raw) : R (List Il.Ins) := do
  let free := around.free
  let d := r.result.getD free
  let no {α : Type} : R α := .error s!"the instruction {r.op} {r.type}"
  let text : R Str := match r.key with
    | some k => .ok k
    | none => .error "an instruction without its text"
  let key : R String := do named (← text)
  let other (name : String) : R (List Il.Ins) := return [.op d (.host (.other name)) r.args]
  -- bronze's modes of a write: 0, 1 in strict mode, and those that define a property.
  let mode := (r.integer % 256).toNat
  let removes := if r.integer ≠ 0 then "delete strict" else "delete"
  let one (o : Op) : R (List Il.Ins) := match r.args with
    | [a] => return [.op d o [a]]
    | _ => no
  if let some op := operator? r.op then match r.args with
    | [a, b] =>
      -- The base of a power is made a number by a subtraction of its own.
      if r.op = "sub" && r.type = "dynamic" && r.integer ≠ 0 then return ← no
      return [.op d (.bin op) [a, b]]
    | _ => return ← no
  match r.op with
  | "const.f64" => return [.const d (.num r.number)]
  | "const.i32" => return [.const d (.num (Num.ofInt r.integer))]
  | "const.bool" => return [.const d (.bool (r.integer ≠ 0))]
  | "const.undefined" => return [.const d .undef]
  | "const.null" => return [.const d .null]
  | "const.bigint" => match r.key.bind stringToBigInt with
    | some i => return [.const d (.big i)]
    | none => no
  | "box" => match r.args, r.key with
    | [], some s => return [.const d (.str s)]
    | [a], _ => return [.move d a]
    | _, _ => no
  | "unbox" => match r.type with
    | "f64" => one (.un .pos)
    | "bool" => one .truthy
    | _ => no
  | "num.truthy" => one .truthy
  | "neg" => one (.un .neg)
  | "bitnot" => one (.un .bnot)
  | "typeof" => one (.un .typeOf)
  | "to.numeric" => one .toNumeric
  | "numeric.step" => if r.integer = 1 then one (.step true) else if r.integer = -1 then one (.step false) else no
  | "to.string" => one .toStr
  | "is.nullish" => one .nullish
  | "concat.end" => match r.args with
    | [a] => return [.move d a]
    | _ => no
  | "concat.n" => match r.args with
    | a :: b :: rest => return .op d .concat [a, b] :: rest.map fun c => .op d .concat [d, c]
    | [a] => return [.move d a]
    | [] => no
  | "is.object" => one .isObject
  | "is.number" => match r.args with
    | [a] => return [.op d (.un .typeOf) [a], .const free (.str (Str.of "number")), .op d (.bin .seq) [d, free]]
    | _ => no
  | "typeof.is" => match r.args, ["undefined", "object", "boolean", "number", "string", "symbol", "bigint", "function"][r.integer.toNat]? with
    | [a], some is => return [.op d (.un .typeOf) [a], .const free (.str (Str.of is)), .op d (.bin .seq) [d, free]]
    | _, _ => no
  | "to.property_key" => match r.args with
    | [o, k] => return [.op d .toKey [o, k]]
    | _ => no
  | "prop.set" => match r.args with
    | [o, v] => match mode with
      | 0 => return [.op free (.host (.set (← text) false)) [o, v]]
      | 1 => return [.op free (.host (.set (← text) true)) [o, v]]
      | 2 | 3 => return [.const free (.str (← text)), .op free (.host (.other "define")) [o, free, v]]
      | _ => no
    | _ => no
  | "elem.set" => match mode with
    | 0 => return [.op free (.host (.setAt false)) r.args]
    | 1 => return [.op free (.host (.setAt true)) r.args]
    | 2 | 3 => return [.op free (.host (.other "define")) r.args]
    | _ => no
  | "prop.delete" => match r.args with
    | [o] => return [.const free (.str (← text)), .op d (.host (.other removes)) [o, free]]
    | _ => no
  | "elem.delete" => other removes
  -- Its text is that of its keys, as `objectOf` has them.
  | "object.literal" => other (← key)
  | "create.object" => other "object"
  | "array.literal" => other "array"
  | "create.array" => if r.integer = 0 then other "array" else
    return [.const free (.num (Num.ofInt r.integer)), .op d (.host (.other "array of length")) [free]]
  | "object.spread" => other "copy properties"
  | "object.proto" => other "set prototype"
  | "array.append" => other "append"
  | "array.spread" => other "append each"
  | "call.external" => match ← key with
    | "bronze_sloppy_this" => return [.op d (.host .thisOf) r.args]
    | "bronze_to_property_key" => one .toKey
    | "bronze_regexp_literal" => other "regular expression"
    | name => .error s!"a call of {name}"
  | "name.resolve" => do
    let x ← key
    return [.op d (.host (if r.integer ≠ 0 then .typeofGlobal x else .global x)) []]
  | "prop.get" => return [.op d (.host (.get (← text))) r.args]
  | "elem.get" => return [.op d (.host .getAt) r.args]
  | "method.call" => match r.args with
    | o :: args => return [.op free (.host (.get (← text))) [o], .op d (.host .call) (free :: o :: args)]
    | [] => no
  | "call.dynamic" => return [.op d (.host .call) r.args]
  | "new" => return [.op d (.host .new) r.args]
  | "global.get" => return [.op d (.host (.global (← key))) []]
  | "print" => other "print"
  | "print.err" => other "print error"
  | "env.create" => match r.args with
    | [p] => return [.envCreate d p r.integer.toNat]
    | _ => no
  | "env.get" => match r.args with
    | [e] => match around.placeOf e r.depth r.slot with
      | some p => around.read d p
      | none => return [.envGet d e r.depth r.slot none]
    | _ => no
  | "env.get.tdz" => match r.args with
    | [e] => match around.placeOf e r.depth r.slot with
      | some p => around.read d p
      | none => return [.envGet d e r.depth r.slot (some (← key))]
    | _ => no
  | "module.env.get" => return []         -- its slots are places
  | "to.int32" => match r.args with
    | [a] => return [.const free (.num (Num.ofInt 0)), .op d (.bin .bor) [a, free]]
    | _ => no
  | "func.ref" => around.read d (.function r.slot)
  -- A call of a function of the module by its name: the binding is read, and that is called.
  | "call.direct" => do
    let scope := if r.depth % 2 = 1 then 1 else 0
    if r.depth ≥ 4 then .error "a direct call of a function with `arguments`"
    let args := r.args.drop scope
    let f ← around.read free (.function r.slot)
    if r.depth ≥ 2 then return f ++ [.op d (.host .call) (free :: args)]
    return f ++ [.const around.free' .undef, .op d (.host .call) (free :: around.free' :: args)]
  | "env.set" => match r.args with
    | [e, a] => match around.placeOf e r.depth r.slot with
      | some p => match around.outer.find? (·.places.contains p) with
        | some o => return [.op free (.host (.setGlobal o.name around.strict)) [a]]
        | none => .error "a place of a scope around it that no name is known for"
      | none => return [.envSet e r.depth r.slot a]
    | _ => no
  | "env.init.tdz" => match r.args with
    | [e] => return [.envBlank e r.depth r.slot]
    | _ => no
  | "exc.take" => return [.take d]
  | "immutable.assign" => return [.op d (.raise .type (constantMessage (← key))) []]
  | _ => no

def last (undef : Nat) (r : Raw) : R (Option (List Il.Ins × Il.Last)) :=
  match r.op, r.args, r.yes, r.no with
  | "jump", _, some t, _ => .ok (some ([], .jump t))
  | "br", [a], some yes, some no => .ok (some ([], .br (.truthy a) yes no))
  | "ret", [a], _, _ => .ok (some ([], .ret a))
  | "ret", [], _, _ => .ok (some ([.const undef .undef], .ret undef))
  | "throw", [a], _, _ => .ok (some ([], .thr a))
  | "jump", _, _, _ | "br", _, _, _ | "ret", _, _, _ | "throw", _, _, _ => .error "a way on of another kind"
  | _, _, _, _ => .ok none

/-- Whether an instruction only asks whether the binding that the next one writes has a value, as a write of one (6.2.5.6) does itself -/
def asksOnly (around : Around) (used : Std.HashSet Nat) (r : Raw) : Option Raw → Bool
  | some w => r.op = "env.get.tdz" && w.op = "env.set" && r.args = w.args.take 1 && r.depth = w.depth && r.slot = w.slot &&
    (r.args.head?.bind fun e => around.placeOf e r.depth r.slot).isSome && r.result.all fun d => !used.contains d
  | none => false

def block (around : Around) (used : Std.HashSet Nat) : Sx → R Il.Block
  | .list [handler, .list params, .list code] => do
    let handler ← match handler with
      | .word "none" => .ok none
      | h => some <$> nat h
    let params ← nats params
    let rec go (out : Array Il.Ins) : List Sx → R (Array Il.Ins × Il.Last)
      | [] => .ok (out, .none)
      | x :: rest => do
        let r ← raw x
        if asksOnly around used r (← rest.head?.mapM raw) then return ← go out rest
        match ← last around.free r with
        | some (more, l) => match rest with
          | [] => return (out ++ more.toArray, l)
          | _ => .error "a block that goes on after its end"
        | none => go (out ++ (← ins around r).toArray) rest
    let (body, last) ← go #[] code
    return ⟨params, body, last, handler⟩
  | _ => .error "a block of another kind"

/-- The records of the function that are known to be in one from around it, `scope` being the value it is given that is -/
def scopesOf (scope : Option Nat) (code : List Raw) : List (Nat × Bool × Nat) :=
  code.foldl (init := (scope.map fun s => (s, false, 0)).toList) fun known r => match r.op, r.result, r.args with
    | "module.env.get", some d, _ => (d, true, 0) :: known
    | "env.create", some d, [p] => match known.lookup p with
      | some (ofModule, own) => (d, ofModule, own + 1) :: known
      | none => known
    | _, _, _ => known

/-- A function and what it was compiled to, with what is taken for granted of the scopes around it: a name that always is one number is a
`const` of that in the function, and one that never changes is a parameter more. -/
def pair (bound : String → Bool) (source compiled : Sx) (outers : List Sx) : R (Fn × Il.Func) := do
  let f ← function source
  let outers ← outers.mapM outer
  let names := (freeNames f).eraseDups.filter bound
  if names.any fun x => !outers.any (·.name = x) then throw "a name of a scope around it"
  let outers := outers.filter fun o => bound o.name
  let written := writtenOf f.body
  let numbers := outers.filterMap fun o => o.number.map fun n => (o.name, n)
  let fixed := (outers.filter fun o => o.number.isNone && o.initialized && o.fixed && !written.contains o.name).map (·.name)
  let f := { f with params := f.params ++ fixed, body := numbers.map (fun (x, n) => .const x (.lit (.num n))) ++ f.body }
  match compiled with
  | .list [.word scope, .word this, .nat params, .nat values, .list blocks] => do
    let code ← blocks.flatMapM fun
      | .list [_, _, .list code] => code.mapM raw
      | _ => .error "a block of another kind"
    let hasScope := scope = "scope"
    let around : Around := {
      strict := f.strict, outer := outers, params := fixed.zipIdx (values + 2), free := values, free' := values + 1
      scopes := scopesOf (if hasScope then some 0 else none) code }
    let used : Std.HashSet Nat := code.foldl (init := {}) fun s r =>
      (r.args ++ (r.yes.toList ++ r.no.toList).flatMap (·.args)).foldl (·.insert ·) s
    let blocks ← blocks.mapM (block around used)
    let own := (List.range params).drop (if hasScope then 1 else 0)
    return (f, ⟨this = "this", own ++ around.params.map (·.2), values + 2 + fixed.length, blocks.toArray⟩)
  | _ => .error "a compiled function of another kind"

end Js.Read

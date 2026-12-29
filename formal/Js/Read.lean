/-
What a function bronze wrote out is in the terms of the definition: its source
as a function of Syntax.lean, and its compiled code as one of Il.lean. This says
what each instruction of bronze's means, so it is among what is trusted.

A form there is no meaning for here is not covered, and is never guessed at.
-/
import Js.Text
import Js.Il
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

mutual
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
  | .list [.word "unary", .word op, a] => match unary? op, update? op with
    | some op, _ => return .opr (.un op) [← expr strict a]
    | _, some (up, isPrefix) => match a with
      | .list [.word "name", .text x] => return .update up isPrefix (← named x)
      | _ => .error s!"`{op}` of a property"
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
    | .list [.word "member", o, .text key] =>
      if op = "=" then return .opr (.host (.set (← named key) strict)) [← expr strict o, ← expr strict b]
      .error s!"`{op}` of a property"
    | .list [.word "index", o, k] =>
      if op = "=" then return .opr (.host (.setAt strict)) [← expr strict o, ← expr strict k, ← expr strict b]
      .error s!"`{op}` of a property"
    | _ => .error s!"`{op}`"
  | .list [.word "cond", c, a, b] => return .cond (← expr strict c) (← expr strict a) (← expr strict b)
  | .list [.word "member", o, .text key] => return .opr (.host (.get (← named key))) [← expr strict o]
  | .list [.word "index", o, k] => return .opr (.host .getAt) [← expr strict o, ← expr strict k]
  | .list [.word "call", .list [.word "member", o, .text key], .list args] =>
    return .callMember (← expr strict o) (← named key) (← args.mapM (expr strict))
  | .list [.word "call", .list [.word "index", o, k], .list args] =>
    return .callAt (← expr strict o) (← expr strict k) (← args.mapM (expr strict))
  | .list [.word "call", f, .list args] => return .opr (.host .call) ((← expr strict f) :: .lit .undef :: (← args.mapM (expr strict)))
  | .list [.word "new", f, .list args] => return .opr (.host .new) ((← expr strict f) :: (← args.mapM (expr strict)))
  | .list [.word "print", .list args] => return .opr (.un .void) [.opr (.host (.other "print")) (← args.mapM (expr strict))]
  | .list [.word "printerr", .list args] => return .opr (.un .void) [.opr (.host (.other "print error")) (← args.mapM (expr strict))]
  | .list (.word k :: _) => .error s!"an expression `{k}`"
  | _ => .error "an expression of another kind"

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

def function : Sx → R Fn
  | .list [.word mode, .list params, body] => do
    let strict := mode = "strict"
    let params ← params.mapM fun
      | .text x => named x
      | _ => .error "a parameter that is no name"
    return ⟨params, ← stmts strict body, strict⟩
  | _ => .error "a function of another kind"

/-! ## Names -/

/-- The names an expression looks up, wherever they are bound -/
partial def namesOf : Expr → List String
  | .lit _ => []
  | .ident x | .typeofName x | .update _ _ x => [x]
  | .opr _ args => args.flatMap namesOf
  | .logic _ a b | .seq a b => namesOf a ++ namesOf b
  | .cond c a b => namesOf c ++ namesOf a ++ namesOf b
  | .assign x e | .assignOp _ x e | .assignLogic _ x e => x :: namesOf e
  | .callMember o _ args => namesOf o ++ args.flatMap namesOf
  | .callAt o k args => namesOf o ++ namesOf k ++ args.flatMap namesOf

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

/-- An instruction, as those of the machine; `free` is a value the function does not have -/
def ins (free : Nat) (r : Raw) : R (List Il.Ins) := do
  let d := r.result.getD free
  let no {α : Type} : R α := .error s!"the instruction {r.op} {r.type}"
  let key : R String := match r.key with
    | some k => named k
    | none => .error "an instruction without its text"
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
  | "prop.get" => return [.op d (.host (.get (← key))) r.args]
  | "elem.get" => return [.op d (.host .getAt) r.args]
  | "method.call" => match r.args with
    | o :: args => return [.op free (.host (.get (← key))) [o], .op d (.host .call) (free :: o :: args)]
    | [] => no
  | "call.dynamic" => return [.op d (.host .call) r.args]
  | "new" => return [.op d (.host .new) r.args]
  | "global.get" => return [.op d (.host (.global (← key))) []]
  | "print" => return [.op d (.host (.other "print")) r.args]
  | "env.create" => match r.args with
    | [p] => return [.envCreate d p r.integer.toNat]
    | _ => no
  | "env.get" => match r.args with
    | [e] => return [.envGet d e r.depth r.slot none]
    | _ => no
  | "env.get.tdz" => match r.args with
    | [e] => return [.envGet d e r.depth r.slot (some (← key))]
    | _ => no
  | "env.set" => match r.args with
    | [e, a] => return [.envSet e r.depth r.slot a]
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

def block (free : Nat) : Sx → R Il.Block
  | .list [handler, .list params, .list code] => do
    let handler ← match handler with
      | .word "none" => .ok none
      | h => some <$> nat h
    let params ← nats params
    let rec go (out : Array Il.Ins) : List Sx → R (Array Il.Ins × Il.Last)
      | [] => .ok (out, .none)
      | x :: rest => do
        let r ← raw x
        match ← last free r with
        | some (more, l) => match rest with
          | [] => return (out ++ more.toArray, l)
          | _ => .error "a block that goes on after its end"
        | none => go (out ++ (← ins free r).toArray) rest
    let (body, last) ← go #[] code
    return ⟨params, body, last, handler⟩
  | _ => .error "a block of another kind"

def compiled : Sx → R Il.Func
  | .list [.nat params, .nat values, .list blocks] => do
    let blocks ← blocks.mapM (block values)
    return ⟨params, values + 1, blocks.toArray⟩
  | _ => .error "a compiled function of another kind"

end Js.Read

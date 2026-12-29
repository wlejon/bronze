/-
What a function's compiled code that bronze wrote out is in the terms of the
definition, a function of Il.lean, and what the names around a function are (its
source is read in Source.lean). This says what each instruction of bronze's
means, so it is among what is trusted.

A form there is no meaning for here is not covered, and is never guessed at.
-/
import Js.Source
import Js.Il
import Std.Data.HashSet
namespace Js.Read

/-! ## Names -/

/-- The names an expression looks up, wherever they are bound -/
partial def namesOf : Expr → List String
  | .lit _ | .func _ => []
  | .ident x | .typeofName x | .update _ _ x => [x]
  | .opr _ args => args.flatMap namesOf
  | .logic _ a b | .seq a b => namesOf a ++ namesOf b
  | .cond c a b => namesOf c ++ namesOf a ++ namesOf b
  | .assign x e | .assignOp _ x e | .assignLogic _ x e | .init x e => x :: namesOf e
  | .steps ss _ => ss.flatMap fun
    | .eval e => namesOf e
    | _ => []
  | .throw e => namesOf e
  | .scope names e => (namesOf e).filter fun x => !(names.map (·.1)).contains x
  | .caught e x handler => namesOf e ++ (namesOf handler).filter (· ≠ x)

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
  | .throw e | .init _ e => writtenIn e
  | .scope names e => (writtenIn e).filter fun x => !(names.map (·.1)).contains x
  | .caught e x handler => writtenIn e ++ (writtenIn handler).filter (· ≠ x)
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

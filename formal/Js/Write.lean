/-
What `Simple.lean` lowers, written as instructions of bronze's own, which
bronze reads back (src/check/js_import.h): for each operation the instruction
that `Read.lean` says it is.

Nothing here needs to be right. What bronze makes of this is written out by it
again, as what it compiles itself is, and is read and checked as that is.
-/
import Js.Forms
import Js.Simple
namespace Js.Write

/-- What is known where an instruction is written -/
structure Known where
  values : Std.HashMap Nat Nat := {}              -- the value of bronze's that each register is
  nothing : Std.HashSet Nat := {2}                -- the registers whose value bronze's instruction does not give, as nothing uses it
  consts : Std.HashMap Nat Value := {}            -- of a value: the constant it is
  bare : Std.HashMap Nat (String × Nat) := {}     -- of a value that was boxed: its type before, and the value it was
  parents : Std.HashMap Nat Nat := {}             -- of a record made here: the one around it
  slots : Std.HashMap (Nat × Nat) Nat := {}       -- the class in a slot of a record
  classes : Std.HashMap Nat Nat := {}             -- of a value that is a class made here: the value it was when it was made
  names : Std.HashMap Nat Str := {}               -- the name of the binding that a value was read from, for what an error says
  late : Bool := false                          -- whether the next instruction makes a key that only the definition of a method has, which converts it itself
  waiting : Std.HashMap Nat (Nat × Nat) := {}     -- the register of a class that extends another, until that is known: its function, and the scope

structure W where
  out : Array String := #[]
  next : Nat
  known : Known := {}

abbrev M := StateT W (Except String)

def textOf (s : Str) : String := s.foldl (init := "'") fun out u =>
  let d := Nat.toDigits 16 u.toNat
  out ++ String.ofList (List.replicate (4 - d.length) '0' ++ d)

/-- An instruction besides those that end a block -/
structure Says where
  key : Option Str := none
  integer : Int := 0
  number : UInt64 := 0
  depth : Nat := 0
  slot : Nat := 0
  boxed : String := "void"

def shown (op type : String) (result : Option Nat) (args : List Nat) (says : Says := {}) (to : String := "none none") : String :=
  let result := match result with
    | some r => toString r
    | none => "none"
  let key := match says.key with
    | some k => textOf k
    | none => "none"
  s!"({op} {type} {says.boxed} {result} #{says.number} {says.integer} {says.depth} {says.slot} {key} ({" ".intercalate (args.map toString)}) {to})"

def fresh : M Nat := modifyGet fun w => (w.next, { w with next := w.next + 1 })
def put (line : String) : M Unit := modify fun w => { w with out := w.out.push line }
def know (f : Known → Known) : M Unit := modify fun w => { w with known := f w.known }

/-- One that gives nothing -/
def does (op : String) (args : List Nat) (says : Says := {}) : M Unit := put (shown op "void" none args says)

def gives (type op : String) (args : List Nat) (says : Says := {}) : M Nat := do
  let r ← fresh
  put (shown op type (some r) args says)
  return r

/-- One whose value has a type of its own, which is boxed -/
def boxes (type op : String) (args : List Nat) (says : Says := {}) : M Nat := do
  let a ← gives type op args says
  let r ← gives "dynamic" "box" [a] { boxed := type }
  know fun k => { k with bare := k.bare.insert r (type, a) }
  return r

def undefined : M Nat := gives "dynamic" "const.undefined" []

def constant (v : Value) : M Nat := do
  let r ← match v with
    | .undef => undefined
    | .null => gives "dynamic" "const.null" []
    | .bool b => boxes "bool" "const.bool" [] { integer := if b then 1 else 0 }
    | .num n => boxes "f64" "const.f64" [] { number := n.bits }
    | .str s => gives "dynamic" "box" [] { boxed := "str", key := some s }
    | .big i => if i < 0 then throw "a BigInt below zero" else gives "dynamic" "const.bigint" [] { key := some (Str.of (toString i)) }
    | _ => throw "a constant of another kind"
  know fun k => { k with consts := k.consts.insert r v }
  return r

/-- The value as one of a type -/
def bare (type : String) (a : Nat) : M Nat := do
  match (← get).known.bare[a]? with
  | some (t, b) => if t = type then return b
  | none => pure ()
  gives type "unbox" [a]

def Known.text (k : Known) (a : Nat) : Option Str := match k.consts[a]? with
  | some (.str s) => some s
  | _ => none

/-- The private name that is in a binding: what comes before the mark of the binding of its setter -/
def Known.hidden (k : Known) (a : Nat) : Option Str := k.names[a]?.map fun x => x.takeWhile (· ≠ 1)

def Known.count (k : Known) (a : Nat) : Except String Int := match k.consts[a]? with
  | some (.num n) => match (List.range 100000).find? fun i => Num.ofNat i = n with
    | some i => .ok i
    | none => .error "a count of another kind"
  | _ => .error "a count that is not known"

def binary : BinOp → String × Bool
  | .add => ("add", false) | .sub => ("sub", false) | .mul => ("mul", false) | .div => ("div", false) | .mod => ("mod", false) | .exp => ("pow", false)
  | .band => ("and", false) | .bor => ("or", false) | .bxor => ("xor", false) | .shl => ("shl", false) | .shr => ("shr", false) | .ushr => ("ushr", false)
  | .lt => ("rel.lt", true) | .gt => ("rel.gt", true) | .le => ("rel.le", true) | .ge => ("rel.ge", true)
  | .eq | .ne => ("loose.eq", true) | .seq | .sne => ("strict.eq", true)
  | .«in» => ("in", true) | .instanceOf => ("instanceof", true)

/-- Those that are one instruction with the same operands, and the type of what each gives -/
def simple : String → Option (String × String × Int)
  | "new target" => some ("get.new_target", "dynamic", 0)
  | "iterate" => some ("iter.open", "dynamic", 0) | "iterator step" => some ("iter.step", "bool", 0) | "iterator value" => some ("iter.value", "dynamic", 0)
  | "iterator rest" => some ("iter.rest", "dynamic", 0)
  | "close quietly" => some ("iter.close", "void", 1) | "close the iterator" => some ("iter.close", "void", 0)
  | "rest of" => some ("object.rest", "dynamic", 0)
  | "is a plain array" => some ("is.plain_array", "bool", 0)
  | "is a typed array as made" => some ("is.typed_array", "bool", 511) | "is a Float32Array as made" => some ("is.typed_array", "bool", 263)
  | "own keys to visit" | "keys to visit" => some ("forin.keys", "dynamic", 0) | "removals before" => some ("forin.guard", "f64", 0)
  | "still has" => some ("forin.live", "bool", 0)
  | "call with each" => some ("call.dynamic.spread", "dynamic", 0) | "new with each" => some ("new.spread", "dynamic", 0)
  | "copy properties" => some ("object.spread", "void", 0) | "set prototype" => some ("object.proto", "void", 0)
  | "append" => some ("array.append", "void", 0) | "append each" => some ("array.spread", "void", 0)
  | "print" => some ("print", "void", 0) | "print error" => some ("print.err", "void", 0)
  | "print each" => some ("print.spread", "void", 0) | "print error each" => some ("print.spread.err", "void", 0)
  | "delete" => some ("elem.delete", "bool", 0) | "delete strict" => some ("elem.delete", "bool", 1)
  | "define" => some ("elem.set", "void", 2)
  | "suspend start" => some ("coro.suspend", "dynamic", 0) | "suspend yield" => some ("coro.suspend", "dynamic", 1)
  | "suspend await" => some ("coro.suspend", "dynamic", 2) | "suspend delegate" => some ("coro.suspend", "dynamic", 3)
  | "resumption" => some ("coro.mode", "i32", 0)
  | "delegate to iterator" => some ("iter.delegate", "dynamic", 0)
  | "async iterate" => some ("async_iter.open", "dynamic", 0) | "async iterator next" => some ("async_iter.next", "dynamic", 0)
  | "async iterator close quietly" => some ("async_iter.close", "dynamic", 1) | "async iterator close" => some ("async_iter.close", "dynamic", 0)
  | "dispose open" => some ("dispose.open", "dynamic", 0)
  | "dispose add" => some ("dispose.add", "void", 0) | "dispose add async" => some ("dispose.add", "void", 1)
  | "dispose after a throw" => some ("dispose.sync", "void", 1) | "dispose async after a throw" => some ("dispose.async", "dynamic", 1)
  | _ => none

/-- A call of one of the runtime's -/
def helper (name : String) (args : List Nat) (type : String := "dynamic") : M (Option Nat) := do
  let says : Says := { key := some (Str.of name) }
  if type = "void" then does "call.external" args says; return none else some <$> gives type "call.external" args says

/-- The bits of `define.own.attr` that say this (Read.lean) -/
def attributes (how : String) : Option Nat := (List.range 128).find? fun bits =>
  let says (there is : Nat) (name : String) : String := if !bits.testBit there then "" else (if bits.testBit is then " " else " not ") ++ name
  how = "define own" ++ says 0 0 "value" ++ says 1 2 "writable" ++ says 3 4 "enumerable" ++ says 5 6 "configurable"

/-- A method or an accessor -/
def member (isClass : Bool) (which : String) (o k f : Nat) (computed : Bool := false) : M Unit := do
  let known := (← get).known
  let text := if computed then none else known.text k
  if which = "method" then match text with
    | some key => does "method.def" [o, f] { key }
    | none => does "method.def.computed" [o, k, f]
  else
    let none_ ← undefined
    let two := if which = "get" then [f, none_] else [none_, f]
    let integer := if isClass then 0 else 1
    match text with
    | some key => does "accessor.def" (o :: two) { key, integer }
    | none => does "accessor.def.computed" (o :: k :: two) { integer }

/-- An operation of the host's by its name; nothing where nothing is given -/
def other (this : Option Nat) (name : String) (args : List Nat) : M (Option Nat) := do
  let known := (← get).known
  if let some (op, type, integer) := simple name then
    if type = "void" then does op args { integer }; return none
    else if type = "dynamic" then return some (← gives type op args { integer })
    else return some (← boxes type op args { integer })
  if let some (which, texts) := Read.templateNamed name then
    let array (texts : List (Option Str)) : M Nat := do
      let a ← gives "dynamic" "create.array" [] { integer := texts.length }
      for (t, i) in texts.zipIdx do
        does "prop.set" [a, ← constant (t.elim .undef .str)] { key := some (Str.of (toString i)), integer := 3 }
      return a
    let cooked ← array (texts.take (texts.length / 2))
    return some (← gives "dynamic" "template.object" [cooked, ← array (texts.drop (texts.length / 2))] { integer := which })
  match name, args with
  | "is without removals since", [a] => return some (← boxes "bool" "forin.same" [← bare "f64" a])
  | "array of length", [n] => return some (← gives "dynamic" "create.array" [] { integer := ← known.count n })
  | "is a dense array to", [a, n] => return some (← boxes "bool" "is.dense_array" [a] { integer := ← known.count n })
  | "check for a pattern", [a] => let _ ← gives "dynamic" "pattern.check" [a]; return none
  | "check iterator result", [a] => do
    let how ← boxes "i32" "const.i32" [] { integer := 3 }
    return some (← gives "dynamic" "iter.delegate" [← undefined, how, a])
  | "dispose", [scope] => does "dispose.sync" [scope, ← undefined]; return none
  | "dispose async", [scope] => return some (← gives "dynamic" "dispose.async" [scope, ← undefined])
  | "super call", f :: args => do
    let some this := this | throw "a call of a super constructor without `this`"
    return some (← gives "dynamic" "call.super" (f :: this :: args))
  | "super call with each", [f, all] => do
    let some this := this | throw "a call of a super constructor without `this`"
    return some (← gives "dynamic" "call.super.spread" [f, this, all])
  | "super base", [_] => helper "bronze_get_prototype_of" args
  | "construct", [_, _, _] => helper "bronze_super_construct" args
  | "super call of", [_, _, _, _] => helper "bronze_super_call_lexical" args
  | "super get", [o, this, k] => match known.text k with
    | some key => return some (← gives "dynamic" "super.get" [o, this] { key })
    | none => helper "bronze_super_elem_get" [o, k, this]
  | "super set", [o, this, k, v] | "super set strict", [o, this, k, v] =>
    let strict := name = "super set strict"
    match known.text k with
    | some key => does "super.set" [o, this, v] { key, integer := if strict then 1 else 0 }; return none
    | none => helper "bronze_super_elem_set" [o, k, this, v, ← gives "bool" "const.bool" [] { integer := if strict then 1 else 0 }] "void"
  | "private in", [x, _] => return some (← boxes "bool" "private.has" args { key := known.hidden x })
  | "private get", [o, x] => return some (← gives "dynamic" "private.get" [x, o] { key := known.hidden x })
  | "private set", o :: x :: rest => does "private.set" (x :: o :: rest) { key := known.hidden x }; return none
  | "private add", o :: x :: rest => does "private.add" (x :: o :: rest); return none
  | "regular expression", _ => helper "bronze_regexp_literal" args
  | "iterator skip", _ => helper "bronze_iter_skip" args
  | "getter", [o, k, f] => member false "get" o k f; return none
  | "setter", [o, k, f] => member false "set" o k f; return none
  | "class method", [o, k, f] => member true "method" o k f true; return none
  | "class get", [o, k, f] => member true "get" o k f true; return none
  | "class set", [o, k, f] => member true "set" o k f true; return none
  | _, _ => match attributes name, args with
    | some bits, [o, k, v] => match known.text k with
      | some key => does "define.own.attr" [o, v] { key, integer := bits }; return none
      | none => throw "a property with attributes, whose key is not known"
    | _, _ => throw s!"`{name}`"

/-- The same of those that neither throw nor call anything -/
def plain (name : String) (args : List Nat) : M (Option Nat) := do
  let known := (← get).known
  match name, args with
  | "array", [] => return some (← gives "dynamic" "create.array" [])
  | "array", _ => return some (← gives "dynamic" "array.literal" args)
  | "object", [] => return some (← gives "dynamic" "create.object" [])
  | "class", [c] => know (fun k => { k with classes := k.classes.insert c c }); return some c
  | "prototype of the class", [c] =>
    let some c := known.classes[c]? | throw "a class that is not seen to be made here"
    return some (← gives "dynamic" "prop.get" [c] { key := some (Str.of "prototype") })
  | "super constructor", [_] => return some (← gives "dynamic" "super.base" args)
  | "private name", _ => return some (← gives "dynamic" "private.new" args)
  | "name", [f, k, before] => do
    let namer ← gives "dynamic" "global.get" [] { key := some (Str.of "__bronze_name_function") }
    let none_ ← undefined
    return some (← gives "dynamic" "call.dynamic" ([namer, none_, f, k] ++ if known.text before = some #[] then [] else [before]))
  | "class method", [o, k, f] => member true "method" o k f; return none
  | "class get", [o, k, f] => member true "get" o k f; return none
  | "class set", [o, k, f] => member true "set" o k f; return none
  | _, _ => if name.startsWith "object " then return some (← gives "dynamic" "object.literal" args { key := some (Str.of name) }) else throw s!"`{name}`"

/-- The record so many out from one, as far as those are made here -/
def Known.record (k : Known) : Nat → Nat → Nat × Nat
  | e, 0 => (e, 0)
  | e, up + 1 => match k.parents[e]? with
    | some p => k.record p up
    | none => (e, up + 1)

/-- The value of a register. What a function is called on, 2, is given only to one that uses it. -/
def value (a : Nat) : M Nat := do
  let known := (← get).known
  match known.values[a]? with
  | some v => return v
  | none => if known.nothing.contains a then undefined else throw s!"a value that nothing gives, {a}"

def operation (extends_ : Nat → Bool) (this : Option Nat) (d : Nat) (o : Op) (args : List Nat) : M (Option Nat) := do
  let known := (← get).known
  -- A class that extends another is made where that is known: the two are one instruction after the other.
  match o, args with
  | .host (.other "what a class extends"), _ => return some (← undefined)
  | .host (.plain "class extending"), [c, base, _] => match known.waiting[c]? with
    | none => throw "a class that is not made just before"
    | some (g, e) => do
      let r ← gives "dynamic" "create.func" [e] { slot := g }
      does "class.extend" [r, ← value base]
      know fun k => { k with classes := k.classes.insert r r }
      return some r
  | .host (.closure g), e :: _ =>
    if extends_ g then
      let e ← value e
      know fun k => { k with waiting := k.waiting.insert d (g, e) }
      return none
  | _, _ => pure ()
  let args ← match o with
    | .host (.closure _) => (args.take 1).mapM value
    | _ => args.mapM value
  let isFalse (type op : String) (args : List Nat) : M (Option Nat) := do
    let a ← gives type op args
    return some (← boxes "bool" "cmp.eq" [a, ← gives "bool" "const.bool" []])
  match o, args with
  | .bin .ne, _ => isFalse "bool" "loose.eq" args
  | .bin .sne, _ => isFalse "bool" "strict.eq" args
  | .un .not, [a] => return some (← boxes "bool" "cmp.eq" [← bare "bool" a, ← gives "bool" "const.bool" []])
  | .bin b, _ => let (op, isBool) := binary b; if isBool then return some (← boxes "bool" op args) else return some (← gives "dynamic" op args)
  | .un .neg, _ => return some (← gives "dynamic" "neg" args)
  | .un .bnot, _ => return some (← gives "dynamic" "bitnot" args)
  | .un .typeOf, _ => return some (← gives "dynamic" "typeof" args)
  | .un .pos, _ => return some (← boxes "f64" "unbox" args)
  | .un .void, _ => return some (← undefined)
  | .truthy, [a] => do
    let b ← bare "bool" a
    return some (← gives "dynamic" "box" [b] { boxed := "bool" })
  | .nullish, _ => return some (← boxes "bool" "is.nullish" args)
  | .isUndef, [a] => return some (← boxes "bool" "strict.eq" [a, ← undefined])
  | .isObject, _ => return some (← boxes "bool" "is.object" args)
  | .toNumeric, _ => return some (← gives "dynamic" "to.numeric" args)
  | .step up, _ => return some (← gives "dynamic" "numeric.step" args { integer := if up then 1 else -1 })
  | .toStr, _ => return some (← gives "dynamic" "to.string" args)
  | .concat, _ => return some (← gives "dynamic" "concat.n" args)
  | .toKey, [k] => if known.late then return some k else helper "bronze_to_property_key" args
  | .toKey, _ => return some (← gives "dynamic" "to.property_key" args)
  | .raise k message, _ => helper "bronze_raise" [← gives "i32" "const.i32" [] { integer := kind k }, ← constant (.str (Str.of message))]
  | .host (.get key), _ => return some (← gives "dynamic" "prop.get" args { key })
  | .host .getAt, _ => return some (← gives "dynamic" "elem.get" args)
  -- What an assignment gives is what it writes.
  | .host (.set key strict), _ => does "prop.set" args { key, integer := if strict then 1 else 0 }; return args.getLast?
  | .host (.setAt strict), _ => does "elem.set" args { integer := if strict then 1 else 0 }; return args.getLast?
  | .host .thisOf, _ => helper "bronze_sloppy_this" args
  | .host .call, _ => return some (← gives "dynamic" "call.dynamic" args)
  | .host .new, _ => return some (← gives "dynamic" "new" args)
  -- The compiler's own functions are no properties of the global object.
  | .host (.global x), _ =>
    return some (← gives "dynamic" (if x.startsWith "__bronze_" then "global.get" else "name.resolve") [] { key := some (Str.of x) })
  | .host (.typeofGlobal x), _ => return some (← gives "dynamic" "name.resolve" [] { key := some (Str.of x), integer := 1 })
  | .host (.setGlobal x strict), [v] => do
    let name ← constant (.str (Str.of x))
    helper "bronze_put_unresolved" [name, v, ← gives "bool" "const.bool" [] { integer := if strict then 1 else 0 }] "void"
  | .host (.closure g), [e] => return some (← gives "dynamic" "create.func" [e] { slot := g })
  | .host (.other name), _ => other this name args
  | .host (.plain name), _ => plain name args
  | _, _ => throw s!"the operation {repr o}"
where
  kind : ErrorKind → Int
    | .type => 0 | .reference => 1 | .range => 2 | .syntax => 3

def ins (extends_ : Nat → Bool) (this : Option Nat) (x : Il.Ins) : M Unit := do
  let is (d : Nat) (r : Nat) : M Unit := know fun k => { k with values := k.values.insert d r }
  match x with
  | .const d v => is d (← constant v)
  | .move d a => is d (← value a)
  | .op d o args => match ← operation extends_ this d o args with
    | some r => is d r
    | none => know fun k => if k.waiting.contains d then k else { k with nothing := k.nothing.insert d }
  | .envCreate d p n => do
    let p ← value p
    let r ← gives "dynamic" "env.create" [p] { integer := n }
    know fun k => { k with parents := k.parents.insert r p }
    is d r
  | .envGet d e depth slot name => do
    let e ← value e
    let r ← match name with
      | none => gives "dynamic" "env.get" [e] { depth, slot }
      | some x => gives "dynamic" "env.get.tdz" [e] { depth, slot, key := some (Str.of x) }
    if let some x := name then know fun k => { k with names := k.names.insert r (Str.of x) }
    is d r
    know fun k => match k.record e depth with
      | (e, 0) => match k.slots[(e, slot)]? with
        | some c => { k with classes := k.classes.insert r c }
        | none => k
      | _ => k
  | .envSet e depth slot a => do
    let (e, a) := (← value e, ← value a)
    does "env.set" [e, a] { depth, slot }
    know fun k => match k.record e depth with
      | (e, 0) => { k with slots := match k.classes[a]? with
          | some c => k.slots.insert (e, slot) c
          | none => k.slots.erase (e, slot) }
      | _ => k
  | .envBlank e depth slot => does "env.init.tdz" [← value e] { depth, slot }
  | .envUp .. => throw "a record by itself"
  | .take d => is d (← gives "dynamic" "exc.take" [])

/-- The registers that an instruction reads, but for the key of a method that it defines, and that one -/
def reads : Il.Ins → List Nat × Option Nat
  | .op _ (.host (.plain how)) [o, k, f] | .op _ (.host (.other how)) [o, k, f] =>
    if ["class method", "class get", "class set", "getter", "setter"].contains how then ([o, f], some k) else ([o, k, f], none)
  | .op _ _ args => (args, none)
  | .envSet e _ _ a => ([e, a], none)
  | .move _ a => ([a], none)
  | .envCreate _ a _ | .envGet _ a .. | .envUp _ a _ | .envBlank a .. => ([a], none)
  | .const .. | .take _ => ([], none)

def gives? : Il.Ins → Option Nat
  | .op d .. | .move d _ | .envCreate d .. | .envGet d .. | .envUp d .. | .const d _ | .take d => some d
  | .envSet .. | .envBlank .. => none

/-- Whether what is in `d` is only the key of a method that is defined in what follows -/
def onlyDefines (d : Nat) (found : Bool) : List Il.Ins → Bool
  | [] => found
  | x :: rest =>
    let (others, key) := reads x
    if others.contains d then false
    else if gives? x = some d then found || key = some d
    else onlyDefines d (found || key = some d) rest

/-- The instructions of a block -/
def inTurn (extends_ : Nat → Bool) (this : Option Nat) : List Il.Ins → M Unit
  | [] => pure ()
  | x :: rest => do
    let late := match x with
      | .op d .toKey _ => onlyDefines d false rest
      | _ => false
    know fun k => { k with late }
    ins extends_ this x
    inTurn extends_ this rest

/-- The end of a block -/
def last (isTop : Bool) : Il.Last → M Unit
  | .jump t => do put (shown "jump" "void" none [] {} s!"{← to t} none")
  | .br c yes no => do
    let c ← match c with
      | .truthy a => bare "bool" (← value a)
      | .nullish a => gives "bool" "is.nullish" [← value a]
      | .same a b => gives "bool" "strict.eq" [← value a, ← value b]
    put (shown "br" "void" none [c] {} s!"{← to yes} {← to no}")
  | .ret a => do if isTop then does "ret" [] else put (shown "ret" "dynamic" none [← value a])
  | .thr a => do does "throw" [← value a]
  | .none => throw "a block without an end"
where
  to (t : Il.Target) : M String := return s!"({" ".intercalate ((t.block :: (← t.args.mapM value)).map toString)})"

/-- A function, as one that is given its scope: `(scope <`this`> <parameters> <values> (<block> ...))`. The top level is given none, nor is its
body, if it has one; `isLast` is one that gives nothing, which is the top level that has no body. -/
def function (extends_ adopts : Nat → Bool) (g : Nat) (this isTop isLast : Bool) (f : Il.Func) : Except String String := do
  let n := f.params.length - 3
  let first := (if isTop then 0 else 1) + (if this then 1 else 0)
  let given := (List.range n).map fun i => (i + 3, first + i)
  let given := if isTop then given else (0, 0) :: given
  let given := if this then (2, first - 1) :: given else given
  let mut blocks : Std.HashMap Nat String := {}
  let mut todo : List (Nat × Known) := [(0, { values := .ofList given })]
  let mut next := first + n
  let mut seen : Std.HashSet Nat := {0}
  repeat
    let (b, known) :: rest := todo | break
    todo := rest
    let some block := f.blocks[b]? | throw "no block"
    let known := if block.params.isEmpty then known else { values := .ofList (given.filter (·.1 < 2)) }
    let params := (List.range block.params.length).map (· + next)
    next := next + params.length
    let known := { known with values := (block.params.zip params).foldl (fun m (r, v) => m.insert r v) known.values }
    let write : M Unit := do
      match block.body.toList with
      -- What starts the function's body is one instruction with that.
      | [.op _ (.host (.closure body)) _, .op d (.host (.other how)) (_ :: args)] =>
        match ["start generator", "start async", "start async-generator"].idxOf? how with
        | some kind => do
          let r ← gives "dynamic" "coro.start" ((if isTop then [] else [0]) ++ (← args.mapM value)) { integer := kind, slot := body }
          know fun k => { k with values := k.values.insert d r }
        | none => inTurn extends_ (if this then some (first - 1) else none) block.body.toList
      | is => inTurn extends_ (if this then some (first - 1) else none) is
      -- The object that a call of a generator function gives has the prototype of that, which is in the record it was made in.
      match block.last with
      | .ret a =>
        if adopts g then
          let r ← helper "bronze_generator_adopt" [← value a, ← gives "dynamic" "env.get" [0]]
          if let some r := r then put (shown "ret" "dynamic" none [r])
        else last isLast block.last
      | l => last isLast l
    let ((), w) ← write.run { next, known }
    next := w.next
    let handler := match block.handler with
      | some h => toString h
      | none => "none"
    blocks := blocks.insert b (s!"\n  ({handler} ({" ".intercalate (params.map toString)}) (" ++ "\n    ".intercalate ("" :: w.out.toList) ++ "))")
    let ways := match block.last with
      | .jump t => [t.block]
      | .br _ yes no => [yes.block, no.block]
      | _ => []
    -- Where a throw goes, there is what there was before the block.
    for (b, known) in ways.map (·, w.known) ++ block.handler.toList.map (·, known) do
      if !seen.contains b then
        seen := seen.insert b
        todo := (b, known) :: todo
  let mut out := s!"({if isTop then "none" else "scope"} {if this then "this" else "none"} {first + n} {next} ("
  for b in List.range f.blocks.size do
    let some block := blocks[b]? | throw "a block that nothing goes to"
    out := out ++ block
  return out ++ "))"

/-- Every function of a program, `(lowered <which> <function>)` for each. The numbers are those that bronze gave them. -/
def program (p : Read.Program) (all : List (Nat × Simple.Lowered)) : Except String String := do
  let extends_ (g : Nat) : Bool := (p.ones[g]?).any (·.extending == some true)
  let mut out := ""
  for (i, l) in all do
    let some o := p.ones[i]? | throw "no function"
    let c ← o.code
    let isLast := o.top && o.maker.isNone && !(c.all.any (·.op = "coro.start"))
    let text ← match function extends_ p.generator i c.this o.top isLast l.code with
      | .ok text => pure text
      | .error why => throw s!"{o.name}: {why}"
    out := out ++ s!"(lowered {i} {text})\n"
  return out

end Js.Write

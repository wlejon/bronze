/-
Objects, as ECMA-262 has them: property descriptors (6.2.6), the internal
methods of ordinary objects (10.1), and those of arrays (10.4.2), String objects
(10.4.3) and arguments objects (10.4.4); and the `Host` that they make.

What is shown of a function holds for every host, so nothing shown rests on this
one. It is here so that whole programs run, and the definition is held against
test262.
-/
import Js.Waiting
import Std.Data.HashMap
namespace Js

inductive PropKey where
  | str (s : Str)
  | sym (id : Nat)
  deriving DecidableEq, Repr, Hashable, Inhabited

def key (s : String) : PropKey := .str (Str.of s)

def PropKey.value : PropKey → Value
  | .str s => .str s
  | .sym i => .sym i

inductive Slot where
  | data (value : Value) (writable : Bool)
  | accessor (get set : Value)
  deriving Repr, Inhabited

structure Property where
  slot : Slot
  enumerable : Bool
  configurable : Bool
  deriving Repr, Inhabited

/-- 6.2.6 The Property Descriptor: what is not said is `none`. -/
structure Desc where
  value : Option Value := none
  get : Option Value := none
  set : Option Value := none
  writable : Option Bool := none
  enumerable : Option Bool := none
  configurable : Option Bool := none

def Desc.isAccessor (d : Desc) : Bool := d.get.isSome || d.set.isSome
def Desc.isData (d : Desc) : Bool := d.value.isSome || d.writable.isSome
def Desc.all (v : Value) (writable enumerable configurable : Bool) : Desc :=
  { value := some v, writable := some writable, enumerable := some enumerable, configurable := some configurable }

/-- 6.2.6.4, the descriptor of a property there is -/
def Property.desc (p : Property) : Desc := match p.slot with
  | .data v w => { value := some v, writable := some w, enumerable := some p.enumerable, configurable := some p.configurable }
  | .accessor g s => { get := some g, set := some s, enumerable := some p.enumerable, configurable := some p.configurable }

inductive Kind where
  | ordinary
  | array
  | error
  | prim (v : Value)                                   -- a Boolean, Number, String, Symbol or BigInt object
  | closure (code : Nat) (scope : Value)               -- 10.2
  | native (name : String) (constructs : Bool)         -- 10.3
  | bound (target this : Value) (args : List Value)    -- 10.4.1
  | arguments (record : Nat) (map : List (Str × String))  -- 10.4.4; the elements that are still a parameter's
  | arrayIterator (of : Value) (at_ : Nat)             -- 23.1.5
  | keys (of : Value) (left : Option (List PropKey)) (seen : List Str)  -- what `for`-`in` goes through (14.7.5.10); no code sees it
  | partly (name : String) (args : List Value)     -- a built-in function that has values of its own, which come before its arguments
  | promise (state : PromiseState) (reactions : List Reaction)  -- 27.2.6
  | coroutine (i : Nat)                              -- a generator or an async generator, by the place of its body
  | fromSync (iterator next : Value)                 -- 27.1.6
  | returning (v : Value)                            -- what a generator's body is made to return with is thrown in it as this; no code sees it
  deriving Repr, Inhabited

def Kind.callable : Kind → Bool
  | .closure .. | .native .. | .bound .. | .partly .. => true
  | _ => false

/-- 6.2.10 A Private Element -/
inductive Private where
  | field (v : Value)
  | method (f : Value)
  | accessor (get set : Value)
  deriving Repr, Inhabited

structure Obj where
  kind : Kind
  proto : Value
  extensible : Bool := true
  privates : List (Nat × Private) := []                -- by the Symbol that stands for the name (6.2.12)
  elements : Option Value := none                      -- of a class: the function that gives an instance its private methods and fields
  props : Std.HashMap PropKey (Nat × Property) := {}   -- each with a number that tells which was made first
  next : Nat := 0
  deriving Inhabited

inductive FnKind where
  | normal | arrow | method
  | base | derived          -- the constructor of a class, without `extends` and with it
  deriving DecidableEq, Repr, Inhabited

/-- A function of a program, as its syntax says it is made -/
structure Def where
  fn : Fn
  kind : FnKind
  name : Str
  own : Bool                -- its name is bound in a scope of its own (15.2.5)
  rest : Option String
  usesArguments : Bool
  length : Nat              -- 15.1.5 ExpectedArgumentCount
  simple : Bool             -- 15.1.3 IsSimpleParameterList
  suspends : Option CoKind  -- a generator or an async function
  deriving Inhabited

structure World where
  objects : Array Obj
  symbols : Array (Option Str)
  code : Array (Array Def)          -- of each script
  templates : Std.HashMap String Value := {}   -- 13.2.8.4, the [[TemplateMap]]
  promise : Value := .undef         -- %Promise%
  coroutines : Array Coroutine := #[]
  jobs : Array Job := #[]
  printed : Array String := #[]
  /-- What the program needed that is not here: what it does then says nothing. -/
  missing : Option String := none

/-- Of a function's number, the script and which it is there -/
def perScript : Nat := 65536

def World.definition (w : World) (i : Nat) : Def := (w.code.getD (i / perScript) #[]).getD (i % perScript) default

abbrev H := M (State World)

/-- [[Call]] and [[Construct]] of what can be called -/
structure Calls where
  call : Value → Value → List Value → H Value
  construct : Value → List Value → Value → H Value

/-! The objects every realm has, by their places -/
namespace Id
def global := 0
def object := 1
def function := 2
def array := 3
def string := 4
def number := 5
def boolean := 6
def symbol := 7
def bigint := 8
def error := 9
def typeError := 10
def referenceError := 11
def rangeError := 12
def syntaxError := 13
def evalError := 14
def uriError := 15
def math := 16
def throwTypeError := 17
def iterator := 18
def arrayIterator := 19
def stringIterator := 20
def promise := 21
def generator := 22
def asyncIterator := 23
def asyncGenerator := 24
def asyncFromSync := 25
def generatorFunction := 26
def asyncGeneratorFunction := 27
def asyncFunction := 28
def suppressedError := 29
def count := 30
end Id

/-! The well-known Symbols (6.1.5.1), by their places -/
namespace Sym
def names := #["Symbol.iterator", "Symbol.hasInstance", "Symbol.toPrimitive", "Symbol.toStringTag", "Symbol.unscopables",
  "Symbol.isConcatSpreadable", "Symbol.species", "Symbol.asyncIterator", "Symbol.match", "Symbol.matchAll", "Symbol.replace",
  "Symbol.search", "Symbol.split", "Symbol.dispose", "Symbol.asyncDispose"]
def iterator := 0
def hasInstance := 1
def toPrimitive := 2
def toStringTag := 3
def unscopables := 4
def isConcatSpreadable := 5
def species := 6
def asyncIterator := 7
def dispose := 13
def asyncDispose := 14
end Sym

def fromWorld {α : Type} (f : World → α) : H α := fun s => some (.ok (f s.world), s)
def change (f : World → World) : H Unit := fun s => some (.ok (), { s with world := f s.world })

/-- What is needed is not here. -/
def unknown {α : Type} (what : String) : H α := fun s =>
  some (.thr .undef, { s with world := { s.world with missing := s.world.missing.or (some what) } })

def objectAt (id : Nat) : H Obj := fromWorld fun w => w.objects.getD id default
def changeObject (id : Nat) (f : Obj → Obj) : H Unit := change fun w => { w with objects := w.objects.modify id f }

def allocate (o : Obj) : H Value := fun s =>
  some (.ok (.obj s.world.objects.size o.kind.callable), { s with world := { s.world with objects := s.world.objects.push o } })

def idOf : Value → Nat
  | .obj id _ => id
  | _ => 0

def Value.isObj (v : Value) : Bool := v.tag == .obj
def Value.isCallable : Value → Bool
  | .obj _ c => c
  | _ => false

def Obj.put (o : Obj) (k : PropKey) (p : Property) : Obj :=
  match o.props[k]? with
  | some (n, _) => { o with props := o.props.insert k (n, p) }
  | none => { o with props := o.props.insert k (o.next, p), next := o.next + 1 }

/-- One that can be written and deleted, and is not enumerable, as those of built-in objects are (18) -/
def Obj.hidden (o : Obj) (k : PropKey) (v : Value) : Obj := o.put k ⟨.data v true, false, true⟩

def newObject (proto : Nat := Id.object) (kind : Kind := .ordinary) : H Value := allocate { kind, proto := .obj proto (proto == Id.function) }

def errorPrototype : ErrorKind → Nat
  | .type => Id.typeError
  | .reference => Id.referenceError
  | .range => Id.rangeError
  | .syntax => Id.syntaxError

def newError (k : ErrorKind) (message : String) (s : State World) : Value × State World :=
  let o : Obj := { kind := .error, proto := .obj (errorPrototype k) false }
  (.obj s.world.objects.size false, { s with world := { s.world with objects := s.world.objects.push (o.hidden (key "message") (text message)) } })

def raise {α : Type} (k : ErrorKind) (message : String) : H α := fun s =>
  let (e, s) := newError k message s
  some (.thr e, s)

/-- 6.1.7, an array index: what it is a text of -/
def arrayIndex (s : Str) : Option Nat :=
  if s.size > 0 && s.size ≤ 10 && s.all (fun u => 48 ≤ u && u ≤ 57) && (s.size = 1 || s[0]? != some 48) then
    let n := s.foldl (fun n u => n * 10 + (u.toNat - 48)) 0
    if n < 2 ^ 32 - 1 then some n else none
  else none

def indexKey (i : Nat) : PropKey := key (toString i)

/-- 7.2.10 SameValue -/
def sameValue : Value → Value → Bool
  | .num a, .num b => (a.isNaN && b.isNaN) || a == b
  | a, b => a == b

/-! ## The internal methods -/

/-- 10.1.5, 10.4.3.1, 10.4.4.1 [[GetOwnProperty]] -/
def getOwn (id : Nat) (k : PropKey) : H (Option Property) := fun s =>
  let o := s.world.objects.getD id default
  let p := match o.props[k]?, o.kind, k with
    | some (_, p), .arguments a map, .str t => match map.lookup t, p.slot with
      | some x, .data v w => some { p with slot := .data (((s.cell a (.name x)).bind (·.value)).getD v) w }
      | _, _ => some p
    | some (_, p), _, _ => some p
    | none, .prim (.str t), .str i => (arrayIndex i).bind (t[·]?) |>.map fun u => ⟨.data (.str #[u]) false, true, false⟩
    | none, _, _ => none
  some (.ok p, s)

/-- 10.1.6.3 ValidateAndApplyPropertyDescriptor: what the property is then, or `none` where it may not be so -/
def applied (current : Option Property) (extensible : Bool) (d : Desc) : Option Property :=
  let fresh : Slot := if d.isAccessor then .accessor (d.get.getD .undef) (d.set.getD .undef) else .data (d.value.getD .undef) (d.writable.getD false)
  match current with
  | none => if extensible then some ⟨fresh, d.enumerable.getD false, d.configurable.getD false⟩ else none
  | some c =>
    let differs (given : Option Value) (v : Value) : Bool := match given with
      | some g => !sameValue g v
      | none => false
    let refused := !c.configurable && (d.configurable == some true || d.enumerable == some (!c.enumerable) || match c.slot with
      | .data v w => d.isAccessor || (!w && (d.writable == some true || differs d.value v))
      | .accessor g s => d.isData || differs d.get g || differs d.set s)
    if refused then none else
    let slot := match c.slot with
      | .data v w => if d.isAccessor then fresh else .data (d.value.getD v) (d.writable.getD w)
      | .accessor g s => if d.isData then fresh else .accessor (d.get.getD g) (d.set.getD s)
    some ⟨slot, d.enumerable.getD c.enumerable, d.configurable.getD c.configurable⟩

/-- 10.1.6.1 OrdinaryDefineOwnProperty -/
def ordinaryDefine (id : Nat) (k : PropKey) (d : Desc) : H Bool := do
  let current ← getOwn id k
  let extensible := (← objectAt id).extensible
  let itself := current.isSome && !(← objectAt id).props.contains k    -- an element of a String object's (10.4.3.2)
  match applied current extensible d with
  | none => return false
  | some p =>
    if !itself then changeObject id (·.put k p)
    return true

/-- The element is no parameter's any more. -/
def unmap (id : Nat) (t : Str) : H Unit := changeObject id fun o => match o.kind with
  | .arguments a map => { o with kind := .arguments a (map.filter (·.1 != t)) }
  | _ => o

/-- 10.1.10.1 OrdinaryDelete, 10.4.4.5 -/
def deleteOwn (id : Nat) (k : PropKey) : H Bool := do
  match ← getOwn id k with
  | none => return true
  | some p =>
    if !p.configurable then return false
    changeObject id fun o => { o with props := o.props.erase k }
    if let .str t := k then unmap id t
    return true

/-- 10.1.11.1 OrdinaryOwnPropertyKeys, 10.4.3.3 -/
def ownKeys (id : Nat) : H (List PropKey) := do
  let o ← objectAt id
  let all := o.props.toArray.qsort (fun a b => a.2.1 < b.2.1) |>.toList.map (·.1)
  let indices := (all.filterMap fun
    | .str s => arrayIndex s
    | _ => none).toArray.qsort (· < ·) |>.toList
  let own := match o.kind with
    | .prim (.str s) => List.range s.size
    | _ => []
  let texts := all.filter fun
    | .str s => (arrayIndex s).isNone
    | _ => false
  let symbols := all.filter fun
    | .sym _ => true
    | _ => false
  return (own ++ indices).map indexKey ++ texts ++ symbols

/-- 10.1.2.1 OrdinarySetPrototypeOf, 10.4.7 -/
def setPrototype (id : Nat) (proto : Value) : H Bool := do
  let o ← objectAt id
  if o.proto == proto then return true
  if !o.extensible || id == Id.object then return false
  let mut p := proto
  for _ in List.range ((← fromWorld (·.objects.size)) + 1) do
    if !p.isObj then break
    if idOf p == id then return false
    p := (← objectAt (idOf p)).proto
  changeObject id fun o => { o with proto }
  return true

/-- What the standard's objects have and those here do not, by name: whoever looks for one of these and finds none has asked for more than there is. -/
def notHere : Std.HashSet String := Std.HashSet.ofList [
  "Proxy", "Reflect", "Map", "Set", "WeakMap", "WeakSet", "WeakRef", "FinalizationRegistry", "Date", "RegExp", "JSON", "Atomics",
  "ArrayBuffer", "SharedArrayBuffer", "DataView", "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array", "Int32Array",
  "Uint32Array", "Float16Array", "Float32Array", "Float64Array", "BigInt64Array", "BigUint64Array", "AggregateError", "Iterator", "Intl",
  "eval", "parseFloat", "decodeURI", "decodeURIComponent", "encodeURI", "encodeURIComponent", "escape", "unescape", "$262", "Function",
  "DisposableStack", "AsyncDisposableStack", "setTimeout", "finally", "allSettled", "any", "race", "try", "withResolvers",
  "fromEntries", "groupBy", "hasOwn", "of", "from", "fromAsync", "raw", "fromCodePoint", "for", "keyFor",
  "every", "some", "filter", "reduce", "reduceRight", "sort", "splice", "unshift", "shift", "reverse", "fill", "find", "findIndex", "findLast",
  "findLastIndex", "includes", "lastIndexOf", "flat", "flatMap", "copyWithin", "entries", "keys", "at", "with", "toSorted", "toReversed", "toSpliced",
  "match", "matchAll", "replace", "replaceAll", "search", "split", "substr", "concat", "startsWith", "endsWith", "repeat", "padStart", "padEnd",
  "trim", "trimStart", "trimEnd", "toLowerCase", "toUpperCase", "toLocaleLowerCase", "toLocaleUpperCase", "localeCompare", "normalize", "codePointAt",
  "isWellFormed", "toWellFormed", "toFixed", "toPrecision", "toExponential", "asIntN", "asUintN",
  "isInteger", "isSafeInteger", "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "exp", "log", "log2", "log10", "random", "imul", "clz32",
  "fround", "hypot", "cbrt", "sinh", "cosh", "tanh", "asinh", "acosh", "atanh", "expm1", "log1p",
  "__defineGetter__", "__defineSetter__", "__lookupGetter__", "__lookupSetter__", "captureStackTrace", "isError"]

/-- 10.1.8.1 OrdinaryGet -/
def getProp (c : Calls) (start : Nat) (k : PropKey) (receiver : Value) : H Value := do
  go ((← fromWorld (·.objects.size)) + 1) start false
where
  go : Nat → Nat → Bool → H Value
    | 0, _, _ => pure .undef
    | n + 1, id, past => do
      match ← getOwn id k with
      | some ⟨.data v _, _, _⟩ => return v
      | some ⟨.accessor g _, _, _⟩ => if g == .undef then return .undef else c.call g receiver []
      | none =>
        let past := past || (id < Id.count && id != Id.object && id != Id.function) || (id == start && match (← objectAt id).kind with
          | .native .. => true
          | _ => false)
        match (← objectAt id).proto with
        | .obj up _ => go n up past
        | _ =>
          if let .str s := k then if (past || s.shown.startsWith "__") && notHere.contains s.shown then unknown s.shown
          return .undef

/-- 10.1.7.1 OrdinaryHasProperty -/
def hasProp (start : Nat) (k : PropKey) : H Bool := do
  go ((← fromWorld (·.objects.size)) + 1) start
where
  go : Nat → Nat → H Bool
    | 0, _ => pure false
    | n + 1, id => do
      if (← getOwn id k).isSome then return true
      match (← objectAt id).proto with
      | .obj up _ => go n up
      | _ => return false

section
variable (c : Calls)

/-- The prototype of the object a value that is none is taken for (7.1.18) -/
def primitivePrototype : Value → Option Nat
  | .bool _ => some Id.boolean
  | .num _ => some Id.number
  | .str _ => some Id.string
  | .sym _ => some Id.symbol
  | .big _ => some Id.bigint
  | _ => none

/-- 7.3.3 GetV -/
def getV (v : Value) (k : PropKey) : H Value :=
  match v with
  | .obj id _ => getProp c id k v
  | v => match primitivePrototype v with
    | none => raise .type "Cannot read a property of undefined or null"
    | some proto => match v, k with
      | .str s, .str t =>
        if t == Str.of "length" then pure (.num (Num.ofNat s.size)) else
        match (arrayIndex t).bind (s[·]?) with
        | some u => pure (.str #[u])
        | none => getProp c proto k v
      | _, _ => getProp c proto k v

/-- 7.3.11 GetMethod -/
def getMethod (v : Value) (k : PropKey) : H Value := do
  let f ← getV c v k
  if isNullish f then return .undef
  if !f.isCallable then raise .type "What should be a method is not a function"
  return f

/-- 7.1.1 ToPrimitive of an object, 7.1.1.1 OrdinaryToPrimitive -/
def objectToPrimitive (v : Value) (hint : Hint) : H Value := do
  let exotic ← getMethod c v (.sym Sym.toPrimitive)
  if exotic != .undef then
    let r ← c.call exotic v [text (match hint with | .default => "default" | .number => "number" | .string => "string")]
    if r.isObj then raise .type "Cannot convert object to primitive value"
    return r
  let order := if hint = .string then ["toString", "valueOf"] else ["valueOf", "toString"]
  for name in order do
    let f ← getV c v (key name)
    if f.isCallable then
      let r ← c.call f v []
      if !r.isObj then return r
  raise .type "Cannot convert object to primitive value"

/-- 7.3.21 OrdinaryHasInstance; that of a bound function's target is asked for with `again`. -/
def ordinaryHasInstance (again : Value → Value → H Bool) (f v : Value) : H Bool := do
  if !f.isCallable then return false
  if let .bound target _ _ := (← objectAt (idOf f)).kind then return ← again v target
  if !v.isObj then return false
  let p ← getProp c (idOf f) (key "prototype") f
  if !p.isObj then raise .type "Function has non-object prototype in instanceof check"
  let mut o := (← objectAt (idOf v)).proto
  for _ in List.range ((← fromWorld (·.objects.size)) + 1) do
    if !o.isObj then return false
    if o == p then return true
    o := (← objectAt (idOf o)).proto
  return false

/-- 13.10.2 InstanceofOperator, of an object -/
def instanceOf : Nat → Value → Value → H Bool
  | 0, _, _ => fun _ => none
  | n + 1, v, target => do
    let handler ← getMethod c target (.sym Sym.hasInstance)
    if handler != .undef then return toBoolean (← c.call handler target [v])
    if !target.isCallable then raise .type "Right-hand side of 'instanceof' is not callable"
    ordinaryHasInstance c (instanceOf n) target v

/-- As ToPrimitive is asked for: what gives an object gives nothing. -/
def noObject (m : H Value) : H Value := fun s =>
  match m s with
  | some (.ok v, s) => if v.tag = .obj then none else some (.ok v, s)
  | r => r

/-- The host's conversions, which all else here goes by -/
def conversions : Host (State World) where
  toPrimitive v hint := noObject (objectToPrimitive c v hint)
  primitive v hint s r s' e := by
    unfold noObject at e
    split at e
    · split at e
      · cases e
      · cases e; assumption
    · next no => exact absurd e (no _ _)
  error := newError
  instanceOf v target := instanceOf c 1000 v target
  has o k := do
    let p ← toPrimitiveKey k
    hasProp (idOf o) p
  perform _ _ := unknown "a step of an object's"
where
  toPrimitiveKey (k : Value) : H PropKey := do
    let p ← if k.isObj then noObject (objectToPrimitive c k .string) else pure k
    match p, keyText p with
    | .sym i, _ => return .sym i
    | _, some s => return .str s
    | _, none => return .str #[]

/-- 7.1.19 ToPropertyKey -/
def toPropKey (k : Value) : H PropKey := conversions.toPrimitiveKey c k

/-- 7.1.18 ToObject -/
def toObject (v : Value) : H Value :=
  match v, primitivePrototype v with
  | .obj .., _ => pure v
  | .str s, some p => allocate (({ kind := .prim v, proto := .obj p false } : Obj).put (key "length") ⟨.data (.num (Num.ofNat s.size)) false, false, false⟩)
  | v, some p => newObject p (.prim v)
  | _, none => raise .type "Cannot convert undefined or null to object"

/-- 10.4.2.4 ArraySetLength -/
def setLength (id : Nat) (d : Desc) : H Bool := do
  let some v := d.value | ordinaryDefine id (key "length") d
  let wanted := (← toNumber (conversions c) v).toUint32
  let given ← toNumber (conversions c) v
  if !(Num.ofUint32 wanted).eq given then raise .range "Invalid array length"
  let d := { d with value := some (.num (Num.ofUint32 wanted)) }
  let some ⟨.data (.num old) writable, _, _⟩ ← getOwn id (key "length") | return false
  if old.truncated ≤ wanted.toNat then return ← ordinaryDefine id (key "length") d
  if !writable then return false
  let stays := d.writable != some false
  if !(← ordinaryDefine id (key "length") { d with writable := some true }) then return false
  let past := ((← objectAt id).props.toList.filterMap fun (k, _) => match k with
    | .str s => (arrayIndex s).filter (· ≥ wanted.toNat)
    | _ => none).toArray.qsort (· > ·)
  for i in past do
    if !(← deleteOwn id (indexKey i)) then
      let _ ← ordinaryDefine id (key "length") { value := some (.num (Num.ofNat (i + 1))), writable := if stays then none else some false }
      return false
  if !stays then let _ ← ordinaryDefine id (key "length") { writable := some false }
  return true

/-- [[DefineOwnProperty]]: 10.1.6, 10.4.2.1, 10.4.4.2 -/
def defineOwn (id : Nat) (k : PropKey) (d : Desc) : H Bool := do
  match (← objectAt id).kind, k with
  | .array, .str s =>
    if s == Str.of "length" then return ← setLength c id d
    let some i := arrayIndex s | ordinaryDefine id k d
    let some ⟨.data (.num length) writable, _, _⟩ ← getOwn id (key "length") | return false
    let grows := length.truncated ≤ i
    if grows && !writable then return false
    if !(← ordinaryDefine id k d) then return false
    if grows then let _ ← ordinaryDefine id (key "length") { value := some (.num (Num.ofNat (i + 1))) }
    return true
  | .arguments a map, .str s =>
    if !(← ordinaryDefine id k d) then return false
    if let some x := map.lookup s then
      if let some v := d.value then
        if !d.isAccessor then fun st => some (.ok (), st.put a (.name x) v)
      if d.isAccessor || d.writable == some false then unmap id s
    return true
  | _, _ => ordinaryDefine id k d

/-- 7.3.5 CreateDataProperty -/
def createData (id : Nat) (k : PropKey) (v : Value) : H Bool := defineOwn c id k (.all v true true true)

/-- 7.3.7 -/
def createDataOrThrow (o : Value) (k : PropKey) (v : Value) : H Unit := do
  if !(← createData c (idOf o) k v) then raise .type "Cannot define property, object is not extensible"

/-- 10.1.9.2 OrdinarySetWithOwnDescriptor -/
def setProp (start : Nat) (k : PropKey) (v receiver : Value) : H Bool := do
  go ((← fromWorld (·.objects.size)) + 1) start
where
  write : H Bool := do
    if !receiver.isObj then return false
    match ← getOwn (idOf receiver) k with
    | some ⟨.accessor .., _, _⟩ => return false
    | some ⟨.data _ writable, _, _⟩ => if writable then defineOwn c (idOf receiver) k { value := some v } else return false
    | none => createData c (idOf receiver) k v
  go : Nat → Nat → H Bool
    | 0, _ => pure false
    | n + 1, id => do
      match ← getOwn id k with
      | some ⟨.data _ writable, _, _⟩ => if writable then write else return false
      | some ⟨.accessor _ s, _, _⟩ =>
        if s == .undef then return false
        let _ ← c.call s receiver [v]
        return true
      | none => match (← objectAt id).proto with
        | .obj up _ => go n up
        | _ => write

/-- 6.2.5.6 PutValue of a property reference -/
def putV (o : Value) (k : PropKey) (v : Value) (strict : Bool) : H Unit := do
  let start := match o with
    | .obj id _ => some id
    | o => primitivePrototype o
  let some start := start | raise .type "Cannot set a property of undefined or null"
  -- A String object's own elements and `length` can not be written.
  let own := match o, k with
    | .str s, .str t => t == Str.of "length" || ((arrayIndex t).bind (s[·]?)).isSome
    | _, _ => false
  let done ← if own then pure false else setProp c start k v o
  if !done && strict then raise .type "Cannot assign to read only property"

/-- 7.3.4 Set, which throws where it fails -/
def setOrThrow (o : Value) (k : PropKey) (v : Value) : H Unit := putV c o k v true

/-- 7.2.4 IsConstructor -/
def isConstructor (v : Value) : H Bool := do
  go ((← fromWorld (·.objects.size)) + 1) v
where
  go : Nat → Value → H Bool
    | 0, _ => pure false
    | n + 1, v => do
      if !v.isCallable then return false
      match (← objectAt (idOf v)).kind with
      | .closure i _ => 
        let d ← fromWorld (·.definition i)
        return !(d.kind matches .arrow | .method) && d.suspends.isNone
      | .native _ constructs => return constructs
      | .bound target _ _ => go n target
      | _ => return false

/-- 23.1.3, the array of values, all its elements there -/
def newArray (items : List Value) : H Value := do
  let o : Obj := { kind := .array, proto := .obj Id.array false }
  let o := o.put (key "length") ⟨.data (.num (Num.ofNat items.length)) true, false, false⟩
  allocate (items.zipIdx.foldl (fun o (v, i) => o.put (indexKey i) ⟨.data v true, true, true⟩) o)

/-- 10.2.9 SetFunctionName -/
def functionName (k : PropKey) (pre : String) : H Str := do
  let s ← match k with
    | .str s => pure s
    | .sym i => do
      let d ← fromWorld fun w => (w.symbols.getD i none)
      pure (match d with
        | some d => Str.of "[" ++ d ++ Str.of "]"
        | none => #[])
  return if pre.isEmpty then s else Str.of (pre ++ " ") ++ s

/-- 10.2.3 OrdinaryFunctionCreate, 10.2.5 MakeConstructor -/
def newClosure (i : Nat) (env : Value) : H Value := do
  let d ← fromWorld (·.definition i)
  let scope ← if d.own then newRecord env [(.name d.name.shown, ⟨none, true⟩)] else pure env
  let proto := match d.suspends with
    | none => Value.obj Id.function true
    | some .generator => .obj Id.generatorFunction false
    | some .async => .obj Id.asyncFunction false
    | some .asyncGenerator => .obj Id.asyncGeneratorFunction false
  let o : Obj := { kind := .closure i scope, proto }
  let o := o.put (key "length") ⟨.data (.num (Num.ofNat d.length)) false, false, true⟩
  let f ← allocate (o.put (key "name") ⟨.data (.str d.name) false, false, true⟩)
  if d.own then initBinding scope d.name.shown f
  if let some k := d.suspends then
    if k != .async then
      let p ← newObject (if k = .generator then Id.generator else Id.asyncGenerator)
      changeObject (idOf f) (·.put (key "prototype") ⟨.data p true, false, false⟩)
  else if d.kind = .normal then
    let p ← newObject
    changeObject (idOf p) (·.hidden (key "constructor") f)
    changeObject (idOf f) (·.put (key "prototype") ⟨.data p true, false, false⟩)
  return f

/-- 7.4.3 GetIterator, without its `next` -/
def iteratorOf (iterable : Value) : H Value := do
  let method ← getMethod c iterable (.sym Sym.iterator)
  if method == .undef then raise .type "is not iterable"
  let it ← c.call method iterable []
  if !it.isObj then raise .type "Result of the Symbol.iterator method is not an object"
  return it

/-- 7.4.6 IteratorNext -/
def iteratorNext (it next : Value) : H Value := do
  if !next.isCallable then raise .type "next is not a function"
  let r ← c.call next it []
  if !r.isObj then raise .type "Iterator result is not an object"
  return r

/-- The values an iterator has left, each handed to `each` -/
def iterateRest (it next : Value) (each : Value → H Unit) : Nat → H Unit
  | 0 => fun _ => none
  | n + 1 => do
    let r ← iteratorNext c it next
    if toBoolean (← getV c r (key "done")) then return ()
    each (← getV c r (key "value"))
    iterateRest it next each n

/-- 7.4: the values an iterable gives, each handed to `each` -/
def iterate (iterable : Value) (each : Value → H Unit) : H Unit := do
  let it ← iteratorOf c iterable
  iterateRest c it (← getV c it (key "next")) each 1000000

/-- 7.4.11 IteratorClose, of a completion that is no throw -/
def iteratorClose (it : Value) : H Unit := do
  let f ← getMethod c it (key "return")
  if f == .undef then return ()
  if !(← c.call f it []).isObj then raise .type "The iterator's return method did not give an object"

/-- What `m` throws is not thrown on. -/
def quietly (m : H Unit) : H Unit := fun s => match m s with
  | some (.thr _, s) => some (.ok (), s)
  | r => r

def lengthOf (o : Value) : H Nat := do
  let n ← toNumber (conversions c) (← getV c o (key "length"))
  if n.isNaN then return 0
  if n.isInfinite then return if n.isNegative then 0 else 2 ^ 53 - 1
  return min n.truncated.toNat (2 ^ 53 - 1)

/-- What an array no code of the program's has seen is of -/
def itemsOf (a : Value) : H (List Value) := do
  (List.range (← lengthOf c a)).mapM fun i => getV c a (indexKey i)

/-- 7.3.26 CopyDataProperties -/
def copyProperties (to source : Value) (without : List PropKey := []) : H Unit := do
  if isNullish source then return ()
  let from_ ← toObject source
  for k in ← ownKeys (idOf from_) do
    if without.contains k then continue
    if let some p ← getOwn (idOf from_) k then
      if p.enumerable then createDataOrThrow c to k (← getV c from_ k)

def words (s : String) : List String := (s.splitOn " ")

/-- The names in the text of an object made with its properties (Read.lean `objectOf`) -/
partial def keysOf (s : List Char) : List String := match s with
  | [] => []
  | _ =>
    let s := s.dropWhile (· == ' ')
    let n := (String.ofList (s.takeWhile (· != ':'))).toNat?.getD 0
    let rest := (s.dropWhile (· != ':')).drop 1
    let rec take (n : Nat) (s : List Char) (back : List Char) : List Char × List Char := match s with
      | [] => (back.reverse, [])
      | ch :: s' => if n = 0 then (back.reverse, s) else take (n - ch.utf8Size) s' (ch :: back)
    let (k, rest) := take n rest []
    if s.isEmpty then [] else String.ofList k :: keysOf rest

/-- 14.7.5.10: the next key of `for`-`in`, or `undef`. One that is gone by then is not gone through, and one hides those of its name further up. -/
partial def nextKey (id : Nat) : H Value := do
  let .keys of left seen := (← objectAt id).kind | return .undef
  if !of.isObj then return .undef
  let state (of : Value) (left : Option (List PropKey)) (seen : List Str) : H Unit := changeObject id fun o => { o with kind := .keys of left seen }
  match left with
  | none =>
    state of (some (← ownKeys (idOf of))) seen
    nextKey id
  | some [] =>
    state (← objectAt (idOf of)).proto none seen
    nextKey id
  | some (.str s :: rest) =>
    if seen.contains s then
      state of (some rest) seen
      return ← nextKey id
    match ← getOwn (idOf of) (.str s) with
    | some p =>
      state of (some rest) (s :: seen)
      if p.enumerable then return .str s else nextKey id
    | none =>
      state of (some rest) seen
      nextKey id
  | some (_ :: rest) =>
    state of (some rest) seen
    nextKey id

/-! ### Classes and `super` -/

/-- 15.7.14 from step 8 on: the function is the constructor of a class, whose instances have `protoParent`. -/
def newClass (f protoParent : Value) : H Value := do
  let p ← allocate { kind := .ordinary, proto := protoParent }
  changeObject (idOf f) (·.put (key "prototype") ⟨.data p false, false, false⟩)
  changeObject (idOf p) (·.hidden (key "constructor") f)
  return f

/-- 7.3.34 InitializeInstanceElements -/
def initializeElements (o f : Value) : H Unit := do
  if let some g := (← objectAt (idOf f)).elements then let _ ← c.call g o []

def privateOf (o : Value) (x : Nat) : H (Option Private) := do
  if !o.isObj then return none
  return (← objectAt (idOf o)).privates.lookup x

/-- 7.3.27 PrivateFieldAdd, 7.3.28 PrivateMethodOrAccessorAdd -/
def addPrivate (o : Value) (x : Nat) (p : Private) : H Value := do
  if (← privateOf o x).isSome then raise .type "Cannot initialize a private name twice on the same object"
  if !(← objectAt (idOf o)).extensible then unknown "a private name on an object that is not extensible"
  changeObject (idOf o) fun o => { o with privates := (x, p) :: o.privates }
  return .undef

def performClass (name : String) (args : List Value) : H Value := do
  match name, args with
  | "class", [f] => newClass f (.obj Id.object false)
  | "what a class extends", [base] =>                              -- the prototype its instances' has
    if base == .null then return .null
    if !(← isConstructor base) then raise .type "Class extends value is not a constructor or null"
    let p ← getV c base (key "prototype")
    if !p.isObj && p != .null then raise .type "Class extends value does not have a valid prototype property"
    return p
  | "class extending", [f, base, p] =>
    if base != .null then changeObject (idOf f) fun o => { o with proto := base }
    newClass f p
  | "prototype of the class", [f] => getV c f (key "prototype")
  | "class method", [o, k, f] =>
    if !(← defineOwn c (idOf o) (← toPropKey c k) (.all f true false true)) then raise .type "Cannot redefine property"
    return .undef
  | "class get", [o, k, f] =>
    if !(← defineOwn c (idOf o) (← toPropKey c k) { get := some f, enumerable := some false, configurable := some true }) then raise .type "Cannot redefine property"
    return .undef
  | "class set", [o, k, f] =>
    if !(← defineOwn c (idOf o) (← toPropKey c k) { set := some f, enumerable := some false, configurable := some true }) then raise .type "Cannot redefine property"
    return .undef
  | "elements of", [f, g] =>
    changeObject (idOf f) fun o => { o with elements := some g }
    return .undef
  | "initialize elements", [o, f] =>
    initializeElements c o f
    return .undef
  | "private name", [.str s] =>
    let i ← fromWorld (·.symbols.size)
    change fun w => { w with symbols := w.symbols.push (some s) }
    return .sym i
  | "private add", [o, .sym x, v] => addPrivate o x (.field v)
  | "private add method", [o, .sym x, f] => addPrivate o x (.method f)
  | "private add accessor", [o, .sym x, g, s] => addPrivate o x (.accessor g s)
  | "private in", [.sym x, o] =>
    if !o.isObj then raise .type "Cannot use 'in' operator to search for a private name in what is not an object"
    return .bool (← privateOf o x).isSome
  | "private get", [o, .sym x] =>                                  -- 7.3.30
    match ← privateOf o x with
    | none => raise .type "Cannot read a private member of an object whose class did not declare it"
    | some (.field v) | some (.method v) => return v
    | some (.accessor g _) =>
      if g == .undef then raise .type "A private accessor was defined without a getter"
      c.call g o []
  | "private set", [o, .sym x, v] =>                               -- 7.3.31
    match ← privateOf o x with
    | none => raise .type "Cannot write a private member to an object whose class did not declare it"
    | some (.field _) =>
      changeObject (idOf o) fun o => { o with privates := o.privates.map fun (y, p) => if y = x then (y, .field v) else (y, p) }
    | some (.method _) => raise .type "A private method is not writable"
    | some (.accessor _ s) =>
      if s == .undef then raise .type "A private accessor was defined without a setter"
      let _ ← c.call s o [v]
    return v
  | "super constructor", [f] => return (← objectAt (idOf f)).proto
  | "construct", [f, args, newTarget] =>
    if !(← isConstructor f) then raise .type "Super constructor is not a constructor"
    c.construct f (← itemsOf c args) newTarget
  | "super base", [home] => return (← objectAt (idOf home)).proto
  | "super get", [base, this, k] =>
    if isNullish base then raise .type "Cannot read a property of undefined or null"
    getProp c (idOf base) (← toPropKey c k) this
  | "super set", [base, this, k, v] | "super set strict", [base, this, k, v] =>
    if isNullish base then raise .type "Cannot set a property of undefined or null"
    let done ← setProp c (idOf base) (← toPropKey c k) v this
    if !done && name == "super set strict" then raise .type "Cannot assign to read only property"
    return v
  | name, _ => unknown name

/-- 13.2.8.4 GetTemplateObject, made once for each place in the source -/
def templateObject (name : String) (texts : List Value) : H Value := do
  if let some t ← fromWorld (·.templates[name]?) then return t
  let n := texts.length / 2
  let frozen (items : List Value) (more : Obj → Obj) : H Value := do
    let o : Obj := { kind := .array, proto := .obj Id.array false, extensible := false }
    let o := items.zipIdx.foldl (fun o (v, i) => o.put (indexKey i) ⟨.data v false, true, false⟩) o
    allocate (more (o.put (key "length") ⟨.data (.num (Num.ofNat items.length)) false, false, false⟩))
  let raw ← frozen (texts.drop n) id
  let t ← frozen (texts.take n) (·.put (key "raw") ⟨.data raw false, false, false⟩)
  change fun w => { w with templates := w.templates.insert name t }
  return t

def performOther (name : String) (args : List Value) : H Value := do
  match name, args with
  | "iterator", [v] => iteratorOf c v
  | "iterator next", [it, next] => iteratorNext c it next
  | "iterator rest", [it, next] =>
    let a ← newArray []
    iterateRest c it next (fun x => do createDataOrThrow c a (indexKey (← lengthOf c a)) x) 1000000
    return a
  | "close", [it] =>
    iteratorClose c it
    return .undef
  | "enumerate", [v] =>
    let of ← if isNullish v then pure .undef else toObject v
    allocate { kind := .keys of none [], proto := .null }
  | "next key", [ks] => nextKey (idOf ks)
  | "check for a pattern", [v] =>
    if isNullish v then raise .type "Cannot destructure undefined or null"
    return .undef
  | "rest of", [v, taken] =>
    let o ← newObject
    copyProperties c o v (← (← itemsOf c taken).mapM (toPropKey c))
    return o
  | "call with each", [f, this, all] =>
    let all ← itemsOf c all
    if !f.isCallable then raise .type "What is called is not a function"
    c.call f this all
  | "new with each", [f, all] =>
    if !(← isConstructor f) then raise .type "What `new` is used on is not a constructor"
    c.construct f (← itemsOf c all) f
  | "object", [] => newObject
  | "array", items => newArray items
  | "array of length", [.num n] =>
    let a ← newArray []
    let _ ← setLength c (idOf a) { value := some (.num n) }
    return a
  | "append", [a, v] =>
    createDataOrThrow c a (indexKey (← lengthOf c a)) v
    return .undef
  | "append each", [a, v] =>
    iterate c v fun x => do createDataOrThrow c a (indexKey (← lengthOf c a)) x
    return .undef
  | "define", [o, k, v] =>
    createDataOrThrow c o (← toPropKey c k) v
    return .undef
  | "getter", [o, k, f] =>
    let _ ← defineOwn c (idOf o) (← toPropKey c k) { get := some f, enumerable := some true, configurable := some true }
    return .undef
  | "setter", [o, k, f] =>
    let _ ← defineOwn c (idOf o) (← toPropKey c k) { set := some f, enumerable := some true, configurable := some true }
    return .undef
  | "name", [f, k, .str pre] =>
    let name ← functionName (← toPropKey c k) pre.shown
    -- A class may have a `name` of its own among its static elements.
    changeObject (idOf f) fun o => match o.props[key "name"]? with
      | some (_, ⟨.data _ false, _, _⟩) => o.put (key "name") ⟨.data (.str name) false, false, true⟩
      | _ => o
    return .undef
  | "copy properties", [o, v] =>
    copyProperties c o v
    return .undef
  | "set prototype", [o, v] =>
    if v.isObj || v == .null then let _ ← setPrototype (idOf o) v
    return .undef
  | "delete", [o, k] | "delete strict", [o, k] =>
    let o ← toObject o
    let done ← deleteOwn (idOf o) (← toPropKey c k)
    if !done && name == "delete strict" then raise .type "Cannot delete property"
    return .bool done
  | name, args =>
    if name.startsWith "object " then
      let o ← newObject
      for (k, v) in (keysOf (name.toList.drop 7)).zip args do createDataOrThrow c o (key k) v
      return o
    if name.startsWith "template " then return ← templateObject name args
    performClass c name args

/-- 10.2.1.2 OrdinaryCallBindThis, of a function that is not in strict mode -/
def sloppyThis (v : Value) : H Value := if isNullish v then pure (.obj Id.global false) else toObject v

def performHost (op : HostOp) (args : List Value) : H Value := do
  match op, args with
  | .get k, [o] => getV c o (.str k)
  | .getAt, [o, k] =>
    if isNullish o then raise .type "Cannot read a property of undefined or null"
    getV c o (← toPropKey c k)
  | .set k strict, [o, v] => putV c o (.str k) v strict; return v
  | .setAt strict, [o, k, v] =>
    if isNullish o then raise .type "Cannot set a property of undefined or null"
    putV c o (← toPropKey c k) v strict
    return v
  | .toKey, [k] => return (← toPropKey c k).value
  | .toKey, [o, k] =>
    if isNullish o then raise .type "Cannot read a property of undefined or null"
    return (← toPropKey c k).value
  | .thisOf, [v] => sloppyThis v
  | .call, f :: this :: args =>
    if !f.isCallable then raise .type "What is called is not a function"
    c.call f this args
  | .new, f :: args =>
    if !(← isConstructor f) then raise .type "What `new` is used on is not a constructor"
    c.construct f args f
  | .global x, [] =>
    if ← hasProp Id.global (key x) then return ← getProp c Id.global (key x) (.obj Id.global false)
    if notHere.contains x then unknown x
    raise .reference (x ++ " is not defined")
  | .typeofGlobal x, [] =>
    if ← hasProp Id.global (key x) then return ← getProp c Id.global (key x) (.obj Id.global false)
    -- test262's harness asks for these two, to do without them.
    if notHere.contains x && x != "JSON" && x != "Uint8Array" then unknown x
    return .undef
  | .setGlobal x strict, [v] =>
    if strict then if !(← hasProp Id.global (key x)) then raise .reference (x ++ " is not defined")
    putV c (.obj Id.global false) (key x) v strict
    return v
  | .closure i, [env] => newClosure i env
  | .other name, args | .plain name, args => performOther c name args
  | _, _ => unknown "a step of an object's"

end
end Js

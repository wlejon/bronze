/-
The built-in functions and objects that test262's harness and its tests of the
language use: a part of ECMA-262 19 - 23. One that is not here is known by its name
(`notHere` in Objects.lean), and a program that looks for it is not judged.
-/
import Js.Disposal
namespace Js

def int (i : Int) : Value := .num (Num.ofInt i)
def nat (n : Nat) : Value := .num (Num.ofNat n)

section
variable (c : Calls)

/-- 6.2.6.4 FromPropertyDescriptor, of a property there is -/
def fromProperty (p : Property) : H Value := do
  let o ← newObject
  let put (k : String) (v : Value) : H Unit := createDataOrThrow c o (key k) v
  match p.slot with
  | .data v w => put "value" v; put "writable" (.bool w)
  | .accessor g s => put "get" g; put "set" s
  put "enumerable" (.bool p.enumerable)
  put "configurable" (.bool p.configurable)
  return o

/-- 6.2.6.5 ToPropertyDescriptor -/
def toDescriptor (o : Value) : H Desc := do
  if !o.isObj then raise .type "Property description must be an object"
  let field (k : String) : H (Option Value) := do
    if ← hasProp (idOf o) (key k) then some <$> getV c o (key k) else return none
  let enumerable ← field "enumerable"
  let configurable ← field "configurable"
  let value ← field "value"
  let writable ← field "writable"
  let get ← field "get"
  let set ← field "set"
  let accessor (f : Option Value) : Bool := match f with
    | some f => f == .undef || f.isCallable
    | none => true
  if !accessor get then raise .type "Getter must be a function"
  if !accessor set then raise .type "Setter must be a function"
  let d : Desc := { value, get, set, writable := writable.map toBoolean, enumerable := enumerable.map toBoolean, configurable := configurable.map toBoolean }
  if d.isAccessor && d.isData then raise .type "Invalid property descriptor. Cannot both specify accessors and a value or writable attribute"
  return d

def defineOrThrow (o : Value) (k : PropKey) (d : Desc) : H Unit := do
  if !(← defineOwn c (idOf o) k d) then raise .type "Cannot redefine property"

/-- 20.1.2.3.1 ObjectDefineProperties -/
def defineAll (o properties : Value) : H Unit := do
  let from_ ← toObject properties
  let mut all := []
  for k in ← ownKeys (idOf from_) do
    if let some p ← getOwn (idOf from_) k then
      if p.enumerable then all := (k, ← toDescriptor c (← getV c from_ k)) :: all
  for (k, d) in all.reverse do defineOrThrow c o k d

/-- 7.3.15 SetIntegrityLevel -/
def setIntegrity (o : Value) (frozen : Bool) : H Unit := do
  changeObject (idOf o) fun o => { o with extensible := false }
  for k in ← ownKeys (idOf o) do
    if let some p ← getOwn (idOf o) k then
      let writable := match p.slot with
        | .data .. => if frozen then some false else none
        | _ => none
      defineOrThrow c o k { configurable := some false, writable }

/-- 7.3.16 TestIntegrityLevel -/
def hasIntegrity (o : Value) (frozen : Bool) : H Bool := do
  if (← objectAt (idOf o)).extensible then return false
  for k in ← ownKeys (idOf o) do
    if let some p ← getOwn (idOf o) k then
      if p.configurable then return false
      if let .data _ true := p.slot then if frozen then return false
  return true

/-- 7.3.23 EnumerableOwnProperties: the keys that are text, and the values -/
def enumerable (o : Value) : H (List (Value × Value)) := do
  let mut out := []
  for k in ← ownKeys (idOf o) do
    if let .str s := k then if let some p ← getOwn (idOf o) k then
      if p.enumerable then out := (.str s, ← getV c o k) :: out
  return out.reverse

def objectNative (name : String) (this : Value) (args : List Value) (newTarget : Option Value) : H Value := do
  let a := args.getD 0 .undef
  let b := args.getD 1 .undef
  match name with
  | "Object" =>
    if let some t := newTarget then if t.isObj && !((← objectAt (idOf t)).kind matches .native "Object" _) then
      let p ← getV c t (key "prototype")
      return ← allocate { kind := .ordinary, proto := if p.isObj then p else .obj Id.object false }
    if isNullish a then newObject else toObject a
  | "Object.create" =>
    if !a.isObj && a != .null then raise .type "Object prototype may only be an Object or null"
    let o ← allocate { kind := .ordinary, proto := a }
    if b != .undef then defineAll c o b
    return o
  | "Object.defineProperty" =>
    if !a.isObj then raise .type "Object.defineProperty called on non-object"
    let k ← toPropKey c b
    defineOrThrow c a k (← toDescriptor c (args.getD 2 .undef))
    return a
  | "Object.defineProperties" =>
    if !a.isObj then raise .type "Object.defineProperties called on non-object"
    defineAll c a b
    return a
  | "Object.getOwnPropertyDescriptor" =>
    let o ← toObject a
    let k ← toPropKey c b
    match ← getOwn (idOf o) k with
    | some p => fromProperty c p
    | none =>
      if let .str s := k then if idOf o < Id.count && notHere.contains s.shown then unknown s.shown
      return .undef
  | "Object.getOwnPropertyDescriptors" =>
    let o ← toObject a
    let out ← newObject
    for k in ← ownKeys (idOf o) do
      if let some p ← getOwn (idOf o) k then createDataOrThrow c out k (← fromProperty c p)
    return out
  | "Object.getOwnPropertyNames" => newArray ((← ownKeys (idOf (← toObject a))).filterMap fun
    | .str s => some (.str s)
    | _ => none)
  | "Object.getOwnPropertySymbols" => newArray ((← ownKeys (idOf (← toObject a))).filterMap fun
    | .sym i => some (.sym i)
    | _ => none)
  | "Object.getPrototypeOf" => return (← objectAt (idOf (← toObject a))).proto
  | "Object.setPrototypeOf" =>
    if isNullish a then raise .type "Object.setPrototypeOf called on null or undefined"
    if !b.isObj && b != .null then raise .type "Object prototype may only be an Object or null"
    if a.isObj then if !(← setPrototype (idOf a) b) then raise .type "Object prototype can not be set"
    return a
  | "Object.keys" => newArray ((← enumerable c (← toObject a)).map (·.1))
  | "Object.values" => newArray ((← enumerable c (← toObject a)).map (·.2))
  | "Object.entries" => newArray (← (← enumerable c (← toObject a)).mapM fun (k, v) => newArray [k, v])
  | "Object.preventExtensions" =>
    if a.isObj then changeObject (idOf a) fun o => { o with extensible := false }
    return a
  | "Object.isExtensible" => return .bool (a.isObj && (← objectAt (idOf a)).extensible)
  | "Object.freeze" => if a.isObj then setIntegrity c a true; return a else return a
  | "Object.seal" => if a.isObj then setIntegrity c a false; return a else return a
  | "Object.isFrozen" => if a.isObj then return .bool (← hasIntegrity a true) else return .bool true
  | "Object.isSealed" => if a.isObj then return .bool (← hasIntegrity a false) else return .bool true
  | "Object.is" => return .bool (sameValue a b)
  | "Object.assign" =>
    let to ← toObject a
    for source in args.drop 1 do
      if isNullish source then continue
      let from_ ← toObject source
      for k in ← ownKeys (idOf from_) do
        if let some p ← getOwn (idOf from_) k then
          if p.enumerable then setOrThrow c to k (← getV c from_ k)
    return to
  | "Object.prototype.hasOwnProperty" =>
    let k ← toPropKey c a
    return .bool (← getOwn (idOf (← toObject this)) k).isSome
  | "Object.prototype.propertyIsEnumerable" =>
    let k ← toPropKey c a
    return .bool (((← getOwn (idOf (← toObject this)) k).map (·.enumerable)).getD false)
  | "Object.prototype.isPrototypeOf" =>
    if !a.isObj then return .bool false
    let o ← toObject this
    let mut p := (← objectAt (idOf a)).proto
    for _ in List.range ((← fromWorld (·.objects.size)) + 1) do
      if !p.isObj then return .bool false
      if p == o then return .bool true
      p := (← objectAt (idOf p)).proto
    return .bool false
  | "Object.prototype.valueOf" => toObject this
  | "Object.prototype.toLocaleString" => c.call (← getV c this (key "toString")) this []
  | "Object.prototype.toString" =>
    if this == .undef then return text "[object Undefined]"
    if this == .null then return text "[object Null]"
    let o ← toObject this
    let built := match (← objectAt (idOf o)).kind with
      | .array => "Array"
      | .arguments .. => "Arguments"
      | .error => "Error"
      | .prim (.bool _) => "Boolean"
      | .prim (.num _) => "Number"
      | .prim (.str _) => "String"
      | k => if k.callable then "Function" else "Object"
    let tag ← getV c o (.sym Sym.toStringTag)
    let tag := match tag with
      | .str s => s
      | _ => Str.of built
    return .str (Str.of "[object " ++ tag ++ Str.of "]")
  | "get Object.prototype.__proto__" => return (← objectAt (idOf (← toObject this))).proto
  | "set Object.prototype.__proto__" =>
    if isNullish this then raise .type "Object.prototype.__proto__ called on null or undefined"
    if this.isObj && (a.isObj || a == .null) then
      if !(← setPrototype (idOf this) a) then raise .type "Object prototype can not be set"
    return .undef
  | name => unknown name

/-- 7.3.18 CreateListFromArrayLike -/
def listOf (v : Value) : H (List Value) := do
  if !v.isObj then raise .type "CreateListFromArrayLike called on non-object"
  let mut out := []
  for i in List.range (← lengthOf c v) do out := (← getV c v (indexKey i)) :: out
  return out.reverse

def functionNative (name : String) (this : Value) (args : List Value) : H Value := do
  let a := args.getD 0 .undef
  match name with
  | "Function.prototype" => return .undef
  | "Function.prototype.call" =>
    if !this.isCallable then raise .type "Function.prototype.call was called on what is not a function"
    c.call this a (args.drop 1)
  | "Function.prototype.apply" =>
    if !this.isCallable then raise .type "Function.prototype.apply was called on what is not a function"
    let given := args.getD 1 .undef
    let given ← if isNullish given then pure [] else listOf c given
    c.call this a given
  | "Function.prototype.bind" =>
    if !this.isCallable then raise .type "Bind must be called on a function"
    let proto := (← objectAt (idOf this)).proto
    let given := args.drop 1
    let f ← allocate { kind := .bound this a given, proto }
    let length ← if (← getOwn (idOf this) (key "length")).isSome then getV c this (key "length") else pure .undef
    let length := match length with
      | .num n => if n.isInfinite then (if n.isNegative then Num.zero else n) else if n.isNaN then Num.zero else Num.ofInt (max (n.truncated - given.length) 0)
      | _ => Num.zero
    changeObject (idOf f) (·.put (key "length") ⟨.data (.num length) false, false, true⟩)
    let name ← getV c this (key "name")
    let name := match name with
      | .str s => s
      | _ => #[]
    changeObject (idOf f) (·.put (key "name") ⟨.data (.str (Str.of "bound " ++ name)) false, false, true⟩)
    return f
  | "Function.prototype[Symbol.hasInstance]" => return .bool (← ordinaryHasInstance c (fun v t => (conversions c).instanceOf v t) this a)
  | "%ThrowTypeError%" => raise .type "'caller', 'callee', and 'arguments' properties may not be accessed"
  | name => unknown name

/-- 7.1.5 ToIntegerOrInfinity, held between 0 and `most`; one below zero is counted from there. -/
def relative (v : Value) (most : Nat) (otherwise : Nat) : H Nat := do
  if v == .undef then return otherwise
  let n ← toNumber (conversions c) v
  if n.isNaN then return 0
  if n.isInfinite then return if n.isNegative then 0 else most
  let i := n.truncated
  return if i < 0 then (most + i).toNat else min i.toNat most

def arrayNative (name : String) (this : Value) (args : List Value) (newTarget : Option Value) : H Value := do
  let a := args.getD 0 .undef
  match name with
  | "Array" =>
    let o ← match args with
      | [.num n] =>
        let o ← newArray []
        let _ ← setLength c (idOf o) { value := some (.num n) }
        pure o
      | args => newArray args
    if let some t := newTarget then
      let p ← getV c t (key "prototype")
      if p.isObj then changeObject (idOf o) fun o => { o with proto := p }
    return o
  | "Array.isArray" => return .bool (a.isObj && (← objectAt (idOf a)).kind matches .array)
  | "get Array[Symbol.species]" => return this
  | "%ArrayIteratorPrototype%.next" | "%StringIteratorPrototype%.next" =>
    if !this.isObj then raise .type "next method called on incompatible receiver"
    let .arrayIterator of i := (← objectAt (idOf this)).kind | raise .type "next method called on incompatible receiver"
    if (of.tag == .str) != (name == "%StringIteratorPrototype%.next") && of != .undef then raise .type "next method called on incompatible receiver"
    let result (v : Value) (done : Bool) : H Value := do
      let r ← newObject
      createDataOrThrow c r (key "value") v
      createDataOrThrow c r (key "done") (.bool done)
      return r
    if of == .undef then return ← result .undef true
    if let .str s := of then                                       -- 22.1.5.1: a code point at a time (11.1.4)
      let some u := s[i]? | do
        changeObject (idOf this) fun o => { o with kind := .arrayIterator .undef 0 }
        return ← result .undef true
      let pair := 0xD800 ≤ u && u ≤ 0xDBFF && ((s[i + 1]?).any fun v => 0xDC00 ≤ v && v ≤ 0xDFFF)
      let n := if pair then 2 else 1
      changeObject (idOf this) fun o => { o with kind := .arrayIterator of (i + n) }
      return ← result (.str (s.extract i (i + n))) false
    if i ≥ (← lengthOf c of) then
      changeObject (idOf this) fun o => { o with kind := .arrayIterator .undef 0 }
      return ← result .undef true
    changeObject (idOf this) fun o => { o with kind := .arrayIterator of (i + 1) }
    result (← getV c of (indexKey i)) false
  | "%IteratorPrototype%[Symbol.iterator]" => return this
  | name =>
    let o ← toObject this
    match name with
    | "Array.prototype.values" => newObject Id.arrayIterator (.arrayIterator o 0)
    | "Array.prototype.toString" =>
      let join ← getV c o (key "join")
      if join.isCallable then c.call join o [] else objectNative c "Object.prototype.toString" o [] none
    | "Array.prototype.join" =>
      let n ← lengthOf c o
      let sep ← if a == .undef then pure (Str.of ",") else toStr (conversions c) a
      let mut out : Str := #[]
      for i in List.range n do
        if i > 0 then out := out ++ sep
        let v ← getV c o (indexKey i)
        if !isNullish v then out := out ++ (← toStr (conversions c) v)
      return .str out
    | "Array.prototype.push" =>
      let mut n ← lengthOf c o
      for v in args do
        setOrThrow c o (indexKey n) v
        n := n + 1
      setOrThrow c o (key "length") (nat n)
      return nat n
    | "Array.prototype.pop" =>
      let n ← lengthOf c o
      if n = 0 then
        setOrThrow c o (key "length") (nat 0)
        return .undef
      let v ← getV c o (indexKey (n - 1))
      if !(← deleteOwn (idOf o) (indexKey (n - 1))) then raise .type "Cannot delete property"
      setOrThrow c o (key "length") (nat (n - 1))
      return v
    | "Array.prototype.indexOf" =>
      let n ← lengthOf c o
      let start ← relative c (args.getD 1 .undef) n 0
      for i in List.range n do
        if i < start then continue
        if ← hasProp (idOf o) (indexKey i) then if strictEqual (← getV c o (indexKey i)) a then return nat i
      return int (-1)
    | "Array.prototype.slice" =>
      if !((← objectAt (idOf o)).kind matches .array) && this.isCallable then unknown "slice"
      let n ← lengthOf c o
      let start ← relative c a n 0
      let stop ← relative c (args.getD 1 .undef) n n
      let out ← newArray []
      for i in List.range (stop - start) do
        if ← hasProp (idOf o) (indexKey (start + i)) then createDataOrThrow c out (indexKey i) (← getV c o (indexKey (start + i)))
      setOrThrow c out (key "length") (nat (stop - start))
      return out
    | "Array.prototype.forEach" | "Array.prototype.map" =>
      let n ← lengthOf c o
      if !a.isCallable then raise .type "The callback is not a function"
      let out ← newArray []
      let maps := name == "Array.prototype.map"
      if maps then setOrThrow c out (key "length") (nat n)
      for i in List.range n do
        if ← hasProp (idOf o) (indexKey i) then
          let r ← c.call a (args.getD 1 .undef) [← getV c o (indexKey i), nat i, o]
          if maps then createDataOrThrow c out (indexKey i) r
      return if maps then out else .undef
    | name => unknown name

/-- What a method of a Boolean, Number, String, Symbol or BigInt object is called on: thisBooleanValue and its like -/
def thisPrimitive (this : Value) (tag : Tag) : H Value := do
  if this.tag == tag then return this
  if this.isObj then if let .prim v := (← objectAt (idOf this)).kind then if v.tag == tag then return v
  raise .type "The method is not generic"

/-- 6.1.6.1.20, in a radix other than ten: of what is whole -/
def inRadix (n : Num) (radix : Nat) : Option String :=
  if n.isNaN then some "NaN" else if n.isInfinite then some (if n.isNegative then "-Infinity" else "Infinity") else
  if !n.isIntegral then none else
  let t := String.ofList (Nat.toDigits radix n.truncated.natAbs)
  some (if n.truncated < 0 then "-" ++ t else t)

/-- What a constructor called with `new` makes of a primitive value, with the prototype its `new.target` has (10.1.13) -/
def wrapped (v : Value) (newTarget : Option Value) : H Value := do
  let some t := newTarget | return v
  let o ← toObject v
  let p ← getV c t (key "prototype")
  if p.isObj then changeObject (idOf o) fun o => { o with proto := p }
  return o

def primitiveNative (name : String) (this : Value) (args : List Value) (newTarget : Option Value) : H Value := do
  let a := args.getD 0 .undef
  let h := conversions c
  match name with
  | "Boolean" => wrapped c (.bool (toBoolean a)) newTarget
  | "Boolean.prototype.valueOf" => thisPrimitive this .bool
  | "Boolean.prototype.toString" => return .str (← primitiveToString h (← thisPrimitive this .bool))
  | "Number" =>
    let v ← if args.isEmpty then pure (.num Num.zero) else toNumeric h a
    let v := match v with
      | .big i => .num (Num.ofInt i)
      | v => v
    wrapped c v newTarget
  | "Number.prototype.valueOf" => thisPrimitive this .num
  | "Number.prototype.toString" | "BigInt.prototype.toString" =>
    let v ← thisPrimitive this (if name.startsWith "N" then .num else .big)
    let radix ← if a == .undef then pure (Num.ofNat 10) else toNumber h a
    let r := radix.truncated.toNat
    if r < 2 || r > 36 then raise .range "toString() radix must be between 2 and 36"
    if r = 10 then return .str (← primitiveToString h v)
    match v with
    | .big i => return text ((if i < 0 then "-" else "") ++ String.ofList (Nat.toDigits r i.natAbs))
    | .num n => match inRadix n r with
      | some t => return text t
      | none => unknown "a fraction in another radix"
    | v => return v
  | "BigInt" =>
    match ← toPrimitive h a .number with
    | .num n => if n.isIntegral then return .big n.truncated else raise .range "The number cannot be converted to a BigInt because it is not an integer"
    | .big i => return .big i
    | .bool b => return .big (if b then 1 else 0)
    | .str s => match stringToBigInt s with
      | some i => return .big i
      | none => raise .syntax "Cannot convert the text to a BigInt"
    | _ => raise .type "Cannot convert the value to a BigInt"
  | "BigInt.prototype.valueOf" => thisPrimitive this .big
  | "String" =>
    if let .sym i := a then if newTarget.isNone then
      return .str (Str.of "Symbol(" ++ ((← fromWorld (·.symbols.getD i none)).getD #[]) ++ Str.of ")")
    let s ← if args.isEmpty then pure #[] else toStr h a
    wrapped c (.str s) newTarget
  | "String.fromCharCode" =>
    let mut out : Str := #[]
    for v in args do out := out.push (← toNumber h v).toUint32.toUInt16
    return .str out
  | "String.prototype.valueOf" | "String.prototype.toString" => thisPrimitive this .str
  | "Symbol" =>
    if newTarget.isSome then raise .type "Symbol is not a constructor"
    let d ← if a == .undef then pure none else some <$> toStr h a
    let i ← fromWorld (·.symbols.size)
    change fun w => { w with symbols := w.symbols.push d }
    return .sym i
  | "Symbol.prototype.valueOf" | "Symbol.prototype[Symbol.toPrimitive]" => thisPrimitive this .sym
  | "Symbol.prototype.toString" | "get Symbol.prototype.description" =>
    let .sym i ← thisPrimitive this .sym | return .undef
    let d ← fromWorld (·.symbols.getD i none)
    if name.startsWith "g" then return (d.map Value.str).getD .undef
    return .str (Str.of "Symbol(" ++ d.getD #[] ++ Str.of ")")
  | name =>
    if isNullish this then raise .type "String.prototype method called on null or undefined"
    let s ← toStr h this
    match name with
    | "String.prototype[Symbol.iterator]" => newObject Id.stringIterator (.arrayIterator (.str s) 0)
    | "String.prototype.charAt" | "String.prototype.charCodeAt" =>
      let n ← toNumber h a
      let i := n.truncated
      let u := if n.isInfinite || i < 0 then none else s[i.toNat]?
      if name.endsWith "charAt" then return .str (u.toArray)
      return match u with
        | some u => nat u.toNat
        | none => .num Num.nan
    | "String.prototype.indexOf" =>
      let t ← toStr h a
      let start ← relative c (args.getD 1 .undef) s.size 0
      for i in List.range (s.size + 1 - t.size) do
        if i ≥ start && i + t.size ≤ s.size && s.extract i (i + t.size) == t then return nat i
      return int (-1)
    | "String.prototype.slice" =>
      let start ← relative c a s.size 0
      let stop ← relative c (args.getD 1 .undef) s.size s.size
      return .str (s.extract start stop)
    | "String.prototype.substring" =>
      let clamp (v : Value) (otherwise : Nat) : H Nat := do
        if v == .undef then return otherwise
        let n ← toNumber h v
        if n.isNaN || n.isNegative then return 0
        return if n.isInfinite then s.size else min n.truncated.toNat s.size
      let i ← clamp a 0
      let j ← clamp (args.getD 1 .undef) s.size
      return .str (s.extract (min i j) (max i j))
    | name => unknown name

def errorNames : List (String × Nat) := [("Error", Id.error), ("TypeError", Id.typeError), ("ReferenceError", Id.referenceError),
  ("RangeError", Id.rangeError), ("SyntaxError", Id.syntaxError), ("EvalError", Id.evalError), ("URIError", Id.uriError)]

/-- 9.1.1.2.1 HasBinding, of the object of a `with` -/
def hasBinding (o : Value) (k : PropKey) : H Bool := do
  if !(← hasProp (idOf o) k) then return false
  let hidden ← getV c o (.sym Sym.unscopables)
  if hidden.isObj then return !toBoolean (← getV c hidden k) else return true

/-- What the names in a `with` ask of its object, which bronze's parser has calls of in their place (src/parse/with_scope.h) -/
def withNative (name : String) (args : List Value) : H Value := do
  let a := args.getD 0 .undef
  let b := args.getD 1 .undef
  match name with
  | "__bronze_with_object" =>                                      -- 14.11.2
    if isNullish a then raise .type "Cannot convert undefined or null to object"
    toObject a
  | "__bronze_with_has" => return .bool (← hasBinding c a (← toPropKey c b))
  | "__bronze_with_find" =>
    for o in args.drop 1 do if ← hasBinding c o (← toPropKey c a) then return o
    return .undef
  | "__bronze_with_kept" =>                                        -- 9.1.1.2.5, 9.1.1.2.6
    if !(← hasProp (idOf a) (← toPropKey c b)) then
      raise .reference ((match b with | .str s => s.shown | _ => "") ++ " is not defined")
    return a
  | "__bronze_with_bind" =>                                   -- 9.1.1.2.10
    if a == .undef || !b.isCallable then return b
    allocate { kind := .bound b a [], proto := (← objectAt (idOf b)).proto }
  | name => unknown name

def otherNative (name : String) (this : Value) (args : List Value) (newTarget : Option Value) : H Value := do
  let a := args.getD 0 .undef
  let h := conversions c
  if let some proto := errorNames.lookup name then
    let p ← match newTarget with
      | some t => getV c t (key "prototype")
      | none => pure .undef
    let o ← allocate { kind := .error, proto := if p.isObj then p else .obj proto false }
    if a != .undef then
      let m ← toStr h a
      changeObject (idOf o) (·.hidden (key "message") (.str m))
    let options := args.getD 1 .undef
    if options.isObj then if ← hasProp (idOf options) (key "cause") then
      let cause ← getV c options (key "cause")
      changeObject (idOf o) (·.hidden (key "cause") cause)
    return o
  let floats (f : Float → Float) : H Value := return .num (Num.ofFloat (f (← toNumber h a).toFloat))
  match name with
  | "SuppressedError" =>
    let p ← match newTarget with
      | some t => getV c t (key "prototype")
      | none => pure .undef
    let message := args.getD 2 .undef
    let message ← if message == .undef then pure none else some <$> toStr h message
    newSuppressed (if p.isObj then p else .obj Id.suppressedError false) a (args.getD 1 .undef) message
  | "Error.prototype.toString" =>
    if !this.isObj then raise .type "Error.prototype.toString requires that 'this' be an Object"
    let part (k : String) (otherwise : String) : H Str := do
      let v ← getV c this (key k)
      if v == .undef then return Str.of otherwise else toStr h v
    let name ← part "name" "Error"
    let message ← part "message" ""
    return .str (if name.isEmpty then message else if message.isEmpty then name else name ++ Str.of ": " ++ message)
  | "isNaN" => return .bool (← toNumber h a).isNaN
  | "isFinite" => return .bool (← toNumber h a).isFinite
  | "Number.isNaN" => return .bool (match a with | .num n => n.isNaN | _ => false)
  | "Number.isFinite" => return .bool (match a with | .num n => n.isFinite | _ => false)
  | "parseInt" =>
    let s := trimmed (← toStr h a).toList
    let radix := (← toNumber h (args.getD 1 .undef)).toUint32.toInt32.toInt
    let (negative, s) := match s with
      | 45 :: r => (true, r)
      | 43 :: r => (false, r)
      | r => (false, r)
    if radix != 0 && (radix < 2 || radix > 36) then return .num Num.nan
    let (radix, s) := match s with
      | 48 :: x :: r => if (x == 120 || x == 88) && (radix == 0 || radix == 16) then (16, r) else (if radix == 0 then 10 else radix.toNat, s)
      | _ => (if radix == 0 then 10 else radix.toNat, s)
    let (v, k, _) := digitsOf radix s 0 0
    return .num (if k = 0 then Num.nan else let n := Num.ofNat v; if negative then n.neg else n)
  | "Math.floor" => floats Float.floor
  | "Math.ceil" => floats Float.ceil
  | "Math.trunc" => floats fun f => if f < 0 then f.ceil else f.floor
  | "Math.sqrt" => floats Float.sqrt
  | "Math.abs" => return .num ⟨(← toNumber h a).magnitude⟩
  | "Math.sign" =>
    let n ← toNumber h a
    return .num (if n.isNaN || n.isZero then n else if n.isNegative then Num.ofInt (-1) else Num.ofNat 1)
  | "Math.pow" => return .num ((← toNumber h a).pow (← toNumber h (args.getD 1 .undef)))
  | "Math.max" | "Math.min" =>
    let ns ← args.mapM (toNumber h)
    let isMax := name == "Math.max"
    let first := if isMax then Num.negInfinity else Num.infinity
    return .num (ns.foldl (init := first) fun m n =>
      if m.isNaN || n.isNaN then Num.nan
      else if m.isZero && n.isZero then (if m.isNegative == isMax then n else m)
      else if m.lt n == isMax then n else m)
  | name => unknown name

def native (name : String) (this : Value) (args : List Value) (newTarget : Option Value) : H Value :=
  if name.startsWith "Object" || name.endsWith "__proto__" then objectNative c name this args newTarget
  else if name.startsWith "Function" || name == "%ThrowTypeError%" then functionNative c name this args
  else if name.startsWith "Array" || name.startsWith "get Array" || name.startsWith "%" then arrayNative c name this args newTarget
  else if ["Boolean", "Number", "BigInt", "String", "Symbol", "get Symbol"].any (name.startsWith ·) && name != "Number.isNaN" && name != "Number.isFinite"
    then primitiveNative c name this args newTarget
  else if name.startsWith "__bronze_with" then withNative c name args
  else otherNative c name this args newTarget

end

/-! ## A realm (9.3) -/

/-- The built-in functions that are properties of an object: the name of it, its place, and of each the name and the `length` -/
def methods : List (String × Nat × List (String × Nat)) := [
  ("Object.prototype.", Id.object, [("hasOwnProperty", 1), ("isPrototypeOf", 1), ("propertyIsEnumerable", 1), ("toLocaleString", 0), ("toString", 0), ("valueOf", 0)]),
  ("Function.prototype.", Id.function, [("apply", 2), ("bind", 1), ("call", 1)]),
  ("Array.prototype.", Id.array, [("forEach", 1), ("indexOf", 1), ("join", 1), ("map", 1), ("pop", 0), ("push", 1), ("slice", 2), ("toString", 0), ("values", 0)]),
  ("String.prototype.", Id.string, [("charAt", 1), ("charCodeAt", 1), ("indexOf", 1), ("slice", 2), ("substring", 2), ("toString", 0), ("valueOf", 0)]),
  ("Number.prototype.", Id.number, [("toString", 1), ("valueOf", 0)]),
  ("Boolean.prototype.", Id.boolean, [("toString", 0), ("valueOf", 0)]),
  ("Symbol.prototype.", Id.symbol, [("toString", 0), ("valueOf", 0)]),
  ("BigInt.prototype.", Id.bigint, [("toString", 0), ("valueOf", 0)]),
  ("Error.prototype.", Id.error, [("toString", 0)]),
  ("%ArrayIteratorPrototype%.", Id.arrayIterator, [("next", 0)]),
  ("%StringIteratorPrototype%.", Id.stringIterator, [("next", 0)]),
  ("Math.", Id.math, [("abs", 1), ("ceil", 1), ("floor", 1), ("max", 2), ("min", 2), ("pow", 2), ("sign", 1), ("sqrt", 1), ("trunc", 1)]),
  ("Promise.prototype.", Id.promise, [("then", 2), ("catch", 1)]),
  ("%GeneratorPrototype%.", Id.generator, [("next", 1), ("return", 1), ("throw", 1)]),
  ("%AsyncGeneratorPrototype%.", Id.asyncGenerator, [("next", 1), ("return", 1), ("throw", 1)]),
  ("%AsyncFromSyncIteratorPrototype%.", Id.asyncFromSync, [("next", 1), ("return", 1), ("throw", 1)]),
  -- `print` is the host's, as test262 has it.
  ("", Id.global, [("isNaN", 1), ("isFinite", 1), ("parseInt", 2), ("print", 1)]),
  ("", Id.global, [("__bronze_with_object", 1), ("__bronze_with_has", 2), ("__bronze_with_find", 2), ("__bronze_with_bind", 2),
    ("__bronze_with_kept", 2)])]

/-- The constructors: the name, the `length`, the prototype's place, and the functions that are properties of it -/
def constructors : List (String × Nat × Nat × List (String × Nat)) := [
  ("Object", 1, Id.object, [("assign", 2), ("create", 2), ("defineProperties", 2), ("defineProperty", 3), ("entries", 1), ("freeze", 1),
    ("getOwnPropertyDescriptor", 2), ("getOwnPropertyDescriptors", 1), ("getOwnPropertyNames", 1), ("getOwnPropertySymbols", 1),
    ("getPrototypeOf", 1), ("is", 2), ("isExtensible", 1), ("isFrozen", 1), ("isSealed", 1), ("keys", 1), ("preventExtensions", 1),
    ("seal", 1), ("setPrototypeOf", 2), ("values", 1)]),
  ("Function", 1, Id.function, []),
  ("Array", 1, Id.array, [("isArray", 1)]),
  ("String", 1, Id.string, [("fromCharCode", 1)]),
  ("Number", 1, Id.number, [("isNaN", 1), ("isFinite", 1)]),
  ("Boolean", 1, Id.boolean, []),
  ("Symbol", 0, Id.symbol, []),
  ("BigInt", 1, Id.bigint, []),
  ("Promise", 1, Id.promise, [("all", 1), ("reject", 1), ("resolve", 1)])] ++
  errorNames.map (fun (name, proto) => (name, 1, proto, [])) ++ [("SuppressedError", 3, Id.suppressedError, [])]

namespace Realm

def put (w : World) (id : Nat) (f : Obj → Obj) : World := { w with objects := w.objects.modify id f }

/-- 20.2.4: a function's `length` and `name` -/
def described (o : Obj) (name : String) (length : Nat) : Obj :=
  (o.put (key "length") ⟨.data (nat length) false, false, true⟩).put (key "name") ⟨.data (text name) false, false, true⟩

def function (w : World) (id name : String) (length : Nat) (constructs : Bool := false) (proto : Nat := Id.function) : Value × World :=
  let o := described { kind := .native id constructs, proto := .obj proto true } name length
  (.obj w.objects.size true, { w with objects := w.objects.push o })

def method (w : World) (holder : Nat) (k : PropKey) (id name : String) (length : Nat) : World :=
  let (f, w) := function w id name length
  put w holder (·.hidden k f)

def fixed (w : World) (holder : Nat) (k : PropKey) (v : Value) : World := put w holder (·.put k ⟨.data v false, false, false⟩)

/-- One that can not be written, and can be changed (as most `Symbol.toStringTag`s) -/
def tagged (w : World) (holder : Nat) (k : PropKey) (v : Value) : World := put w holder (·.put k ⟨.data v false, false, true⟩)

def make : World := Id.run do
  let object (kind : Kind) : Obj := { kind, proto := .obj Id.object false }
  let ofKind (proto : Nat) : Obj := { kind := .ordinary, proto := .obj proto (proto == Id.function) }
  let error : Obj := ofKind Id.error
  let mut w : World := { symbols := Sym.names.map fun s => some (Str.of s), code := #[], objects := #[
    object .ordinary, { kind := .ordinary, proto := .null }, described (object (.native "Function.prototype" false)) "" 0,
    (object .array).put (key "length") ⟨.data (nat 0) true, false, false⟩,
    (object (.prim (text ""))).put (key "length") ⟨.data (nat 0) false, false, false⟩, object (.prim (nat 0)), object (.prim (.bool false)),
    object .ordinary, object .ordinary, object .ordinary, error, error, error, error, error, error, object .ordinary,
    { described { kind := .native "%ThrowTypeError%" false, proto := .obj Id.function true } "" 0 with extensible := false },
    object .ordinary, ofKind Id.iterator, ofKind Id.iterator, object .ordinary, ofKind Id.iterator, object .ordinary, ofKind Id.asyncIterator,
    ofKind Id.asyncIterator, ofKind Id.function, ofKind Id.function, ofKind Id.function, error] }
  -- 10.2.4.1
  for k in ["length", "name"] do
    w := put w Id.throwTypeError fun o => match o.props[key k]? with
      | some (_, p) => o.put (key k) { p with configurable := false }
      | none => o
  for (pre, holder, all) in methods do
    for (name, length) in all do w := method w holder (key name) (pre ++ name) name length
  for (name, length, proto, statics) in constructors do
    let up := if proto > Id.error && proto ≤ Id.uriError || proto = Id.suppressedError then
        match (w.objects.getD Id.global default).props[key "Error"]? with
        | some (_, ⟨.data (.obj e _) _, _, _⟩) => e
        | _ => Id.function
      else Id.function
    let (f, w') := function w name name length (name != "BigInt") up
    w := put w' Id.global (·.hidden (key name) f)
    w := put w proto (·.hidden (key "constructor") f)
    w := fixed w (idOf f) (key "prototype") (.obj proto (proto == Id.function))
    for (m, length) in statics do w := method w (idOf f) (key m) (name ++ "." ++ m) m length
    if name == "Symbol" then
      for (s, i) in Sym.names.toList.zipIdx do w := fixed w (idOf f) (key (s.drop 7).toString) (.sym i)
    if name == "Number" then
      for (k, v) in [("NaN", Num.nan), ("POSITIVE_INFINITY", Num.infinity), ("NEGATIVE_INFINITY", Num.negInfinity), ("MAX_VALUE", ⟨0x7FEFFFFFFFFFFFFF⟩),
          ("MIN_VALUE", ⟨1⟩), ("MAX_SAFE_INTEGER", Num.ofNat (2 ^ 53 - 1)), ("MIN_SAFE_INTEGER", Num.ofInt (1 - 2 ^ 53)), ("EPSILON", ⟨0x3CB0000000000000⟩)] do
        w := fixed w (idOf f) (key k) (.num v)
    if name == "Array" || name == "Promise" then
      let (g, w') := function w s!"get {name}[Symbol.species]" "get [Symbol.species]" 0
      w := put w' (idOf f) (·.put (.sym Sym.species) ⟨.accessor g .undef, false, true⟩)
    if name == "Promise" then w := { w with promise := f }
  for (name, proto) in errorNames ++ [("SuppressedError", Id.suppressedError)] do
    w := put w proto fun o => (o.hidden (key "name") (text name)).hidden (key "message") (text "")
  -- Those that are no plain methods
  w := put w Id.array fun o => match o.props[key "values"]? with
    | some (_, p) => o.put (.sym Sym.iterator) p
    | none => o
  w := method w Id.iterator (.sym Sym.iterator) "%IteratorPrototype%[Symbol.iterator]" "[Symbol.iterator]" 0
  w := method w Id.string (.sym Sym.iterator) "String.prototype[Symbol.iterator]" "[Symbol.iterator]" 0
  w := tagged w Id.arrayIterator (.sym Sym.toStringTag) (text "Array Iterator")
  w := tagged w Id.stringIterator (.sym Sym.toStringTag) (text "String Iterator")
  w := method w Id.asyncIterator (.sym Sym.asyncIterator) "%AsyncIteratorPrototype%[Symbol.asyncIterator]" "[Symbol.asyncIterator]" 0
  w := tagged w Id.promise (.sym Sym.toStringTag) (text "Promise")
  -- 27.3 - 27.7: the constructors are no properties of the global object.
  for (name, holder, made) in [("Generator", Id.generatorFunction, some Id.generator), ("AsyncGenerator", Id.asyncGeneratorFunction, some Id.asyncGenerator),
      ("Async", Id.asyncFunction, none)] do
    let (f, w') := function w (name ++ "Function") (name ++ "Function") 1 true
    w := tagged w' holder (key "constructor") f
    w := fixed w (idOf f) (key "prototype") (.obj holder false)
    w := tagged w holder (.sym Sym.toStringTag) (text (name ++ "Function"))
    if let some made := made then
      w := tagged w holder (key "prototype") (.obj made false)
      w := tagged w made (key "constructor") (.obj holder false)
      w := tagged w made (.sym Sym.toStringTag) (text name)
  w := tagged w Id.math (.sym Sym.toStringTag) (text "Math")
  w := tagged w Id.symbol (.sym Sym.toStringTag) (text "Symbol")
  w := tagged w Id.bigint (.sym Sym.toStringTag) (text "BigInt")
  let (f, w') := function w "Symbol.prototype[Symbol.toPrimitive]" "[Symbol.toPrimitive]" 1
  w := tagged w' Id.symbol (.sym Sym.toPrimitive) f
  let (f, w') := function w "Function.prototype[Symbol.hasInstance]" "[Symbol.hasInstance]" 1
  w := fixed w' Id.function (.sym Sym.hasInstance) f
  let (g, w') := function w "get Symbol.prototype.description" "get description" 0
  w := put w' Id.symbol (·.put (key "description") ⟨.accessor g .undef, false, true⟩)
  let (g, w') := function w "get Object.prototype.__proto__" "get __proto__" 0
  let (s, w') := function w' "set Object.prototype.__proto__" "set __proto__" 1
  w := put w' Id.object (·.put (key "__proto__") ⟨.accessor g s, false, true⟩)
  for k in ["caller", "arguments"] do
    w := put w Id.function (·.put (key k) ⟨.accessor (.obj Id.throwTypeError true) (.obj Id.throwTypeError true), false, true⟩)
  for (k, n) in [("PI", 0x400921FB54442D18), ("E", 0x4005BF0A8B145769), ("LN2", 0x3FE62E42FEFA39EF), ("LN10", 0x40026BB1BBB55516),
      ("LOG2E", 0x3FF71547652B82FE), ("LOG10E", 0x3FDBCB7B1526E50E), ("SQRT2", 0x3FF6A09E667F3BCD), ("SQRT1_2", 0x3FE6A09E667F3BCD)] do
    w := fixed w Id.math (key k) (.num ⟨n⟩)
  w := put w Id.global fun o => (o.hidden (key "Math") (.obj Id.math false)).hidden (key "globalThis") (.obj Id.global false)
  for (k, v) in [("NaN", Value.num Num.nan), ("Infinity", .num Num.infinity), ("undefined", .undef)] do w := fixed w Id.global (key k) v
  return w

end Realm
end Js

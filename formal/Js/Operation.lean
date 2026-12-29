/-
The operations a function of the program performs on values: ECMA-262's
operators (13.4 - 13.15) and conversions (7.1), written step for step, and those
on objects, which are left to a `Host`.

`Host` is what objects do: their properties, their calls and their conversions,
which may run any code. Everything shown of a program is shown for every host,
so of every heap and every other function there may be.
-/
import Js.Value
namespace Js

/-- What a step comes to: a value, or a throw (a completion record, 6.2.4). -/
inductive Res (α : Type) where
  | ok (a : α)
  | thr (v : Value)
  deriving DecidableEq, Repr

/-- A step in a world `W`. `none` is a step that does not end. -/
abbrev M (W : Type) (α : Type) := W → Option (Res α × W)

namespace M
variable {W α β : Type}
def pure (a : α) : M W α := fun w => some (.ok a, w)
def throw (v : Value) : M W α := fun w => some (.thr v, w)
def bind (m : M W α) (f : α → M W β) : M W β := fun w =>
  match m w with
  | none => none
  | some (.ok a, w) => f a w
  | some (.thr v, w) => some (.thr v, w)
instance : Monad (M W) where
  pure := pure
  bind := bind
end M

inductive ErrorKind where
  | type | reference | range | syntax
  deriving DecidableEq, Repr, Hashable

inductive BinOp where
  | add | sub | mul | div | mod | exp
  | band | bor | bxor | shl | shr | ushr
  | lt | gt | le | ge
  | eq | ne | seq | sne
  | «in» | instanceOf
  deriving DecidableEq, Repr, Hashable

inductive UnOp where
  | neg | pos | not | bnot | typeOf | void
  deriving DecidableEq, Repr, Hashable

/-- What a host is asked for, besides conversions and errors: each a step of the
standard on objects, properties or the global object. `other` is any more there
are, by a name. -/
inductive HostOp where
  | get (key : Str)                       -- of a value: GetValue of `a.key` (6.2.5.5)
  | getAt                                 -- of a value and a key: GetValue of `a[k]`
  | set (key : Str) (strict : Bool)       -- of a value and a value: PutValue to `a.key` (6.2.5.6)
  | setAt (strict : Bool)
  | toKey                                 -- of an object: ToPropertyKey (7.1.19); of a value too before it: for `a[k]`, `a` being the value
  | thisOf                                -- of what a function not in strict mode is called on: its `this` (10.2.1.2)
  | call                                  -- of a function, `this` and the arguments (7.3.14, 13.3.6.2)
  | new                                   -- of a constructor and the arguments (13.3.5.1.1)
  | global (name : String)                -- GetValue of a name no scope of the program binds
  | typeofGlobal (name : String)          -- the same, and undefined if there is none
  | setGlobal (name : String) (strict : Bool)
  | closure (i : Nat)                     -- of the running scope: the `i`th function of the program with it (10.2.3)
  | direct (i : Nat)                      -- of two scopes, `this` and the arguments: the code of the `i`th function is run with them. Only compiled code asks for it.
  | other (name : String)
  | plain (name : String)                 -- one that neither throws nor calls anything: making an object of values, giving a new class a method
  deriving DecidableEq, Repr, Hashable

inductive Hint where
  | default | number | string
  deriving DecidableEq, Repr

structure Host (W : Type) where
  /-- 7.1.1 ToPrimitive of an object. What it gives is no object. -/
  toPrimitive : Value → Hint → M W Value
  primitive : ∀ v h w r w', toPrimitive v h w = some (.ok r, w') → r.tag ≠ .obj
  /-- A new error object, of 20.5. -/
  error : ErrorKind → String → W → Value × W
  /-- 13.10.2 InstanceofOperator and HasProperty of 13.10.1, whose operand is an object -/
  instanceOf : Value → Value → M W Bool
  has : Value → Value → M W Bool
  perform : HostOp → List Value → M W Value

section
variable {W : Type} (h : Host W)

def fail {α : Type} (k : ErrorKind) (message : String) : M W α := fun w =>
  let (e, w) := h.error k message w
  some (.thr e, w)

/-- 7.1.1 ToPrimitive -/
def toPrimitive (v : Value) (hint : Hint) : M W Value :=
  match v with
  | .obj .. => h.toPrimitive v hint
  | v => pure v

/-- 7.1.4 ToNumber of what is no object -/
def primitiveToNumber : Value → M W Num
  | .undef => pure Num.nan
  | .null => pure Num.zero
  | .bool b => pure (if b then Num.ofNat 1 else Num.zero)
  | .num n => pure n
  | .str s => pure (stringToNumber s)
  | .big _ => fail h .type "Cannot convert a BigInt value to a number"
  | .sym _ => fail h .type "Cannot convert a Symbol value to a number"
  | _ => pure Num.nan

/-- 7.1.4 ToNumber -/
def toNumber (v : Value) : M W Num := do
  let p ← toPrimitive h v .number
  primitiveToNumber h p

/-- 7.1.3 ToNumeric: a Number or a BigInt -/
def toNumeric (v : Value) : M W Value := do
  let p ← toPrimitive h v .number
  match p with
  | .big i => pure (.big i)
  | p => do
    let n ← primitiveToNumber h p
    pure (.num n)

/-- 7.1.17 ToString of what is no object -/
def primitiveToString : Value → M W Str
  | .undef => pure (Str.of "undefined")
  | .null => pure (Str.of "null")
  | .bool b => pure (Str.of (if b then "true" else "false"))
  | .num n => pure (Str.of n.toText)
  | .str s => pure s
  | .big i => pure (Str.of (toString i))
  | .sym _ => fail h .type "Cannot convert a Symbol value to a string"
  | _ => pure #[]

/-- 7.1.17 ToString -/
def toStr (v : Value) : M W Str := do
  let p ← toPrimitive h v .string
  primitiveToString h p

/-- 13.15.3, steps 3 to 8, on two that are numeric -/
def numericOperator (op : BinOp) (l r : Value) : M W Value :=
  match l, r with
  | .num a, .num b => match op with
    | .add => pure (.num (a.add b))
    | .sub => pure (.num (a.sub b))
    | .mul => pure (.num (a.mul b))
    | .div => pure (.num (a.div b))
    | .mod => pure (.num (a.rem b))
    | .exp => pure (.num (a.pow b))
    | .band => pure (.num (a.band b))
    | .bor => pure (.num (a.bor b))
    | .bxor => pure (.num (a.bxor b))
    | .shl => pure (.num (a.shl b))
    | .shr => pure (.num (a.shr b))
    | .ushr => pure (.num (a.ushr b))
    | _ => pure .undef
  | .big a, .big b => match op with
    | .add => pure (.big (a + b))
    | .sub => pure (.big (a - b))
    | .mul => pure (.big (a * b))
    | .div => if b = 0 then fail h .range "Division by zero" else pure (.big (a.tdiv b))
    | .mod => if b = 0 then fail h .range "Division by zero" else pure (.big (a.tmod b))
    | .exp => if b < 0 then fail h .range "Exponent must be non-negative" else pure (.big (a ^ b.toNat))
    | .band => pure (.big (bigAnd a b))
    | .bor => pure (.big (bigOr a b))
    | .bxor => pure (.big (bigXor a b))
    | .shl => pure (.big (bigShl a b))
    | .shr => pure (.big (bigShl a (-b)))
    | .ushr => fail h .type "BigInts have no unsigned right shift, use >> instead"
    | _ => pure .undef
  | _, _ => fail h .type "Cannot mix BigInt and other types, use explicit conversions"

/-- 13.15.3 ApplyStringOrNumericBinaryOperator -/
def applyOperator (op : BinOp) (l r : Value) : M W Value :=
  if op = .add then do
    let lp ← toPrimitive h l .default
    let rp ← toPrimitive h r .default
    if lp.tag = .str ∨ rp.tag = .str then do
      let a ← primitiveToString h lp
      let b ← primitiveToString h rp
      pure (.str (a ++ b))
    else do
      let a ← toNumeric h lp
      let b ← toNumeric h rp
      numericOperator h op a b
  else do
    let a ← toNumeric h l
    let b ← toNumeric h r
    numericOperator h op a b

/-- 7.2.13 IsLessThan of two that are no objects, from step 3: `none` is undefined. -/
def lessPrimitive (x y : Value) : M W (Option Bool) :=
  match x, y with
  | .str a, .str b => pure (some (textLess a.toList b.toList))
  | .big a, .str b => pure ((stringToBigInt b).map (a < ·))
  | .str a, .big b => pure ((stringToBigInt a).map (· < b))
  | x, y => do
    let a ← toNumeric h x
    let b ← toNumeric h y
    match a, b with
    | .num a, .num b => pure (if a.isNaN || b.isNaN then none else some (a.lt b))
    | .big a, .big b => pure (some (a < b))
    | .big a, .num b => pure (if b.isNaN then none else some (bigAgainst a b == .lt))
    | .num a, .big b => pure (if a.isNaN then none else some (bigAgainst b a == .gt))
    | _, _ => pure none

/-- 7.2.13 IsLessThan -/
def isLessThan (x y : Value) (leftFirst : Bool) : M W (Option Bool) :=
  if leftFirst then do
    let px ← toPrimitive h x .number
    let py ← toPrimitive h y .number
    lessPrimitive h px py
  else do
    let py ← toPrimitive h y .number
    let px ← toPrimitive h x .number
    lessPrimitive h px py

/-- 7.2.15 IsLooselyEqual of two that are no objects -/
def looselyEqualPrimitive (x y : Value) : Bool :=
  if x.tag = y.tag then strictEqual x y else
  match x, y with
  | .null, .undef | .undef, .null => true
  | .big a, .str b | .str b, .big a => match stringToBigInt b with
    | some b => a == b
    | none => false
  | x, y => match toNum x, toNum y with
    | some (.num a), some (.num b) => a.eq b
    | some (.big a), some (.num b) | some (.num b), some (.big a) => !b.isNaN && bigAgainst a b == .eq
    | _, _ => false
where
  /-- What a Number, a BigInt, a String or a Boolean is taken for beside one of another type. -/
  toNum : Value → Option Value
    | .bool b => some (.num (if b then Num.ofNat 1 else Num.zero))
    | .str s => some (.num (stringToNumber s))
    | .num n => some (.num n)
    | .big i => some (.big i)
    | _ => none

/-- 7.2.15 IsLooselyEqual -/
def isLooselyEqual (x y : Value) : M W Bool :=
  match x.tag, y.tag with
  | .obj, .obj => pure (strictEqual x y)
  | .obj, .undef | .obj, .null | .undef, .obj | .null, .obj => pure false
  | .obj, _ => do
    let p ← h.toPrimitive x .default
    pure (looselyEqualPrimitive p y)
  | _, .obj => do
    let p ← h.toPrimitive y .default
    pure (looselyEqualPrimitive x p)
  | _, _ => pure (looselyEqualPrimitive x y)

/-- The operators of 13.6 - 13.12 on two values -/
def binary (op : BinOp) (l r : Value) : M W Value :=
  match op with
  | .seq => pure (.bool (strictEqual l r))
  | .sne => pure (.bool !(strictEqual l r))
  | .eq => do
    let b ← isLooselyEqual h l r
    pure (.bool b)
  | .ne => do
    let b ← isLooselyEqual h l r
    pure (.bool !b)
  | .lt => do
    let b ← isLessThan h l r true
    pure (.bool (b == some true))
  | .gt => do
    let b ← isLessThan h r l false
    pure (.bool (b == some true))
  | .le => do
    let b ← isLessThan h r l false
    pure (.bool (b == some false))
  | .ge => do
    let b ← isLessThan h l r true
    pure (.bool (b == some false))
  | .«in» =>
    if r.tag = .obj then do
      let b ← h.has r l
      pure (.bool b)
    else fail h .type "Cannot use 'in' operator to search for a key in a value that is no object"
  | .instanceOf =>
    if r.tag = .obj then do
      let b ← h.instanceOf l r
      pure (.bool b)
    else fail h .type "Right-hand side of 'instanceof' is not callable"
  | op => applyOperator h op l r

/-- The unary operators, 13.5 -/
def unary (op : UnOp) (v : Value) : M W Value :=
  match op with
  | .void => pure .undef
  | .not => pure (.bool !(toBoolean v))
  | .typeOf => pure (text (typeOf v))
  | .pos => do
    let n ← toNumber h v
    pure (.num n)
  | .neg => do
    let n ← toNumeric h v
    match n with
    | .big i => pure (.big (-i))
    | .num n => pure (.num n.neg)
    | v => pure v
  | .bnot => do
    let n ← toNumeric h v
    match n with
    | .big i => pure (.big (bigNot i))
    | .num n => pure (.num n.bnot)
    | v => pure v

/-- `++` and `--` on what ToNumeric gave (13.4) -/
def step (up : Bool) : Value → Value
  | .big i => .big (if up then i + 1 else i - 1)
  | .num n => .num (if up then n.add (Num.ofNat 1) else n.sub (Num.ofNat 1))
  | v => v

end

/-- What a running function asks to have done with values it has. -/
inductive Op where
  | bin (op : BinOp)
  | un (op : UnOp)
  | truthy                                 -- ToBoolean
  | nullish                                -- whether it is undefined or null
  | isUndef
  | isObject
  | toNumeric
  | step (up : Bool)                       -- of what ToNumeric gave
  | toKey                                  -- of a key, or a value and a key of it: what the key is, for more than one use of it
  | toStr                                  -- a substitution of a template (13.2.8.6)
  | concat                                 -- of two Strings
  | raise (k : ErrorKind) (message : String)
  | host (op : HostOp)
  deriving DecidableEq, Repr, Hashable

variable {W : Type}

/-- 7.1.19 ToPropertyKey of what is no object and no Symbol: its text -/
def keyText : Value → Option Str
  | .undef => some (Str.of "undefined")
  | .null => some (Str.of "null")
  | .bool b => some (Str.of (if b then "true" else "false"))
  | .num n => some (Str.of n.toText)
  | .str s => some s
  | .big i => some (Str.of (toString i))
  | _ => none

/-- An access by a key whose text is known is one by that text: `a[0]` is `a["0"]`. -/
def HostOp.named {V : Type} (key : V → Option Str) (op : HostOp) (args : List V) : HostOp × List V :=
  match op, args with
  | .getAt, [a, k] => match key k with
    | some s => (.get s, [a])
    | none => (op, args)
  | .setAt strict, [a, k, v] => match key k with
    | some s => (.set s strict, [a, v])
    | none => (op, args)
  | op, args => (op, args)

/-- Whether what it gives is its last operand, as an assignment does (13.15.2) -/
def HostOp.stores : HostOp → Bool
  | .set .. | .setAt .. => true
  | _ => false

def perform (h : Host W) : Op → List Value → M W Value
  | .bin op, [a, b] => binary h op a b
  | .un op, [a] => unary h op a
  | .truthy, [a] => pure (.bool (toBoolean a))
  | .nullish, [a] => pure (.bool (isNullish a))
  | .isUndef, [a] => pure (.bool (a == .undef))
  | .isObject, [a] => pure (.bool (a.tag = .obj))
  | .toNumeric, [a] => toNumeric h a
  | .step up, [a] => pure (step up a)
  | .toStr, [a] => do
    let s ← toStr h a
    pure (.str s)
  | .concat, [.str a, .str b] => pure (.str (a ++ b))
  | .raise k message, _ => fail h k message
  | .toKey, [k] => if k.tag = .obj then h.perform .toKey [k] else pure k
  | .toKey, [a, k] => if k.tag = .obj then h.perform .toKey [a, k] else pure k
  | .host op, args => do
    let (op, args) := op.named keyText args
    let v ← h.perform op args
    pure (if op.stores then args.getLastD .undef else v)
  | _, _ => pure .undef

end Js

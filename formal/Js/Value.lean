/-
The values of the language (ECMA-262 6.1), and what the standard says of one
that is not an object without running any code.
-/
import Js.Number
namespace Js

/-- The values. An object is told by a number, and whether it can be called is
told with it, since that never changes ([[Call]], 6.1.7.2). `record` is no value
of the language: it is a reference to an environment record (9.1), which a
running function has and nothing else can get. -/
inductive Value where
  | undef
  | null
  | bool (b : Bool)
  | num (n : Num)
  | str (s : Str)
  | big (i : Int)
  | sym (id : Nat)
  | obj (id : Nat) (callable : Bool)
  | record (id : Nat)
  deriving DecidableEq, Inhabited, Repr, Hashable

/-- The language types, `typeof`'s way of telling functions apart included. -/
inductive Tag where
  | undef | null | bool | num | str | big | sym | obj | record
  deriving DecidableEq, Repr, Hashable

def Value.tag : Value → Tag
  | .undef => .undef
  | .null => .null
  | .bool _ => .bool
  | .num _ => .num
  | .str _ => .str
  | .big _ => .big
  | .sym _ => .sym
  | .obj _ _ => .obj
  | .record _ => .record

def text (s : String) : Value := .str (Str.of s)

/-- 7.1.2 ToBoolean -/
def toBoolean : Value → Bool
  | .undef | .null => false
  | .bool b => b
  | .num n => !(n.isNaN || n.isZero)
  | .str s => s.size != 0
  | .big i => i != 0
  | _ => true

/-- 13.5.3.1, the table of `typeof` -/
def typeOf : Value → String
  | .undef => "undefined"
  | .null => "object"
  | .bool _ => "boolean"
  | .num _ => "number"
  | .str _ => "string"
  | .big _ => "bigint"
  | .sym _ => "symbol"
  | .obj _ callable => if callable then "function" else "object"
  | .record _ => "record"

/-- 7.2.14 IsStrictlyEqual -/
def strictEqual : Value → Value → Bool
  | .num a, .num b => a.eq b
  | a, b => a == b

/-- Whether it is `undefined` or `null`. -/
def isNullish : Value → Bool
  | .undef | .null => true
  | _ => false

/-- The integer a BigInt's text spells (7.1.14 StringToBigInt). -/
def stringToBigInt (s : Str) : Option Int :=
  let t := trimmed s.toList
  if t.isEmpty then some 0 else
  match withRadix t with
  | some (radix, rest) =>
    let (v, k, left) := digitsOf radix rest 0 0
    if k > 0 && left.isEmpty then some v else none
  | none =>
    let (negative, t) := match t with
      | 45 :: r => (true, r)
      | 43 :: r => (false, r)
      | r => (false, r)
    let (v, k, left) := digitsOf 10 t 0 0
    if k > 0 && left.isEmpty then some (if negative then -(v : Int) else v) else none

/-- IsLessThan of two Strings (7.2.13, 3): by code units. -/
def textLess : List UInt16 → List UInt16 → Bool
  | _, [] => false
  | [], _ :: _ => true
  | a :: as, b :: bs => a < b || (a == b && textLess as bs)

/-- A BigInt against a Number that is not NaN: whether they are in the order `lt`,
of their mathematical values. -/
def bigAgainst (i : Int) (n : Num) : Ordering :=
  if n.isInfinite then (if n.isNegative then .gt else .lt)
  else
    let (m, e) := n.parts
    let a : Int := if n.isNegative then -(m : Int) else m
    -- a * 2 ^ (e - 1074)
    if e ≥ 1074 then compare i (a * 2 ^ (e - 1074)) else compare (i * 2 ^ (1074 - e)) a

/- The bits of BigInts (6.1.6.2.17 - 6.1.6.2.20), in two's complement without end. -/
def bigAnd (a b : Int) : Int := match a, b with
  | .ofNat a, .ofNat b => .ofNat (a &&& b)
  | .ofNat a, .negSucc b => .ofNat (a ^^^ (a &&& b))
  | .negSucc a, .ofNat b => .ofNat (b ^^^ (b &&& a))
  | .negSucc a, .negSucc b => .negSucc (a ||| b)
def bigNot (a : Int) : Int := -a - 1
def bigOr (a b : Int) : Int := bigNot (bigAnd (bigNot a) (bigNot b))
def bigXor (a b : Int) : Int := match a, b with
  | .ofNat a, .ofNat b => .ofNat (a ^^^ b)
  | .ofNat a, .negSucc b => .negSucc (a ^^^ b)
  | .negSucc a, .ofNat b => .negSucc (a ^^^ b)
  | .negSucc a, .negSucc b => .ofNat (a ^^^ b)
def bigShl (a b : Int) : Int := if b ≥ 0 then a * 2 ^ b.toNat else Int.fdiv a (2 ^ (-b).toNat)

end Js

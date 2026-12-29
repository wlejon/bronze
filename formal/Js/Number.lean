/-
The Number type of ECMA-262 (6.1.6.1), and the conversions between Numbers and
text (6.1.6.1.20, 7.1.4.1). A Number is its 64 bits, with one NaN. The four
operations of IEEE 754 are the processor's, through Lean's `Float`; what a
processor does not give correctly rounded is worked out here on integers.
-/
namespace Js

/-- A string is a sequence of 16-bit code units (6.1.4). -/
abbrev Str := Array UInt16

def Str.of (s : String) : Str :=
  s.toList.foldl (init := #[]) fun out c =>
    let n := c.toNat
    if n < 0x10000 then out.push n.toUInt16
    else (out.push (0xD800 + (n - 0x10000) / 0x400).toUInt16).push (0xDC00 + (n - 0x10000) % 0x400).toUInt16

/-- For showing one: a lone surrogate is shown as U+FFFD. -/
def Str.shown (s : Str) : String := go s.toList ""
where
  go : List UInt16 → String → String
    | [], out => out
    | [a], out => out.push (one a)
    | a :: b :: rest, out =>
      if 0xD800 ≤ a ∧ a < 0xDC00 ∧ 0xDC00 ≤ b ∧ b < 0xE000 then
        go rest (out.push (Char.ofNat (0x10000 + (a.toNat - 0xD800) * 0x400 + (b.toNat - 0xDC00))))
      else go (b :: rest) (out.push (one a))
  one (u : UInt16) : Char := if 0xD800 ≤ u ∧ u < 0xE000 then Char.ofNat 0xFFFD else Char.ofNat u.toNat

structure Num where
  bits : UInt64
  deriving DecidableEq, Inhabited, Repr, Hashable

namespace Num

def nan : Num := ⟨0x7FF8000000000000⟩
def toFloat (n : Num) : Float := Float.ofBits n.bits
def ofFloat (f : Float) : Num := if f.isNaN then nan else ⟨f.toBits⟩

def zero : Num := ⟨0⟩
def negZero : Num := ⟨0x8000000000000000⟩
def infinity : Num := ⟨0x7FF0000000000000⟩
def negInfinity : Num := ⟨0xFFF0000000000000⟩

def isNaN (n : Num) : Bool := n.toFloat.isNaN
def isNegative (n : Num) : Bool := n.bits >>> 63 == 1
def magnitude (n : Num) : UInt64 := n.bits &&& 0x7FFFFFFFFFFFFFFF
def isInfinite (n : Num) : Bool := n.magnitude == infinity.bits
def isFinite (n : Num) : Bool := n.magnitude < infinity.bits
def isZero (n : Num) : Bool := n.magnitude == 0

/-- A finite Number's magnitude as `m * 2 ^ (e - 1074)`. -/
def parts (n : Num) : Nat × Nat :=
  let e := ((n.bits >>> 52) &&& 0x7FF).toNat
  let m := (n.bits &&& 0xFFFFFFFFFFFFF).toNat
  if e == 0 then (m, 0) else (m + 0x10000000000000, e - 1)

/-- The Number nearest `n / d`, ties to even: 𝔽(x) of 6.1.6.1. `d` is not 0. -/
def ofRatio (negative : Bool) (n d : Nat) : Num :=
  let sign : UInt64 := if negative then 0x8000000000000000 else 0
  if n == 0 then ⟨sign⟩ else
  -- `e` such that n / d / 2^(e - 1074) is in [2^52, 2^53), or e = 0
  let guess : Int := (Nat.log2 n : Int) - Nat.log2 d - 52 + 1074
  let scaled (e : Nat) : Nat × Nat := if e ≤ 1074 then (n * 2 ^ (1074 - e), d) else (n, d * 2 ^ (e - 1074))
  let e := guess.toNat
  let (a, b) := scaled e
  let e := if a / b < 0x10000000000000 then e - 1 else if a / b ≥ 0x20000000000000 then e + 1 else e
  let (a, b) := scaled e
  let q := a / b
  let r := a % b
  let q := if 2 * r > b ∨ (2 * r == b ∧ q % 2 == 1) then q + 1 else q
  let (q, e) := if q ≥ 0x20000000000000 then (q / 2, e + 1) else (q, e)
  if q < 0x10000000000000 then ⟨sign ||| q.toUInt64⟩
  else if e + 1 ≥ 0x7FF then ⟨sign ||| infinity.bits⟩
  else ⟨sign ||| ((e + 1).toUInt64 <<< 52) ||| (q - 0x10000000000000).toUInt64⟩

def ofInt (i : Int) : Num := ofRatio (i < 0) i.natAbs 1
def ofNat (n : Nat) : Num := ofRatio false n 1

/-- A finite Number without its fraction (`truncate`, 5.2.5). -/
def truncated (n : Num) : Int :=
  let (m, e) := n.parts
  let a := if e ≥ 1074 then m * 2 ^ (e - 1074) else m / 2 ^ (1074 - e)
  if n.isNegative then -a else a

def isIntegral (n : Num) : Bool :=
  let (m, e) := n.parts
  n.isFinite && (e ≥ 1074 || m % 2 ^ (1074 - e) == 0)

/- 6.1.6.1.1 - 6.1.6.1.8 -/
def neg (n : Num) : Num := if n.isNaN then nan else ⟨n.bits ^^^ 0x8000000000000000⟩
def add (a b : Num) : Num := ofFloat (a.toFloat + b.toFloat)
def sub (a b : Num) : Num := ofFloat (a.toFloat - b.toFloat)
def mul (a b : Num) : Num := ofFloat (a.toFloat * b.toFloat)
def div (a b : Num) : Num := ofFloat (a.toFloat / b.toFloat)

/-- 6.1.6.1.6 Number::remainder -/
def rem (n d : Num) : Num :=
  if n.isNaN || d.isNaN then nan
  else if n.isInfinite then nan
  else if d.isInfinite then n
  else if d.isZero then nan
  else if n.isZero then n
  else
    let (a, i) := n.parts
    let (b, j) := d.parts
    let k := min i j
    let r := (a * 2 ^ (i - k)) % (b * 2 ^ (j - k))
    if k ≥ 1074 then ofRatio n.isNegative (r * 2 ^ (k - 1074)) 1 else ofRatio n.isNegative r (2 ^ (1074 - k))

/-- 6.1.6.1.3 Number::exponentiate; where the standard leaves the answer to the
implementation it is the C library's. -/
def pow (b e : Num) : Num :=
  if e.isNaN then nan
  else if e.isZero then ofNat 1
  else if e.isInfinite && b.magnitude == (ofNat 1).bits then nan
  else ofFloat (Float.pow b.toFloat e.toFloat)

/-- 6.1.6.1.12 Number::lessThan, of two that are not NaN. -/
def lt (a b : Num) : Bool := a.toFloat < b.toFloat
/-- 6.1.6.1.13 Number::equal -/
def eq (a b : Num) : Bool := a.toFloat == b.toFloat

/-- 7.1.6 ToInt32 and 7.1.7 ToUint32: the integer modulo 2^32. -/
def toUint32 (n : Num) : UInt32 := if n.isFinite then UInt32.ofNat (n.truncated % 4294967296).toNat else 0
def ofUint32 (u : UInt32) : Num := ofNat u.toNat
def ofInt32 (u : UInt32) : Num := if u < 0x80000000 then ofNat u.toNat else ofInt ((u.toNat : Int) - 4294967296)

/- 6.1.6.1.9 - 6.1.6.1.11, 6.1.6.1.16 - 6.1.6.1.19 -/
def shl (a b : Num) : Num := ofInt32 (a.toUint32 <<< (b.toUint32 &&& 31))
def ushr (a b : Num) : Num := ofUint32 (a.toUint32 >>> (b.toUint32 &&& 31))
def shr (a b : Num) : Num := ofInt32 (a.toUint32.toInt32 >>> (b.toUint32 &&& 31).toInt32).toUInt32
def band (a b : Num) : Num := ofInt32 (a.toUint32 &&& b.toUint32)
def bor (a b : Num) : Num := ofInt32 (a.toUint32 ||| b.toUint32)
def bxor (a b : Num) : Num := ofInt32 (a.toUint32 ^^^ b.toUint32)
def bnot (a : Num) : Num := ofInt32 (~~~ a.toUint32)

/-- The digits of Number::toString's step 5: the least `k`, and of those the `s`
nearest the Number, with `s * 10 ^ (n - k)` the Number. As (s, k, n). -/
def digits (x : Num) : Nat × Nat × Int :=
  let (m, e) := x.parts
  -- the Number is num / den
  let (num, den) := if e ≥ 1074 then (m * 2 ^ (e - 1074), 1) else (m, 2 ^ (1074 - e))
  -- 10^(n-1) ≤ num / den < 10^n
  let below (n : Int) : Bool := if n ≥ 0 then num < den * 10 ^ n.toNat else num * 10 ^ (-n).toNat < den
  let guess : Int := ((Nat.log2 num : Int) - Nat.log2 den) * 30103 / 100000 - 1
  let n := (List.range 5).foldl (init := guess + 5) fun best (i : Nat) => if below (guess + 4 - i) then guess + 4 - i else best
  let back (s : Nat) (k : Nat) : Bool :=
    let p := n - k
    ofRatio false (if p ≥ 0 then s * 10 ^ p.toNat else s) (if p ≥ 0 then 1 else 10 ^ (-p).toNat) == ⟨x.magnitude⟩
  let rec find (k : Nat) (left : Nat) : Nat × Nat × Int :=
    let p := (k : Int) - n
    let (a, b) := if p ≥ 0 then (num * 10 ^ p.toNat, den) else (num, den * 10 ^ (-p).toNat)
    let q := a / b
    let r := a % b
    let near := if 2 * r > b ∨ (2 * r == b ∧ q % 2 == 1) then q + 1 else q
    match left with
    | 0 => (near, k, n)
    | left + 1 =>
      if near < 10 ^ k && back near k then (near, k, n)
      else if near == 10 ^ k && back near k then (1, 1, n + 1)
      else if back q k then (q, k, n)
      else if q + 1 < 10 ^ k && back (q + 1) k then (q + 1, k, n)
      else find (k + 1) left
  find 1 16

/-- 6.1.6.1.20 Number::toString, radix 10 -/
def toText (x : Num) : String :=
  if x.isNaN then "NaN"
  else if x.isZero then "0"
  else
    let sign := if x.isNegative then "-" else ""
    if x.isInfinite then sign ++ "Infinity" else
    let (s, k, n) := x.digits
    let text := toString s
    let zeros (c : Int) : String := "".pushn '0' c.toNat
    let head (c : Nat) := String.ofList (text.toList.take c)
    let tail (c : Nat) := String.ofList (text.toList.drop c)
    sign ++
      if k ≤ n ∧ n ≤ 21 then text ++ zeros (n - k)
      else if 0 < n ∧ n ≤ 21 then head n.toNat ++ "." ++ tail n.toNat
      else if -6 < n ∧ n ≤ 0 then "0." ++ zeros (-n) ++ text
      else
        let e := n - 1
        let power := (if e < 0 then "e-" else "e+") ++ toString e.natAbs
        if k == 1 then text ++ power else head 1 ++ "." ++ tail 1 ++ power

end Num

/-- WhiteSpace and LineTerminator (12.2, 12.3). -/
def isSpace (u : UInt16) : Bool :=
  (9 ≤ u && u ≤ 13) || u == 32 || u == 0xA0 || u == 0x1680 || (0x2000 ≤ u && u ≤ 0x200A) || u == 0x2028 || u == 0x2029 ||
    u == 0x202F || u == 0x205F || u == 0x3000 || u == 0xFEFF

def trimmed (s : List UInt16) : List UInt16 :=
  ((s.dropWhile isSpace).reverse.dropWhile isSpace).reverse

def digitOf (radix : Nat) (u : UInt16) : Option Nat :=
  let n := u.toNat
  let d := if 48 ≤ n ∧ n ≤ 57 then n - 48 else if 97 ≤ n ∧ n ≤ 122 then n - 87 else if 65 ≤ n ∧ n ≤ 90 then n - 55 else 99
  if d < radix then some d else none

/-- The leading digits: their value, how many, and the rest. -/
def digitsOf (radix : Nat) : List UInt16 → Nat → Nat → Nat × Nat × List UInt16
  | [], v, k => (v, k, [])
  | u :: rest, v, k => match digitOf radix u with
    | some d => digitsOf radix rest (v * radix + d) (k + 1)
    | none => (v, k, u :: rest)

/-- What is left of a text once a `0x`, `0o` or `0b` is taken off, and its radix. -/
def withRadix : List UInt16 → Option (Nat × List UInt16)
  | 48 :: x :: rest =>
    if x == 120 || x == 88 then some (16, rest) else if x == 111 || x == 79 then some (8, rest)
    else if x == 98 || x == 66 then some (2, rest) else none
  | _ => none

/-- 7.1.4.1.1 StringToNumber -/
def stringToNumber (s : Str) : Num :=
  let t := trimmed s.toList
  if t.isEmpty then Num.zero else
  match withRadix t with
  | some (radix, rest) =>
    let (v, k, left) := digitsOf radix rest 0 0
    if k > 0 && left.isEmpty then Num.ofNat v else Num.nan
  | none =>
    let (negative, t) := match t with
      | 45 :: r => (true, r)
      | 43 :: r => (false, r)
      | r => (false, r)
    if t == "Infinity".toList.map (·.toNat.toUInt16) then (if negative then Num.negInfinity else Num.infinity) else
    let (v, k, t) := digitsOf 10 t 0 0
    let (v, fraction, t) := match t with
      | 46 :: r => digitsOf 10 r v 0
      | r => (v, 0, r)
    if k + fraction == 0 then Num.nan else
    let power : Option Int := match t with
      | [] => some 0
      | e :: r =>
        if e != 101 && e != 69 then none else
        let (minus, r) := match r with
          | 45 :: r => (true, r)
          | 43 :: r => (false, r)
          | r => (false, r)
        let (p, n, left) := digitsOf 10 r 0 0
        if n > 0 && left.isEmpty then some (if minus then -(p : Int) else p) else none
    match power with
    | none => Num.nan
    | some p =>
      let p := p - fraction
      -- no Number is so large, or so near 0
      if v == 0 then (if negative then Num.negZero else Num.zero)
      else if p > 400 then (if negative then Num.negInfinity else Num.infinity)
      else if p < -(400 + (k + fraction : Int)) then (if negative then Num.negZero else Num.zero)
      else if p ≥ 0 then Num.ofRatio negative (v * 10 ^ p.toNat) 1 else Num.ofRatio negative v (10 ^ (-p).toNat)

end Js

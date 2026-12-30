/-
The text bronze writes functions out in (src/check/js_export.h), as a tree of
atoms and lists.
-/
import Js.Number
namespace Js

inductive Sx where
  | word (s : String)
  | text (s : Str)
  | num (n : Num)
  | nat (n : Nat)
  | int (i : Int)                 -- one below zero
  | list (xs : List Sx)
  deriving Inhabited

namespace Sx

def isSpace (b : UInt8) : Bool := b == 32 || b == 10 || b == 13
def isEnd (b : UInt8) : Bool := isSpace b || b == 40 || b == 41

partial def skip (s : ByteArray) (i : Nat) : Nat :=
  if h : i < s.size then
    if isSpace s[i] then skip s (i + 1)
    else if s[i] == 59 then comment (i + 1)
    else i
  else i
where
  comment (i : Nat) : Nat := if h : i < s.size then if s[i] == 10 then skip s (i + 1) else comment (i + 1) else i

partial def atomEnd (s : ByteArray) (i : Nat) : Nat :=
  if h : i < s.size then if isEnd s[i] then i else atomEnd s (i + 1) else i

def digit (b : UInt8) : Option Nat := if 48 ≤ b && b ≤ 57 then some (b.toNat - 48) else none
def hex (b : UInt8) : Option Nat := if 97 ≤ b && b ≤ 102 then some (b.toNat - 87) else digit b

def number (s : ByteArray) (i j : Nat) : Option Nat :=
  if i ≥ j then none else (List.range (j - i)).foldl (fun n k => do return (← n) * 10 + (← digit (s.get! (i + k)))) (some 0)

def units (s : ByteArray) (i j : Nat) : Option Str :=
  if (j - i) % 4 ≠ 0 then none else
  (List.range ((j - i) / 4)).foldl (init := some #[]) fun out k => do
    let at_ (d : Nat) := hex (s.get! (i + 4 * k + d))
    return (← out).push (UInt16.ofNat (((← at_ 0) * 16 + (← at_ 1)) * 256 + (← at_ 2) * 16 + (← at_ 3)))

def atom (s : ByteArray) (i j : Nat) : Except String Sx :=
  let first := s.get! i
  let bad := .error s!"a word that is none, at byte {i}"
  if first == 39 then match units s (i + 1) j with
    | some u => .ok (.text u)
    | none => bad
  else if first == 35 then match number s (i + 1) j with
    | some n => if n < 2 ^ 64 then .ok (.num ⟨UInt64.ofNat n⟩) else bad
    | none => bad
  else match number s i j with
    | some n => .ok (.nat n)
    | none => match if first == 45 then number s (i + 1) j else none with
      | some n => .ok (.int (-(n : Int)))
      | none => match String.fromUTF8? (s.extract i j) with
        | some w => .ok (.word w)
        | none => bad

/-- One tree, and where it ends -/
partial def read (s : ByteArray) (i : Nat) : Except String (Sx × Nat) :=
  let i := skip s i
  if i ≥ s.size then .error "the text ends too soon"
  else if s.get! i == 40 then go (i + 1) []
  else if s.get! i == 41 then .error s!"a list that ends without a beginning, at byte {i}"
  else
    let j := atomEnd s i
    (atom s i j).map (·, j)
where
  go (i : Nat) (back : List Sx) : Except String (Sx × Nat) :=
    let i := skip s i
    if i < s.size && s.get! i == 41 then .ok (.list back.reverse, i + 1)
    else do
      let (x, j) ← read s i
      go j (x :: back)

/-- All there are -/
partial def readAll (s : ByteArray) (i : Nat := 0) (out : Array Sx := #[]) : Except String (Array Sx) :=
  let i := skip s i
  if i ≥ s.size then .ok out else do
    let (x, j) ← read s i
    readAll s j (out.push x)

/-- The text cut before each line that begins so -/
def cut (s before : ByteArray) : Array ByteArray := Id.run do
  let mut out := #[]
  let mut start := 0
  for i in [1:s.size] do
    if s.get! (i - 1) == 10 && s.get! i == before.get! 0 && (s.extract i (i + before.size)) == before then
      out := out.push (s.extract start i)
      start := i
  return out.push (s.extract start s.size)

end Sx
end Js

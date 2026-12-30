/-
The third checker: `follows` compares two readings of the same compiled code as
it runs. The first (Read.lean) has a few steps at another place than the code
has them, where the source has its own; the second has each where it is.

Three things explain all the difference it takes. Something new may be made by
the second before the first makes it: until then nothing has it (`Pending`).
And the first may have looked something up that is always the same, where the
second looks it up when it needs it (`Fact.fixed`). And the second may give a
function it calls by its name `undefined` besides, at the end (`fewer`).
-/
import Js.Il
import Js.Erase
namespace Js.Moves
open Il

/-- The objects of the language whose methods are as they were made for good: bronze has them read-only -/
def builtIns : List String := ["Math", "Object", "JSON", "Number", "String", "Array", "Reflect", "Symbol", "Promise", "BigInt", "Date", "Atomics",
  "Boolean", "RegExp", "Map", "Set", "WeakMap", "WeakSet", "Function", "Proxy", "ArrayBuffer", "DataView", "Error", "Float64Array", "Float32Array",
  "Int32Array", "Uint32Array", "Int16Array", "Uint16Array", "Int8Array", "Uint8Array", "Uint8ClampedArray", "BigInt64Array", "BigUint64Array"]

/-- What the platform does at once that is to make something new of what it is given, and nothing else -/
def makesNew (x : String) : Bool := x.startsWith "object" || x.startsWith "array"

/-- What makes a class of a function -/
def classes : List String := ["class", "class extending"]

def prototypeOfClass : String := "prototype of the class"
def prototypeKey : Str := Str.of "prototype"

/-- Something that the second has made and the first has not: where it is, and what makes it -/
structure Pending where
  d : Nat
  o : Op
  args : List Nat
  deriving DecidableEq, Repr

inductive Fact where
  | callable (d : Nat)                    -- it is the object of a function
  | fixed (o : Nat) (m : Str) (f : Nat)   -- `m` of what is in `o` is always the same, and the first has it in `f`
  | blank (d : Nat)                       -- the second has `undefined` there
  deriving DecidableEq, Repr

/-- What is known between two instructions. The two have the same in every register that is not in `off`. -/
structure Now where
  pend : List Pending := []               -- the oldest first
  off : List Nat
  facts : List Fact := []
  deriving Repr

def Fact.of (d : Nat) : Fact → Bool
  | .callable e | .blank e => e = d
  | .fixed o _ f => o = d || f = d

/-- What is still known when something else is in `d` -/
def forget (facts : List Fact) (d : Nat) : List Fact := facts.filter fun f => !f.of d

def isNew : Op → Bool
  | .host (.closure _) => true
  | .host (.plain x) => makesNew x
  | _ => false

/-- What is known of the object that an operation gives -/
def gives (o : Op) (d : Nat) : List Fact := match o with
  | .host (.closure _) => [.callable d]
  | _ => []

/-- What is known after an instruction that both do -/
def learns : Ins → List Fact
  | .op d o _ => gives o d
  | .const d .undef => [.blank d]
  | _ => []

/-- Whether `d` may be written: nothing that is waited for is there, or made of what is -/
def Now.free (s : Now) (n d : Nat) : Bool := d < n && s.pend.all fun p => p.d ≠ d && !p.args.contains d

section
variable (real : Bool) (n : Nat) (hid : List Nat) (caught : Option (List Fact))

/-- Where something may be thrown that is caught here: what comes then does not know of what is not the same, and knows `caught`. -/
def Now.throws (s : Now) : Bool := match caught with
  | none => true
  | some k => s.off.all hid.contains && k.all s.facts.contains

/-- The first makes what the second has made. -/
def late (s : Now) : List Ins → Option (Now × Nat × Nat)
  | .op d o args :: _ => match s.pend with
    | p :: pend =>
      if p = ⟨d, o, args⟩ && !args.any s.off.contains && d < n then
        some ({ pend, off := s.off.filter (· ≠ d), facts := gives o d ++ forget s.facts d }, 1, 0)
      else none
    | [] => none
  | _ => none

/-- The first looks something up besides that is always the same: a method of a built-in object, or the prototype of a class. -/
def looks (s : Now) : List Ins → List Ins → Option (Now × Nat × Nat)
  | .op o (.host (.global x)) [] :: .op f (.host (.get m)) [o'] :: _, y :: _ =>
    if y = .op o (.host (.global x)) [] && o' = o && f ≠ o && builtIns.contains x && s.free n o && s.free n f then
      some ({ s with off := f :: s.off.filter (· ≠ o), facts := .fixed o m f :: forget (forget s.facts o) f }, 2, 1)
    else none
  | .op d (.host (.plain x)) (a :: args) :: .op f (.host (.plain y)) [d'] :: _, z :: _ =>
    if z = .op d (.host (.plain x)) (a :: args) && d' = d && f ≠ d && classes.contains x && y = prototypeOfClass && s.facts.contains (.callable a) &&
        !(a :: args).any s.off.contains && s.free n d && s.free n f then
      some ({ s with off := f :: s.off.filter (· ≠ d), facts := .fixed d prototypeKey f :: forget (forget s.facts d) f }, 2, 1)
    else none
  | _, _ => none

/-- The second looks up what the first has. -/
def found (s : Now) : List Ins → List Ins → Option (Now × Nat × Nat)
  | as, .op d (.host (.get m)) [o] :: _ =>
    if s.facts.contains (.fixed o m d) && !s.off.contains o && s.free n d then some ({ s with off := s.off.filter (· ≠ d), facts := forget s.facts d }, 0, 1)
    else match as with
    | .move d' f :: _ => if d' = d && s.facts.contains (.fixed o m f) && !s.off.contains o && s.free n d then
        some ({ s with off := s.off.filter (· ≠ d), facts := forget s.facts d }, 1, 1) else none
    | _ => none
  | _, _ => none

/-- The second makes something new, and the first does not yet. -/
def early (s : Now) : List Ins → Option (Now × Nat × Nat)
  | .op d o args :: _ => if isNew o && s.free n d && !args.contains d then
      some ({ pend := s.pend ++ [⟨d, o, args⟩], off := d :: s.off, facts := forget s.facts d }, 0, 1) else none
  | _ => none

/-- Both do the same. -/
def same (s : Now) : List Ins → List Ins → Option (Now × Nat × Nat)
  | x :: _, y :: _ =>
    if x ≠ y || !Erase.literal x || (Erase.reads x).any s.off.contains || !s.throws hid caught then none else match Erase.writes x with
    | none => some (s, 1, 1)
    | some d => if s.free n d then some ({ s with off := s.off.filter (· ≠ d), facts := learns x ++ forget s.facts d }, 1, 1) else none
  | _, _ => none

/-- Both run the code of a function, and what the second gives it besides is `undefined`, as is a parameter that is given nothing. With `real`,
that is what a call by a name is. -/
def fewer (s : Now) : List Ins → List Ins → Option (Now × Nat × Nat)
  | .op d (.host (.direct g)) args :: as, .op d' (.host (.direct g')) args' :: _ =>
    if real && d' = d && g' = g && 3 ≤ args.length && args' = args ++ args'.drop args.length && (args'.drop args.length).all fun r => s.facts.contains (.blank r) then
      same n hid caught s (.op d (.host (.direct g)) args :: as) [.op d (.host (.direct g)) args]
    else none
  | _, _ => none

def next (s : Now) (a b : List Ins) : Option (Now × Nat × Nat) :=
  (if a.take 2 = b.take 2 then same n hid caught s a b else none) <|> late n s a <|> looks n s a b <|> found n s a b <|> same n hid caught s a b <|> early n s b <|> fewer real n hid caught s a b

def body : Nat → Now → List Ins → List Ins → Option Now
  | 0, _, _, _ => none
  | fuel + 1, s, a, b =>
    if a.isEmpty && b.isEmpty then some s else match next real n hid caught s a b with
    | some (s, i, j) => body fuel s (a.drop i) (b.drop j)
    | none => none

end

section
variable (real : Bool) (n : Nat) (hid : List Nat) (knows : Array (List Fact))

/-- What is known where a block begins -/
def begins (k : Nat) : List Fact := (knows[k]?).getD []

def target (s : Now) (t : Target) : Bool := !t.args.any s.off.contains && (begins knows t.block).all s.facts.contains

def goes (s : Now) : Last → Last → Bool
  | .jump t, .jump t' => t = t' && target knows s t
  | .br (.truthy a) yes no, .br (.truthy a') yes' no' | .br (.nullish a) yes no, .br (.nullish a') yes' no' =>
    a = a' && yes = yes' && no = no' && target knows s yes && target knows s no && !s.off.contains a
  | .ret a, .ret a' => a = a' && !s.off.contains a
  | .thr a, .thr a' => a = a' && !s.off.contains a
  | _, _ => false

def block (k : Nat) (a b : Block) : Bool :=
  let caught := a.handler.map (begins knows)
  a.params = b.params && a.handler = b.handler && a.params.all (fun p => p < n && (begins knows k).all fun f => !f.of p) &&
  match body real n hid caught (a.body.size + b.body.size + 1) { off := hid, facts := begins knows k } a.body.toList b.body.toList with
  | some s => s.pend.isEmpty && s.throws hid (some []) && s.throws hid caught && goes knows s a.last b.last
  | none => false

/-- The second reading does what the first does. `hid` is the registers of which nothing is known where a block begins, and `knows` what is. -/
def follows (a b : Func) : Bool :=
  a.this = b.this && a.values = n && b.values = n && a.params = b.params && a.params.all (· < n) && a.blocks.size = b.blocks.size && (begins knows 0).isEmpty &&
  (List.range a.blocks.size).all fun k => match a.blocks[k]?, b.blocks[k]? with
    | some x, some y => block real n hid knows k x y
    | _, _ => false

end

/-! ## Guesses, that `follows` checks -/

/-- The registers that are not the same at the end of a block, or where something may be thrown that is caught -/
def differs (real : Bool) (n : Nat) (caught : Bool) : Nat → Now → List Ins → List Ins → List Nat
  | 0, s, _, _ => s.off
  | fuel + 1, s, a, b => match next real n [] none s a b with
    | some (t, i, j) => (if caught && i = 1 && j = 1 then s.off else []) ++ differs real n caught fuel t (a.drop i) (b.drop j)
    | none => s.off

def ways : Last → List Nat
  | .jump t => [t.block]
  | .br _ yes no => [yes.block, no.block]
  | _ => []

/-- The classes of which the prototype is known where each block begins: those that were made on every way there -/
def classesKnown (a : Func) : Array (List Fact) := Id.run do
  let made := a.blocks.map fun b => (b.body.toList.zip (b.body.toList.drop 1)).filterMap fun
    | (.op d (.host (.plain _)) _, .op f (.host (.plain y)) [d']) => if d' = d && y = prototypeOfClass then some (Fact.fixed d prototypeKey f) else none
    | _ => none
  let all := made.toList.flatten
  let mut knows := (Array.replicate a.blocks.size all).setIfInBounds 0 []
  if all.isEmpty then return knows
  for _ in List.range (a.blocks.size + 1) do
    let before := knows
    for (b, k) in a.blocks.zipIdx do
      let now := begins knows k
      let after := now ++ (made[k]?).getD []
      for t in ways b.last do knows := knows.modify t (·.filter after.contains)
      if let some h := b.handler then knows := knows.modify h (·.filter now.contains)
    if knows = before then break
  return knows

def guess (real : Bool) (a b : Func) : List Nat × Array (List Fact) :=
  let knows := if a.blocks.map (·.body) = b.blocks.map (·.body) then #[] else classesKnown a
  (((a.blocks.toList.zip b.blocks.toList).zipIdx.flatMap fun ((x, y), k) =>
    differs real a.values x.handler.isSome (x.body.size + y.body.size + 1) { off := [], facts := begins knows k } x.body.toList y.body.toList).eraseDups, knows)

/-- Where it stops, for a person to read -/
def stopsAt (real : Bool) (a b : Func) : String := Id.run do
  let (hid, knows) := guess real a b
  for ((x, y), k) in (a.blocks.toList.zip b.blocks.toList).zipIdx do
    if block real a.values hid knows k x y then continue
    let mut s : Now := { off := hid, facts := begins knows k }
    let mut as := x.body.toList
    let mut bs := y.body.toList
    for _ in List.range (as.length + bs.length + 1) do
      match next real a.values hid (x.handler.map (begins knows)) s as bs with
      | some (t, i, j) => s := t; as := as.drop i; bs := bs.drop j
      | none => break
    return s!"{repr (as.take 3)} / {repr (bs.take 3)} with {repr s}, hid {hid}".replace "\n" " "
  return "its form"

end Js.Moves

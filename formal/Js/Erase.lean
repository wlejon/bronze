/-
Compiled code calls functions by their names: it runs the code of one with a
scope, and has no object of it. `accept` is given another reading, in which each
such function has an object, kept in a slot of a record that only this reading
has, and a call by its name is a call of that object.

`erases` compares the two readings of a function, a few instructions at a time.
What it goes by is found by `layouts` (Layout.lean) and is only looked at here:

- the registers that are only for the objects (`Layout.hidden`), which nothing
  else may read or write;
- `ups`: that so many records out from one register is the record in another;
- `homes`: of each function that is kept, the record it is made in;
- `needs`: of each function that is called and was kept by a function further
  out, where that is.
-/
import Js.Il
namespace Js.Erase
open Il

/-- A function that is called by its name and kept further out: in which slot of the record so many out from the one that is given, how many
records out from this function's scope the one is that its home is counted from, and how many further out its home is -/
structure Need where
  fn : Nat
  out : Nat
  slot : Nat
  up : Nat
  home : Nat
  deriving DecidableEq, Repr

structure Home where
  fn : Nat
  base : Nat           -- the register
  up : Nat             -- so many records out from what is in it
  deriving DecidableEq, Repr, Inhabited

/-- What is known of a function -/
structure Layout where
  top : Bool
  hasScope : Bool      -- whether a call gives it a scope
  values : Nat
  env : Nat            -- the register of that
  given : Nat          -- the record of what is kept around it, or the module's
  own : Option Nat     -- the record of what it keeps
  held : Nat
  called : Nat
  level : Nat          -- how many records of kept functions there are from the one it is given to the module's
  homes : List Home    -- of what it keeps, by the slots
  ups : List (Nat × Nat × Nat)   -- (r, b, n): n out from `r` is `b`
  needs : List Need
  known : List (List Nat)        -- of each block, the registers that have a record as it begins
  deriving Inhabited

namespace Layout
variable (l : Layout)

def hidden (r : Nat) : Bool := r = l.held || r = l.called || l.own = some r || (!l.hasScope && r = l.env) || (!l.top && r = l.given)

/-- Whether other things may be counted from the register, which has to stay what it is -/
def stable (r : Nat) : Bool := r = l.env || (l.own.isSome && (r = l.given || l.homes.any (·.base = r)))

def counted (r : Nat) : Bool := l.ups.any (·.1 = r)

/-- Whether anything may be written to the register at any time -/
def free (r : Nat) : Bool := r < l.values && !l.hidden r && !l.stable r && !l.counted r

/-- `b` is `n` records out from `r`, where that is known. -/
def upTo (known : List Nat) (r b n : Nat) : Bool := (r = b && n = 0) || (known.contains r && l.ups.contains (r, b, n))

/-- A register that is only for functions' objects -/
def apart (r : Nat) : Bool := r < l.values && r ≠ l.given && r ≠ l.env && !l.stable r && !l.counted r

def sound : Bool := l.apart l.held && l.apart l.called && l.held ≠ l.called &&
  (match l.own with
    | some o => l.apart o && o ≠ l.held && o ≠ l.called
    | none => true) &&
  l.ups.all (fun u => l.stable u.2.1) && (!l.top || (l.level = 0 && l.needs.isEmpty)) && (l.top || l.env ≠ l.given)

end Layout

/-- The registers an instruction reads, and the one it writes -/
def reads : Ins → List Nat
  | .const .. | .take _ => []
  | .move _ a => [a]
  | .op _ _ args => args
  | .envCreate _ p _ => [p]
  | .envGet _ e .. | .envBlank e .. | .envUp _ e _ => [e]
  | .envSet e _ _ a => [e, a]

def writes : Ins → Option Nat
  | .const d _ | .move d _ | .op d .. | .envCreate d .. | .envGet d .. | .envUp d .. | .take d => some d
  | .envSet .. | .envBlank .. => none

def scopes : Ins → Bool
  | .op _ (.host (.closure _)) _ | .op _ (.host (.direct _)) _ => true
  | _ => false

/-- Whether a constant is one that a program can write -/
def literal : Ins → Bool
  | .const _ v => v.tag ≠ .obj && v.tag ≠ .record
  | _ => true

/-- What there is after a few instructions:whether the function's own record is there, the registers that have a record, and how many
instructions of each reading they were -/
abbrev After := Option (Bool × List Nat × Nat × Nat)

section
variable (lay : Nat → Option Layout) (l : Layout)

/-- A record is made in `d`, around `p`: what is known of how far out others are holds -/
def justified (known : List Nat) (d p : Nat) : Bool := l.ups.all fun (r, b, n) =>
  r ≠ d || (n ≠ 0 && b ≠ d && l.upTo known p b (n - 1))

/-- One that the two have the same -/
def same (made : Bool) (known : List Nat) : List Ins → List Ins → After
  | x :: _, y :: _ =>
    if x ≠ y || scopes x || !literal x || (reads x).any l.hidden then none else match x with
    | .envCreate d p _ =>
      if d < l.values && !l.hidden d && d ≠ l.env && d ≠ p && justified l known d p &&
        (!l.stable d || (!made && !known.contains d && l.ups.all fun (r, b, _) => b ≠ d || !known.contains r)) then some (made, d :: known, 1, 1) else none
    | x => match writes x with
      | none => some (made, known, 1, 1)
      | some d => if l.free d then some (made, known, 1, 1) else none
  | _, _ => none

/-- The module's record -/
def module (made : Bool) (known : List Nat) : List Ins → List Ins → After
  | .envUp d e u :: _, .move d' e' :: _ => if e = l.given && e' = e && d' = d && u = l.level && l.free d then some (made, known, 1, 1) else none
  | _, _ => none

/-- The function's own record is made, its slots without values. -/
def keeping (made : Bool) (known : List Nat) : List Ins → List Ins → After
  | .envCreate d p n :: rest, _ =>
    if !made && l.own = some d && p = l.given && n = l.homes.length && rest.take n = (List.range n).map fun k => .envBlank d 0 k then some (true, known, n + 1, 0) else none
  | _, _ => none

/-- Whether the function `g` needs its scope -/
def inScope (g : Nat) : Bool := (lay g).any (·.hasScope)

/-- A function made in the scope that is `u` out from `e` is given what it needs. -/
def fits (known : List Nat) (g e u : Nat) : Bool := match lay g with
  | none => false
  | some k => !k.top && k.level = l.level + (if l.own.isSome then 1 else 0) && k.needs.all fun q =>
    let further (o : Nat) : Bool := l.needs.any fun p => p.fn = q.fn && p.out = o && p.slot = q.slot && p.home = q.home &&
      (!inScope lay q.fn || (p.up ≤ q.up + u && l.upTo known e l.env (q.up + u - p.up)))
    if l.own.isNone then further q.out else
    if q.out = 0 then match l.homes[q.slot]? with
      | some h => h.fn = q.fn && h.up = q.home && (!inScope lay q.fn || l.upTo known e h.base (q.up + u))
      | none => false
    else further (q.out - 1)

/-- What `g` needs, none of it is found by its scope. -/
def alone (g : Nat) : Bool := (lay g).any fun k => k.needs.all fun q => !inScope lay q.fn

/-- `g` is kept in the slot `k`, in the record it is said to be made in. -/
def atHome (g e u k : Nat) : Bool := match l.homes[k]? with
  | some h => h.fn = g && (!inScope lay g || (h.base = e && h.up = u))
  | none => false

/-- A function is made in both, and in the first it may be kept besides. -/
def closure (made : Bool) (known : List Nat) : List Ins → List Ins → After
  | .op d (.host (.closure g)) [e, o] :: rest, .op d' (.host (.closure g')) [e', m] :: _ =>
    if !(made && d' = d && g' = g && e' = e && m = l.given && o = l.own.getD l.given && l.free d && (!l.hidden e || !inScope lay g) && fits lay l known g e 0) then none
    else match rest with
      | .envSet o' 0 k d' :: _ => if l.own = some o' then (if d' = d && atHome lay l g e 0 k then some (made, known, 2, 1) else none) else some (made, known, 1, 1)
      | _ => some (made, known, 1, 1)
  | _, _ => none

/-- A function's object that only the first has, made in the scope `u` out from `e`, and kept -/
def unseen (made : Bool) (known : List Nat) (g e u d h o k o' d' : Nat) : Bool :=
  made && l.own = some o && o' = o && d = l.held && h = l.held && d' = d && fits lay l known g e u && atHome lay l g e u k

def hidden (made : Bool) (known : List Nat) : List Ins → List Ins → After
  | .op d (.host (.closure g)) [e, o] :: .envSet o' 0 k d' :: _, _ =>
    if e ≠ l.held && unseen lay l made known g e 0 d d o k o' d' then some (made, known, 2, 0) else none
  | .envUp h e u :: .op d (.host (.closure g)) [h', o] :: .envSet o' 0 k d' :: _, _ =>
    if h' = h && unseen lay l made known g e u d h o k o' d' then some (made, known, 3, 0) else none
  | .const h .undef :: .op d (.host (.closure g)) [h', o] :: .envSet o' 0 k d' :: _, _ =>
    if h' = h && !inScope lay g && alone lay g && unseen lay l made known g l.env 0 d h o k o' d' then some (made, known, 3, 0) else none
  | _, _ => none

/-- Where a call finds `g`, in a slot of the record that is `out` from the one in `at_`, and that what is `u` out from `e` is the scope it was
made in -/
def finds (made : Bool) (known : List Nat) (g at_ out slot e u : Nat) : Bool := match lay g with
  | none => false
  | some k => !k.top &&
    if l.own = some at_ then made && out = 0 && k.level = l.level + 1 && match l.homes[slot]? with
      | some h => h.fn = g && (!k.hasScope || (h.up ≤ u && l.upTo known e h.base (u - h.up)))
      | none => false
    else at_ = l.given && l.needs.any fun p => p.fn = g && p.out = out && p.slot = slot && k.level + out = l.level &&
      (!k.hasScope || (p.up + p.home ≤ u && l.upTo known e l.env (u - (p.up + p.home))))

/-- A call by a name -/
def call (made : Bool) (known : List Nat) : List Ins → List Ins → After
  | .envGet f at_ out slot none :: .const t .undef :: .op d (.host .call) (f' :: this :: args) :: _,
    s :: .const t' .undef :: .op d' (.host (.direct g)) (s' :: m :: this' :: args') :: _ =>
    if f = l.called && f' = f && s' = f && m = l.given && t' = t && d' = d && this' = this && args' = args && l.free t && l.free d &&
      !l.hidden this && !args.any l.hidden && match s with
        | .const c .undef => c = f && !inScope lay g && finds lay l made known g at_ out slot l.env 0
        | .envUp c e u => c = f && !l.hidden e && inScope lay g && finds lay l made known g at_ out slot e u
        | _ => false
    then some (made, known, 3, 3) else none
  | _, _ => none

def next (made : Bool) (known : List Nat) (a b : List Ins) : After :=
  call lay l made known a b <|> closure lay l made known a b <|> hidden lay l made known a b <|> keeping l made known a b <|> module l made known a b <|>
    same l made known a b

/-- The instructions of a block that are left, in both readings: what there is after them -/
def body : Nat → Bool → List Nat → List Ins → List Ins → Option (Bool × List Nat)
  | 0, _, _, _, _ => none
  | fuel + 1, made, known, a, b =>
    if a.isEmpty && b.isEmpty then some (made, known) else match next lay l made known a b with
    | some (made, known, n, m) => body fuel made known (a.drop n) (b.drop m)
    | none => none

def begins (k : Nat) : List Nat := (l.known[k]?).getD []

def target (known : List Nat) (t : Target) : Bool := t.block ≠ 0 && !t.args.any l.hidden && (begins l t.block).all known.contains

def goes (known : List Nat) : Last → Last → Bool
  | .jump t, .jump t' => t = t' && target l known t
  | .br (.truthy a) yes no, .br (.truthy a') yes' no' | .br (.nullish a) yes no, .br (.nullish a') yes' no' =>
    a = a' && yes = yes' && no = no' && target l known yes && target l known no && !l.hidden a
  | .ret a, .ret a' | .thr a, .thr a' => a = a' && !l.hidden a
  | _, _ => false

def block (k : Nat) (a b : Block) : Bool :=
  a.params = b.params && a.handler = b.handler && a.params.all l.free &&
  (match a.handler with
    | some h => (k ≠ 0 || l.own.isNone) && h ≠ 0 && (begins l h).all (begins l k).contains
    | none => true) &&
  match body lay l (a.body.size + b.body.size + 1) (k ≠ 0 || l.own.isNone) (begins l k) a.body.toList b.body.toList with
  | some (made, known) => made && goes l known a.last b.last
  | none => false

/-- The second reading of a function does what the first does. -/
def erases (a b : Func) : Bool :=
  l.sound && a.this = b.this && a.values = l.values && b.values = l.values && a.params = b.params && a.blocks.size = b.blocks.size && a.blocks.size ≠ 0 &&
  (match a.params with
    | e :: m :: rest => e = l.env && e ≠ m && e < l.values && m < l.values && (l.top || m = l.given) && !(l.hidden m && l.top) && rest.all fun r => l.free r && r ≠ m
    | _ => false) &&
  (begins l 0).isEmpty && (List.range a.blocks.size).all fun k => match a.blocks[k]?, b.blocks[k]? with
    | some x, some y => block lay l k x y
    | _, _ => false

end

end Js.Erase

/-
What a program's compiled code that bronze wrote out is in the terms of the
definition: functions of Il.lean (the source is read in Source.lean). This says
what each instruction of bronze's means, so it is among what is trusted.

Every function is made in two scopes, the record around it and the module's.
Compiled code has no object of a function that it only calls by its name. Here
it has: the object is made where the source makes it, and is in a slot of a
record that only this has, which is the module's own for functions of the top
level, and else one between the module's and the function's that makes it. A
call by a name is then one of the object in that slot.

With `real` a function is read as it runs, without those objects: a call by a
name runs the code of the function. That this does what the other reading does
is what Erase.lean compares, and is proved.

A few steps are read at another place than the code has them, where the source
has its own. With `inOrder` they are where they are: Moves.lean compares that.

A form there is no meaning for here is not covered, and is never guessed at.
-/
import Js.Functions
import Js.Moves
import Std.Data.HashMap
import Std.Data.HashSet
namespace Js.Read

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

structure RawBlock where
  handler : Option Nat
  params : List Nat
  code : List Raw

/-- A compiled function as it was written out -/
structure Code where
  scope : Bool                    -- its first parameter is the record around it
  this : Bool                     -- and the next what it is called on
  params : Nat
  values : Nat
  blocks : List RawBlock

def Code.all (c : Code) : List Raw := c.blocks.flatMap (·.code)

/-- Whether one `super()` may run after another, if only after that threw. Compiled code gives a base the object that it already has, which
is a new one only the first time. -/
def Code.superTwice (c : Code) : Bool := Id.run do
  let blocks := c.blocks.toArray
  let calls (b : RawBlock) := (b.code.filter fun r => r.op = "call.super" || r.op = "call.super.spread").length
  let next (b : RawBlock) : List Nat := b.handler.toList ++ b.code.flatMap fun r => (r.yes.toList ++ r.no.toList).map (·.block)
  for b in blocks do
    if calls b > 1 then return true
    if calls b = 1 then
      let mut todo := next b
      let mut seen : Std.HashSet Nat := {}
      repeat
        let k :: rest := todo | break
        todo := rest
        if seen.contains k then continue
        seen := seen.insert k
        if let some to := blocks[k]? then
          if calls to > 0 then return true
          todo := next to ++ todo
  return false

def code : Sx → R Code
  | .list [.word scope, .word this, .nat params, .nat values, .list blocks] => do
    let blocks ← blocks.mapM fun
      | .list [handler, .list ps, .list is] => do
        let handler ← match handler with
          | .word "none" => .ok none
          | h => some <$> nat h
        return ⟨handler, ← nats ps, ← is.mapM raw⟩
      | _ => .error "a block of another kind"
    return ⟨scope = "scope", this = "this", params, values, blocks⟩
  | _ => .error "a compiled function of another kind"

/-! ## The program -/

/-- Where compiled code has a binding from around a function: a slot of a record so many up from the one it is given, or from the module's;
or, of a function of the program, that function. -/
inductive Where where
  | closure (up slot : Nat)
  | module (up slot : Nat)
  | function (which : Nat)
  deriving DecidableEq, Repr

/-- What bronze's own checker found a function to take for granted of a name around it -/
structure Hint where
  name : String
  initialized : Bool
  fixed : Bool
  constant : Bool
  number : Option Num
  places : List Where
  elsewhere : Bool                -- it is looked for in the global object

def hint : Sx → R Hint
  | .list [.text x, .word asks, .word moves, .word constant, number, .list places] => do
    let number ← match number with
      | .num n => .ok (some n)
      | .word "none" => .ok none
      | _ => .error "a number of another kind"
    let found ← places.filterMapM fun
      | .list [.word "closure", .nat up, .nat slot] => .ok (some (.closure up slot))
      | .list [.word "module", .nat up, .nat slot] => .ok (some (.module up slot))
      | .list [.word "function", .nat which] => .ok (some (.function which))
      | .list [.word "global"] => .ok none
      | _ => .error "a place of another kind"
    return ⟨← named x, asks = "unasked", moves = "fixed", constant = "constant", number, found, decide (found.length < places.length)⟩
  | _ => .error "a name of a scope around it of another kind"

/-- A function of the program -/
structure One where
  name : String
  top : Bool                       -- it is the program's top level, or the body of one that awaits, which that makes
  maker : Option Nat               -- the function that makes it
  extending : Option Bool          -- of a class's constructor, whether that extends another
  fn : R Fn
  closing : Option (R Fn)          -- the same with its array patterns written the other way (Source.lean), if it has any
  code : R Code
  hints : List Hint
  unmade : List (Nat × Nat × Nat)  -- the functions it makes that compiled code has no object of, and the block and the instruction they are made before
  later : List (Nat × Nat × Nat)   -- those declared that nothing can have before a later statement, and where the source, as it is written, makes them
  first : List Nat                 -- the functions it makes before it does anything else: those of its declarations

/-- The functions that a body begins with making -/
partial def firstMade : Sx → List Nat
  | .list [.word "with-arguments", _, f] => firstMade f
  | .list [.word "coroutine", _, .list [.word "with-arguments", _, f]] => firstMade f
  | .list [_, _, _, _, .list body, _] | .list [_, _, .list [_, _, _, _, .list body, _]] => go body
  | _ => []
where
  go : List Sx → List Nat
    | .list [.word "var", _, .word "none"] :: rest => go rest
    | .list [.word "expr", .list [.word "binary", .word "=", .list [.word "name", _], .list [.word "function", .nat g]]] :: rest => g :: go rest
    | _ => []

/-- The source with its array patterns written the other way -/
partial def closingPatterns : Sx → Sx
  | .list (.word "array-record" :: .word reads :: es) => .list (.word "array-record" :: .word (reads ++ " closing") :: es.map closingPatterns)
  | .list xs => .list (xs.map closingPatterns)
  | x => x

partial def hasPatterns : Sx → Bool
  | .list (.word "array-record" :: _) => true
  | .list xs => xs.any hasPatterns
  | _ => false

structure Program where
  bound : Std.HashSet String := {}
  slots : Nat := 0                 -- of the module's record
  ones : Std.HashMap Nat One := {}
  /-- Of each function, those it makes that are in a slot of a record that only this has -/
  kept : Std.HashMap Nat (List Nat) := {}
  /-- Each function made by a module that compiled code asks for the one object of (`func.ref`): its slot in the module's record, after those of the code -/
  asked : Std.HashMap Nat Nat := {}

def one (maker : Sx) (kind : String) (source compiled : Sx) (why : Option Str) (name : Str) (hints unmade later : List Sx) : R One := do
  let from_ ← match maker with
    | .nat n | .list [.word "top", .nat n] => .ok (some n)
    | .word _ => .ok none
    | _ => .error "a maker of another kind"
  let spot : Sx → R (Nat × Nat × Nat)
    | .list [.nat g, .nat b, .nat i] => .ok (g, b, i)
    | _ => .error "a function made elsewhere, of another kind"
  let unmade ← unmade.mapM spot
  let later ← later.mapM spot
  let top := match maker with
    | .word "top" | .list [.word "top", _] => true
    | _ => false
  let hints ← hints.mapM hint
  let extending : Option Bool := if kind = "plain" then none else some (kind == "extending")
  match why with
  | some why => return ⟨name.shown, top, from_, extending, .error why.shown, none, .error why.shown, hints, unmade, later, []⟩
  | none => return ⟨name.shown, top, from_, extending, function source, if hasPatterns source then some (function (closingPatterns source)) else none, code compiled, hints, unmade, later, firstMade source⟩

def Program.add (p : Program) : Sx → R Program
  | .list [.word "module", .nat n] => .ok { p with slots := n }
  | .list [.word "function", .nat i, maker, .word kind, .text name, source, compiled, .list hints, .list unmade, .list later] =>
    return { p with ones := p.ones.insert i (← one maker kind source compiled none name hints unmade later) }
  | .list [.word "skipped", .nat i, maker, .word kind, .text name, .text why, .list hints, .list unmade, .list later] =>
    return { p with ones := p.ones.insert i (← one maker kind (.word "") (.word "") (some why) name hints unmade later) }
  | _ => .error "a form that is none"

/-- With what each function keeps, of those that it makes, for calls by their names -/
def Program.whole (p : Program) : Program :=
  let named (op : String) : Std.HashSet Nat := p.ones.fold (init := {}) fun s _ o => match o.code with
    | .ok c => c.all.foldl (fun s r => if r.op = op then s.insert r.slot else s) s
    | .error _ => s
  let (called, refs) := (named "call.direct", named "func.ref")
  let unmade : Std.HashSet Nat := p.ones.fold (init := {}) fun s _ o => o.unmade.foldl (fun s u => s.insert u.1) s
  let asked (f g : Nat) : Bool := refs.contains g && (p.ones[f]?).any fun m => m.top && m.maker.isNone
  let those (which : Nat → Nat → Bool) : Std.HashMap Nat (List Nat) :=
    (p.ones.fold (init := ({} : Std.HashMap Nat (List Nat))) fun k g o => match o.maker with
      | some f => if which f g then k.insert f (g :: k.getD f []) else k
      | none => k).map fun _ gs => gs.mergeSort
  -- How many slots the record of a module has in its code
  let slots (f : Nat) : Nat := match (p.ones[f]?).bind (·.code.toOption) with
    | some c => ((c.all.find? fun r => r.op = "env.create" && c.all.any fun q => q.op = "module.env.set" && q.args.head? = r.result).map (·.integer.toNat)).getD 0
    | none => 0
  { p with asked := (those asked).fold (init := {}) fun s f gs => gs.zipIdx.foldl (fun s (g, k) => s.insert g (slots f + k)) s
           kept := those fun f g => (called.contains g || refs.contains g || unmade.contains g) && !asked f g }

/-- The slot of the module's record that has the one object of `g`, if that is asked for -/
def Program.askedAt (p : Program) (g : Nat) : Option Nat := p.asked[g]?

/-- The functions around it, the nearest first -/
def Program.makers (p : Program) (i : Nat) : List Nat := go 64 i
where
  go : Nat → Nat → List Nat
    | 0, _ => []
    | n + 1, i => match (p.ones[i]?).bind (·.maker) with
      | some m => m :: go n m
      | none => []

def Program.isTop (p : Program) (i : Nat) : Bool := (p.ones[i]?).any (·.top)

/-- Whether a call of the function has a record of its own between the module's and what it makes -/
def Program.between (p : Program) (i : Nat) : Bool := !(p.kept.getD i []).isEmpty

/-- How many of those there are from the one the function is given to the module's -/
def Program.level (p : Program) (i : Nat) : Nat := ((p.makers i).filter p.between).length

/-- Where the function `g` is kept, for the code of `f`, which is not the one that makes it -/
def Program.keeps (p : Program) (f g : Nat) : R (Nat × Nat) := do
  let some m := (p.ones[g]?).bind (·.maker) | throw "a call of a function that nothing is known to make"
  let around := p.makers f
  if !around.contains m then throw "a call of a function that is not made around it"
  let some k := (p.kept.getD m []).idxOf? g | throw "a call of a function that is not kept"
  return (((around.takeWhile (· ≠ m)).filter p.between).length, k)

/-! ## The instructions -/

def operator? : String → Option BinOp
  | "add" => some .add | "sub" => some .sub | "mul" => some .mul | "div" => some .div | "mod" => some .mod | "pow" => some .exp
  | "and" => some .band | "or" => some .bor | "xor" => some .bxor | "shl" => some .shl | "shr" => some .shr | "ushr" => some .ushr
  | "rel.lt" | "cmp.lt" => some .lt | "rel.gt" | "cmp.gt" => some .gt | "rel.le" | "cmp.le" => some .le | "rel.ge" | "cmp.ge" => some .ge
  | "strict.eq" | "cmp.eq" => some .seq | "cmp.ne" => some .sne | "loose.eq" => some .eq
  | "in" => some .«in» | "instanceof" => some .instanceOf
  | "concat.begin" | "concat.append" => some .add
  | _ => none

/-- What a compiled function's instructions are read with: the function, and values that it has here besides its own -/
structure With where
  real : Bool := false     -- calls by a name are what they are, and no object is made that compiled code does not make (Erase.lean)
  inOrder : Bool := false  -- each step is where the code has it (Moves.lean)
  exact : Bool             -- a call by a name was written with each argument it has
  program : Program
  self : Nat
  one : One
  code : Code
  env : Nat                -- the record around it
  given : Nat              -- the module's, or the one before that
  own : Nat                -- the one that what it makes is given for that
  called : Nat             -- a function that is called by its name
  free : Nat
  free' : Nat
  held : Nat
  second : Array Nat := #[]  -- the values that come with another, which has a place after all of the code's

/-- Where what comes with the value `d` is: the `prototype` of a class, or what a name nothing declares was looked up as -/
def With.besides (w : With) (d : Nat) : Nat := w.called + 1 +(w.second.idxOf? d).getD w.second.size

/-- The slot the function `g`, that this one makes, is kept in -/
def With.slotOf (w : With) (g : Nat) : Option Nat :=
  (w.program.kept.getD w.self []).idxOf? g

/-- The record for the functions that are kept. Its slots have no value until those are made: to call one before that is to be stuck, so a
function that may is not accepted. -/
def With.keeping (w : With) : List Il.Ins := if w.real then [] else match (w.program.kept.getD w.self []).length with
  | 0 => []
  | n => .envCreate w.own w.given n :: (List.range n).map fun k => .envBlank w.own 0 k

/-- `d` is the module's record. -/
def With.module (w : With) (d : Nat) : Il.Ins := if w.one.top || w.real then .move d w.given else .envUp d w.given (w.program.level w.self)

/-- The module's record is made, with `n` slots and those for the functions that are asked for, which have no value yet. -/
def With.makesModule (w : With) (parent n : Nat) : List Il.Ins :=
  let more := (w.program.asked.toList.filter fun (g, _) => ((w.program.ones[g]?).bind (·.maker)) = some w.self).length
  .envCreate w.given parent (n + more) :: (List.range more).map fun k => .envBlank w.given 0 (n + k)

/-- `d` is the function `g`. -/
def With.function (w : With) (d g : Nat) : R (List Il.Ins) := do
  if let some slot := w.program.askedAt g then return [w.module d, .envGet d d 0 slot none]
  if ((w.program.ones[g]?).bind (·.maker)) = some w.self then
    let some slot := w.slotOf g | throw "a call of a function that is not kept"
    return [.envGet d w.own 0 slot none]
  -- Where it is in a slot that the program's own code has, that is the one.
  let slot := (w.one.hints.find? (·.places.contains (.function g))).bind fun h => h.places.findSome? fun
    | .closure up slot => some (w.env, up, slot)
    | .module up slot => some (w.given, w.program.level w.self + up, slot)
    | .function _ => none
  match slot with
  | some (e, up, slot) => return [.envGet d e up slot none]
  | none =>
    let (up, slot) ← w.program.keeps w.self g
    return [.envGet d w.given up slot none]

/-- The function `g` is made, in the record `env`, and is `d`. -/
def With.makes (w : With) (d g env : Nat) : List Il.Ins :=
  .op d (.host (.closure g)) [env, if w.real then w.given else w.own] :: match w.program.askedAt g, w.slotOf g with
    | some slot, _ => [.envSet w.given 0 slot d]
    | none, some slot => if w.real then [] else [.envSet w.own 0 slot d]
    | none, none => []

def Raw.isConst (r : Raw) : Bool := r.op.startsWith "const." || r.op = "box"

/-- Whether it makes something new of values and does nothing else -/
def Raw.isNew (r : Raw) : Bool := ["create.func", "object.literal", "array.literal", "create.object"].contains r.op

/-- Whether it is the function of bronze's own that names a function (10.2.9): what is done with that is done at once, by a call of it -/
def Raw.namesFunctions (r : Raw) : Bool := r.op = "global.get" && r.key = some (Str.of "__bronze_name_function")

/-- Whether it gives a generator the prototype that its function has for it (10.1.14), which is no more than a part of starting it here -/
def Raw.adopts (r : Raw) : Bool := r.op = "call.external" && r.key = some (Str.of "bronze_generator_adopt")

def With.isBlank (w : With) (a : Nat) : Bool := w.code.all.any fun q => q.op = "const.undefined" && q.result = some a

/-- Whether a value was made a property key: to make it one again gives the same, and does nothing -/
def With.isKey (w : With) (a : Nat) : Bool := w.code.all.any fun q =>
  q.result = some a && (q.op = "to.property_key" || (q.op = "call.external" && q.key = some (Str.of "bronze_to_property_key")))

/-- Whether something is a class made here -/
def With.isClass (w : With) (r : Raw) : Bool := r.op = "create.func" && ((w.program.ones[r.slot]?).bind (·.extending)).isSome

/-- Where the `prototype` of the class `d` is, which nothing can change: it is read once here, when the class is made -/
def With.prototypeOf (w : With) (d : Nat) : Nat := w.besides d

/-- A definition by a key that is not known: what it is, of which object, the key, and the function -/
def With.computed (w : With) (r : Raw) : R (Option (String × Nat × Nat × Nat)) := match r.op, r.args with
  | "method.def.computed", [o, k, f] => return some ("class method", o, k, f)
  | "accessor.def.computed", [o, k, g, s] => match w.isBlank g, w.isBlank s with
    | false, true => return some (if r.integer = 0 then "class get" else "getter", o, k, g)
    | true, false => return some (if r.integer = 0 then "class set" else "setter", o, k, s)
    | _, _ => throw "an accessor with both by a key that is not known"
  | _, _ => return none

/-- What a function is given by a call by its name, without what is there only for the parameters that the call has nothing for: the function
has no `arguments` to tell -/
def With.passed (w : With) (args : List Nat) : List Nat :=
  if w.exact then args else (args.reverse.dropWhile w.isBlank).reverse

/-- What is in an array that is made only to be the rest of what a function is given by a call by its name: here the call is given that -/
def With.restOf (w : With) (a : Nat) : Option (List Nat) :=
  match w.code.all.filter (·.result = some a), w.code.all.filter (·.args.contains a) with
  | [r], [q] =>
    if !(q.op = "call.direct" && q.depth ≥ 8 && q.args.getLast? = some a && !q.args.dropLast.contains a) then none
    else if r.op = "array.literal" then some r.args else if r.op = "create.array" && r.integer = 0 then some [] else none
  | _, _ => none

/-- Whether it is an array of the texts of a tagged template -/
def With.isOfTemplate (w : With) (a : Nat) : Bool := w.code.all.any fun q => q.op = "template.object" && q.args.contains a

/-- The operation that gives the object which `template.object` makes: its place and its texts. The two arrays have one each time after the
other, and are for nothing else. -/
def With.templateOf (w : With) (r : Raw) : R String := do
  let texts (a : Nat) : R (List (Option Str)) := do
    let [made] := w.code.all.filter (·.result = some a) | throw "a template's array that is not made here"
    let users := w.code.all.filter (·.args.contains a)
    let sets := users.filter (·.op = "prop.set")
    if made.op ≠ "create.array" || made.integer ≠ sets.length || users.length ≠ sets.length + 1 then throw "a template's array of another kind"
    sets.zipIdx.mapM fun (q, i) => do
      let [o, v] := q.args | throw "a template's text of another kind"
      if o ≠ a || q.key ≠ some (Str.of (toString i)) then throw "a template's texts in another order"
      match w.code.all.filter (·.result = some v) with
      | [c] => if c.op = "const.undefined" then return none else if c.op = "box" && c.boxed = "str" && c.args.isEmpty then return c.key else throw "a template's text of another kind"
      | _ => throw "a template's text of another kind"
  match r.args with
  | [cooked, raw] => return templateName r.integer.toNat ((← texts cooked) ++ (← texts raw))
  | _ => throw "a template of another kind"

/-- A record so many out from a value of the code, as one so many out from the value nearest to it that no `env.create` there makes -/
def Code.outward (c : Code) : Nat → Nat → Nat → Nat × Nat
  | 0, e, up => (e, up)
  | _, e, 0 => (e, 0)
  | n + 1, e, up + 1 => match c.all.find? fun r => r.op = "env.create" && r.result = some e with
    | some r => match r.args with
      | [p] => c.outward n p up
      | _ => (e, up + 1)
    | none => (e, up + 1)

mutual
/-- The record so many out from the value `e` of the function `f`, as one from a value of `m`, which is `f` or makes it, or what makes that -/
partial def Program.recordIn (p : Program) (m f e up : Nat) (deep : Nat) : Option (Nat × Nat) := do
  if deep = 0 then none
  let o ← p.ones[f]?
  let .ok c := o.code | none
  let (e, up) := c.outward 64 e up
  if f = m then return (e, up)
  -- From another function there is only what that was made in.
  if !(c.scope && e = 0) then none
  let maker ← o.maker
  let (e, out) ← p.recordOf maker f (deep - 1)
  p.recordIn m maker e (up + out) (deep - 1)
/-- The record that the function `g` is made in, from a value of `m`, which makes it: the one its object is made with, or its body started
with, and if it has none the one that the first call of it gives -/
partial def Program.recordOf (p : Program) (m g : Nat) (deep : Nat) : Option (Nat × Nat) := do
  if deep = 0 then none
  let o ← p.ones[m]?
  let .ok c := o.code | none
  if let some r := c.all.find? fun r => r.op = "create.func" && r.slot = g then return c.outward 64 (← r.args.head?) 0
  if c.all.any fun r => r.op = "coro.start" && r.slot = g then return (0, 0)
  let calls (f : Nat) (c : Code) : Option (Nat × Nat) := c.all.findSome? fun r =>
    if r.op = "call.direct" && r.slot = g && r.depth % 2 = 1 then r.args.head?.bind fun e => p.recordIn m f e r.integer.toNat (deep - 1) else none
  match calls m c with
  | some found => return found
  | none => (p.ones.toList.mergeSort fun a b => a.1 ≤ b.1).findSome? fun (f, o) => match o.code with
    | .ok c => if f ≠ m && (p.makers f).contains m then calls f c else none
    | .error _ => none
end

/-- Whether a call of `g` by its name gives it the record that it was made in -/
def With.rightScope (w : With) (r : Raw) : Bool :=
  match (w.program.ones[r.slot]?).bind (·.maker), r.args.head? with
  | some m, some e => match w.program.recordIn m w.self e r.integer.toNat 16, w.program.recordOf m r.slot 16 with
    | some given, some made => given = made
    | _, _ => false
  | _, _ => false

/-- A call of a function by its name as what it is: its code is run with a scope that the call gives it, if it has one, and the module's record -/
def With.directly (w : With) (d : Nat) (r : Raw) (args : List Nat) : R (List Il.Ins) := do
  let (scope, env) ← if r.depth % 2 = 0 then pure ([Il.Ins.const w.called .undef], w.called) else match r.args with
    | e :: _ => pure ([Il.Ins.envUp w.called e r.integer.toNat], w.called)
    | [] => throw "a direct call without the scope it gives"
  let this := r.depth / 2 % 2 = 1
  let w := { w with exact := w.exact || w.inOrder }
  let given ← if r.depth ≥ 8 then do
      let some all := args.getLast?.bind w.restOf | throw "a direct call with an array for a rest parameter"
      let args := args.dropLast
      let args := if this then args.drop 1 else args
      pure (if all.isEmpty then w.passed args else args ++ all)
    else pure (w.passed (if this then args.drop 1 else args))
  let of := if this then args.take 1 else [w.free']
  return scope ++ [.const w.free' .undef, .op d (.host (.direct r.slot)) (env :: w.given :: of ++ given)]

/-- An instruction, as those of the machine -/
def ins (w : With) (r : Raw) : R (List Il.Ins) := do
  let free := w.free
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
  let users := w.code.all.filter (·.args.contains d)
  -- A generator function that is there only for the prototype of what a call of it gives.
  if ["func.ref", "env.get", "module.env.get"].contains r.op && !users.isEmpty && users.all (·.adopts) then return []
  let define (name : String) : R (List Il.Ins) := match r.args with
    | [o, f] => return [.const free (.str (← text)), .op d (.host (.plain name)) [o, free, f]]
    | _ => no
  let plain (name : String) : R (List Il.Ins) := return [.op d (.host (.plain name)) r.args]
  -- What a private name is of comes second.
  let second (name : String) : R (List Il.Ins) := match r.args with
    | x :: o :: rest => return [.op d (.host (.other name)) (o :: x :: rest)]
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
    | "f64" =>
      -- What `forin.guard` gave, for `forin.same`, which takes it as it is: that is a Number.
      if !users.isEmpty && users.all (·.op = "forin.same") then match r.args with
        | [a] => return [.move d a]
        | _ => no
      else one (.un .pos)
    | "bool" => one .truthy
    | _ => no
  | "num.truthy" => one .truthy
  | "neg" => one (.un .neg)
  | "bitnot" => one (.un .bnot)
  | "typeof" => one (.un .typeOf)
  | "to.numeric" => one .toNumeric
  | "numeric.step" => if r.integer = 1 then one (.step true) else if r.integer = -1 then one (.step false) else no
  | "to.string" => one .toStr
  | "is.nullish" =>
    if w.code.all.any fun q => q.op = "template.cached" && q.result.any r.args.contains then return [.const d (.bool false)]
    one .nullish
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
    -- Of an object that was made here there is nothing to ask besides.
    | [o, k] => return [.op d .toKey (if w.code.all.any fun q => q.isNew && q.result = some o then [k] else [o, k])]
    | _ => no
  | "prop.set" => match r.args with
    | [o, v] => if w.isOfTemplate o then return [] else match mode with
      | 0 => return [.op free (.host (.set (← text) false)) [o, v]]
      | 1 => return [.op free (.host (.set (← text) true)) [o, v]]
      | 2 | 3 => return [.const free (.str (← text)), .op free (.host (.other "define")) [o, free, v]]
      | _ => no
    | _ => no
  | "define.own.attr" => match r.args with
    | [o, v] =>
      -- Which attributes there are, and what those are (bronze_abi.h, BRONZE_ABI_DESC_*).
      let bits := r.integer.toNat
      let says (there is : Nat) (name : String) : String := if !bits.testBit there then "" else (if bits.testBit is then " " else " not ") ++ name
      let how := "define own" ++ says 0 0 "value" ++ says 1 2 "writable" ++ says 3 4 "enumerable" ++ says 5 6 "configurable"
      return [.const free (.str (← text)), .op w.free' (.host (.other how)) [o, free, v]]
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
  | "object.literal" => plain (← key)
  | "create.object" => plain "object"
  | "array.literal" => if (w.restOf d).isSome then return [] else plain "array"
  | "create.array" => if (w.restOf d).isSome || w.isOfTemplate d then return [] else if r.integer = 0 then plain "array" else
    return [.const free (.num (Num.ofInt r.integer)), .op d (.host (.other "array of length")) [free]]
  | "method.def" => define "class method"
  | "accessor.def" => match r.args with
    -- One of the two is undefined.
    | [o, g, s] => match w.isBlank g, w.isBlank s with
      | false, true => return [.const free (.str (← text)), .op d (.host (if r.integer = 0 then .plain "class get" else .other "getter")) [o, free, g]]
      | true, false => return [.const free (.str (← text)), .op d (.host (if r.integer = 0 then .plain "class set" else .other "setter")) [o, free, s]]
      | _, _ => no
    | _ => no
  | "super.base" => plain "super constructor"
  | "call.super" => match r.args with
    | f :: this :: args => if this = (if w.code.scope then 1 else 0) then return [.op d (.host (.other "super call")) (f :: args)] else no
    | _ => no
  | "call.super.spread" => match r.args with
    | [f, this, args] => if this = (if w.code.scope then 1 else 0) then return [.op d (.host (.other "super call with each")) [f, args]] else no
    | _ => no
  | "super.get" => match r.args with
    | [o, this] => return [.const free (.str (← text)), .op d (.host (.other "super get")) [o, this, free]]
    | _ => no
  | "super.set" => match r.args with
    | [o, this, v] => return [.const free (.str (← text)), .op d (.host (.other (if r.integer ≠ 0 then "super set strict" else "super set"))) [o, this, free, v]]
    | _ => no
  | "get.new_target" => other "new target"
  | "private.new" => plain "private name"
  | "private.get" => second "private get"
  | "private.set" => second "private set"
  | "private.add" => second "private add"
  | "private.has" => other "private in"
  | "private.misuse" =>
    let x ← key
    let message := match r.integer with
      | 0 => s!"Cannot write to private method {x}"
      | 1 => s!"'{x}' was defined without a getter"
      | _ => s!"'{x}' was defined without a setter"
    return [.op d (.raise .type message) []]
  | "iter.open" => other "iterate"
  | "iter.step" => other "iterator step"
  | "iter.value" => other "iterator value"
  | "iter.rest" => other "iterator rest"
  | "iter.close" => other (if r.integer ≠ 0 then "close quietly" else "close the iterator")
  | "pattern.check" => match r.args with
    | [a] => return [.op free (.host (.other "check for a pattern")) [a], .move d a]
    | _ => no
  | "object.rest" => other "rest of"
  | "is.plain_array" => other "is a plain array"
  | "is.dense_array" => match r.args with
    | [a] => if r.integer < 0 || r.integer > 64 then no else
      return [.const free (.num (Num.ofInt r.integer)), .op d (.host (.other "is a dense array to")) [a, free]]
    | _ => no
  | "is.typed_array" =>
    -- What `length` is as it was made, 256, and of which kind it is: any of them, 255, or a Float32Array, 7.
    if r.integer = 256 + 255 then other "is a typed array as made" else if r.integer = 256 + 7 then other "is a Float32Array as made" else no
  | "forin.keys" => match r.args with
    | [_, _] => other "own keys to visit"
    | _ => other "keys to visit"
  | "forin.guard" => other "removals before"
  | "forin.same" => other "is without removals since"
  | "forin.live" => other "still has"
  | "call.dynamic.spread" => other "call with each"
  | "new.spread" => other "new with each"
  | "object.spread" => other "copy properties"
  | "object.proto" => other "set prototype"
  | "array.append" => other "append"
  | "array.spread" => other "append each"
  | "call.external" => match ← key with
    | "bronze_sloppy_this" => return [.op d (.host .thisOf) r.args]
    | "bronze_to_property_key" => one .toKey
    | "bronze_regexp_literal" => other "regular expression"
    | "bronze_iter_skip" => other "iterator skip"
    | "bronze_get_prototype_of" => other "super base"
    | "bronze_super_construct" => other "construct"
    | "bronze_super_call_lexical" => other "super call of"
    | "bronze_super_elem_get" => match r.args with
      | [o, k, this] => return [.op d (.host (.other "super get")) [o, this, k]]
      | _ => no
    | "bronze_super_elem_set" => match r.args with
      | [o, k, this, v, strict] => match (w.code.all.find? (·.result = some strict)).map (·.integer != 0) with
        | some strict => return [.op d (.host (.other (if strict then "super set strict" else "super set"))) [o, this, k, v]]
        | none => no
      | _ => no
    | "bronze_generator_adopt" => match r.args with
      | [a, _] => return [.move d a]
      | _ => no
    | "bronze_this_unbound" => return [.op d (.raise .reference (uninitializedMessage sloppyThis)) []]
    | "bronze_derived_return_error" => return [.op d (.raise .type "Derived constructors may only return object or undefined") []]
    | "bronze_raise" => match r.args with
      | [k, m] =>
        let kind := (w.code.all.find? (·.result = some k)).bind fun q => [ErrorKind.type, .reference, .range, .syntax][q.integer.toNat]?
        match kind, (w.code.all.find? (·.result = some m)).bind (·.key) with
        | some kind, some message => return [.op d (.raise kind (← named message)) []]
        | _, _ => no
      | _ => no
    | "bronze_put_unresolved" => match r.args with
      | [x, v, strict] => match (w.code.all.find? (·.result = some x)).bind (·.key), (w.code.all.find? (·.result = some strict)).map (·.integer != 0) with
        | some x, some strict => return [.op d (.host (.setGlobal (← named x) strict)) [v]]
        | _, _ => no
      | _ => no
    | name => .error s!"a call of {name}"
  | "name.resolve" => do
    let x ← key
    return [.op d (.host (if r.integer ≠ 0 then .typeofGlobal x else .global x)) []]
  | "prop.get" => match r.args with
    | [o] =>
      if !w.inOrder && r.key = some (Str.of "prototype") && w.code.all.any (fun q => w.isClass q && q.result = some o) then return [.move d (w.prototypeOf o)]
      return [.op d (.host (.get (← text))) r.args]
    | _ => no
  | "elem.get" => return [.op d (.host .getAt) r.args]
  | "method.call" => match r.args with
    | o :: args => return [.op free (.host (.get (← text))) [o], .op d (.host .call) (free :: o :: args)]
    | [] => no
  | "method.call.spread" => match r.args with
    | [o, all] => return [.op free (.host (.get (← text))) [o], .op d (.host (.other "call with each")) [free, o, all]]
    | _ => no
  -- With as many of the parameters as there are arguments: the list is made as where `arguments` is anything else (Functions.lean).
  | "apply.args" => match r.args, r.result with
    | o :: this :: count :: values, some d =>
      let list := w.free'
      let make : List Il.Ins := if values.isEmpty then [.op list (.host (.plain "array")) []]
        else [.const d (.num (Num.ofNat values.length)), .op list (.host (.other "array of length")) [d]]
      let fill := (values.zipIdx.map fun (v, i) =>
        ([.const d (.str (Str.of (toString i))), .op d (.host (.other "define")) [list, d, v]] : List Il.Ins)).flatten
      return [.op free (.host (.get (← text))) [o]] ++ make ++ fill ++
        [.op d (.host (.set (Str.of "length") false)) [list, count], .op d (.host .call) [free, o, this, list]]
    | _, _ => no
  | "call.dynamic" => match r.args with
    | f :: _ :: args =>
      if !w.code.all.any (fun q => q.namesFunctions && q.result = some f) then return [.op d (.host .call) r.args]
      match args with
      | [f, k] => return [.const free (.str #[]), .op d (.host (.plain "name")) [f, k, free]]
      | [f, k, before] => return [.op d (.host (.plain "name")) [f, k, before]]
      | _ => no
    | _ => no
  | "new" => return [.op d (.host .new) r.args]
  | "global.get" =>
    if r.namesFunctions then return []
    -- One that is there for certain, and is asked only for its type: that is the same as `typeof` of a name.
    if (match users with
      | [q] => q.op = "typeof" || q.op = "typeof.is"
      | _ => false) then return [.op d (.host (.typeofGlobal (← key))) []]
    return [.op d (.host (.global (← key))) []]
  | "print" => other "print"
  | "print.err" => other "print error"
  | "print.spread" => other "print each"
  | "print.spread.err" => other "print error each"
  -- One operation gives the object of a tagged template, the same one each time (13.2.8.4), which knows its texts. bronze asks for it, and
  -- makes it of two arrays if it is not there yet; or it makes them each time, and is given the one that there is.
  | "template.cached" => match w.code.all.find? fun q => q.op = "template.object" && q.integer = r.integer with
    | some q => return [.op d (.host (.other (← w.templateOf q))) []]
    | none => no
  | "template.object" =>
    if w.code.all.any fun q => q.op = "template.cached" && q.integer = r.integer then return [.const d .undef]
    return [.op d (.host (.other (← w.templateOf r))) []]
  | "env.create" => match r.args with
    | [p] => return if w.one.top && d = w.given then w.makesModule p r.integer.toNat else [.envCreate d p r.integer.toNat]
    | _ => no
  | "env.get" => match r.args with
    | [e] => return [.envGet d e r.depth r.slot none]
    | _ => no
  | "env.get.tdz" => match r.args with
    | [e] => return [.envGet d e r.depth r.slot (some (← key))]
    | _ => no
  | "env.set" => match r.args with
    | [e, a] => return [.envSet e r.depth r.slot a]
    | _ => no
  | "env.init.tdz" => match r.args with
    | [e] => return [.envBlank e r.depth r.slot]
    | _ => no
  | "module.env.get" => return [w.module d]
  | "module.env.set" => if w.one.top && r.args = [w.given] then return [] else no
  | "to.int32" => match r.args with
    | [a] => return [.const free (.num (Num.ofInt 0)), .op d (.bin .bor) [a, free]]
    | _ => no
  | "create.func" => match r.args with
    | [e] => return w.makes d r.slot e
    | _ => no
  -- A function that can stop starts its body, which is a function made there, with what it was given itself.
  | "coro.start" => do
    let some kind := ["generator", "async", "async-generator"][r.integer.toNat]? | no
    return w.makes free r.slot w.env ++ [.op d (.host (.other ("start " ++ kind))) (free :: r.args.drop (r.depth % 2))]
  | "coro.suspend" => match ["suspend start", "suspend yield", "suspend await", "suspend delegate"][r.integer.toNat % 4]? with
    | some how => other how
    | none => no
  | "coro.mode" => other "resumption"
  | "iter.delegate" => match r.args with
    -- By the way 3 it only looks at a result (7.4.4).
    | [_, how, result] =>
      if (w.code.all.any fun q => q.op = "box" && q.result = some how && q.args.any fun a => w.code.all.any fun q =>
          q.op = "const.i32" && q.result = some a && q.integer = 3) then return [.op d (.host (.other "check iterator result")) [result]]
      else other "delegate to iterator"
    | _ => no
  | "async_iter.open" => other "async iterate"
  | "async_iter.next" => other "async iterator next"
  -- `using`. What there was no throw before is given undefined for it, which it does not look at.
  | "dispose.open" => other "dispose open"
  | "dispose.add" => other (if r.integer ≠ 0 then "dispose add async" else "dispose add")
  | "dispose.sync" => if r.integer ≠ 0 then other "dispose after a throw" else return [.op d (.host (.other "dispose")) (r.args.take 1)]
  | "dispose.async" => if r.integer ≠ 0 then other "dispose async after a throw" else return [.op d (.host (.other "dispose async")) (r.args.take 1)]
  | "async_iter.close" => other (if r.integer ≠ 0 then "async iterator close quietly" else "async iterator close")
  | "func.ref" => w.function d r.slot
  -- A call of a function of the program by its name, which is given the scope that function was made in.
  | "call.direct" => do
    if r.depth / 4 % 2 = 1 then .error "a direct call of a function with `arguments`"
    if r.depth % 2 = 1 && !w.rightScope r then .error "a direct call with a scope that is not seen to be the function's"
    let args := r.args.drop (r.depth % 2)
    let asked := (w.program.askedAt r.slot).isSome
    if w.real && !asked then return ← w.directly d r args
    let free := if asked then w.free else w.called
    let f ← w.function free r.slot
    if r.depth ≥ 8 then
      let some all := args.getLast?.bind w.restOf | throw "a direct call with an array for a rest parameter"
      let args := args.dropLast
      let this := if r.depth / 2 % 2 = 1 then args.take 1 else [w.free']
      let args := args.drop (r.depth / 2 % 2)
      return f ++ [.const w.free' .undef, .op d (.host .call) (free :: this ++ if all.isEmpty then w.passed args else args ++ all)]
    if r.depth ≥ 2 then return f ++ [.const w.free' .undef, .op d (.host .call) (free :: args.take 1 ++ w.passed (args.drop 1))]
    return f ++ [.const w.free' .undef, .op d (.host .call) (free :: w.free' :: w.passed args)]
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

/-- The scope of a function that compiled code has no object of: the one it is called with. It is `w.held` or a value there is. -/
partial def With.scopeOf (w : With) (g : Nat) (deep : Nat := 0) : List Il.Ins × Nat :=
  let calls (c : Code) : Option (Nat × Nat) := c.all.findSome? fun r =>
    if r.op = "call.direct" && r.slot = g && r.depth % 2 = 1 then r.args.head?.map (·, r.integer.toNat) else none
  let out (is : List Il.Ins) (e up : Nat) : List Il.Ins × Nat := if up = 0 then (is, e) else (is ++ [.envUp w.held e up], w.held)
  match calls w.code with
  | some (e, up) => out [] e up
  | none =>
    -- Or one that is made here calls it, with a scope around that one.
    let inner := w.program.ones.toList.findSome? fun (k, o) =>
      if o.maker ≠ some w.self || k = g || deep ≥ 4 then none else match o.code with
        | .error _ => none
        | .ok c => match calls c with
          | some (0, up) => match w.code.all.find? fun r => r.op = "create.func" && r.slot = k with
            | some r => r.args.head?.map fun e => out [] e up
            | none => let (is, e) := w.scopeOf k (deep + 1); some (out is e up)
          | _ => none
    inner.getD ([.const w.held .undef], w.held)

/-- The instructions that make a function which is made later here: what makes it, and what keeps it in its scope -/
def With.moved (w : With) (g : Nat) : List Raw := match w.code.all.find? fun r => r.op = "create.func" && r.slot = g with
  | some r => r :: (w.code.all.filter fun q => q.op = "env.set" && (q.args.drop 1).head? = r.result).take 1
  | none => []

def With.isMoved (w : With) (r : Raw) : Bool :=
  (r.op = "create.func" && w.one.later.any (·.1 = r.slot)) ||
  (r.op = "env.set" && w.one.later.any fun (g, _) => match w.moved g with
    | [_, q] => q.args = r.args && q.slot = r.slot && q.depth = r.depth
    | _ => false)

/-- What there is in a block besides, each before which instruction: the functions made there that compiled code has no object of, or that it
made before -/
def With.besideIn (w : With) (code : List Raw) (block : Nat) : List (Nat × R (List Il.Ins)) :=
  let order (g : Nat) : Nat := (w.one.first.idxOf? g).getD w.one.first.length
  let asked (g : Nat) : Bool := (w.program.askedAt g).isSome
  let all := (w.one.unmade.filter fun u => !w.real || asked u.1).map (·, false) ++ w.one.later.map (·, true)
  let all := all.mergeSort fun (x, _) (y, _) => order x.1 < order y.1 || (order x.1 = order y.1 && x.1 ≤ y.1)
  all.filterMap fun ((g, b, at_), made) =>
    if b ≠ block then none else
    if made then some (at_, (w.moved g).flatMapM (ins w)) else
    let held := if asked g then w.free' else w.held
    let (is, e) := { w with held := if asked g then w.free else held }.scopeOf g
    -- A declaration's function is made before anything is done: as soon as there is the scope it is made in, and those declared before it are made.
    let from_ := match is with
      | .envUp _ e _ :: _ => e
      | _ => e
    let waitsFor (r : Raw) : Bool := r.result = some from_ || r.result = some w.given || (r.op = "create.func" && order r.slot < order g)
    let at_ := if w.one.first.contains g then at_ - ((code.take at_).reverse.takeWhile (!waitsFor ·)).length else at_
    some (at_, .ok (is ++ w.makes held g e))

/-- That of one instruction -/
def before (all : List (Nat × R (List Il.Ins))) (i : Nat) : R (List Il.Ins) := (all.filter (·.1 = i)).flatMapM (·.2)

/-- Before which instruction of its first block a function makes the record for those it keeps: when the scopes that are made before any function
is made or called are there -/
def With.keepsAt (w : With) : R Nat := do
  let some b := w.code.blocks.head? | return 0
  let beside := w.besideIn b.code 0
  let rec go (i last : Nat) : List Raw → R Nat
    | [] => return last
    | r :: rest => do
      if ["create.func", "coro.start", "call.direct", "func.ref"].contains r.op || !(← before beside i).isEmpty then return last
      go (i + 1) (if r.op = "env.create" then i + 1 else last) rest
  go 0 0 b.code

/-- Whether something new is given to nothing before the call of a method. bronze has the look-up of the method and the call in one
instruction, and makes what the call is given before that; here it is made between the two. Nothing can tell, as nothing has it before. -/
def waits (r : Raw) : List Raw → Bool
  | [] => false
  | q :: rest => r.isNew && match r.result with
    | none => false
    | some d =>
      if q.args.contains d then
        (q.op = "method.call" && q.args.head? ≠ some d) ||
        -- It is kept in a scope first, that nothing else has yet.
        (q.op = "env.set" && q.args.drop 1 = [d] && r.op = "create.func" && r.args.head? = q.args.head? && waits r rest) ||
        (["method.def.computed", "accessor.def.computed"].contains q.op && !(q.args.take 2).contains d) || waits q rest
      else (q.isConst || q.isNew || q.op = "env.get" || q.op = "module.env.get") && waits r rest

/-- The method that is called on a built-in object, if nothing else is done with that: it may as well be looked up at once, where the source
looks it up, as there is none but this one -/
def early (r : Raw) (rest : List Raw) (code : Code) : R (Option Str) := do
  if r.op ≠ "global.get" then return none
  let some x := r.key | return none
  let some d := r.result | return none
  if !Moves.builtIns.contains (← named x) then return none
  match code.all.filter (·.args.contains d) with
  | [q] => return if q.op = "method.call" && q.args.head? = some d && !(q.args.drop 1).contains d && rest.any (·.args.contains d) then q.key else none
  | _ => return none

def With.block (w : With) (k : Nat) (start : List Il.Ins) (keepsAt : Option Nat) (b : RawBlock) : R Il.Block := do
  let beside := w.besideIn b.code k
  let rec go (i : Nat) (out : Array Il.Ins) (waiting : List Il.Ins) (found : List (Nat × Nat)) : List Raw → R (Array Il.Ins × Il.Last)
    | [] => .ok (out, .none)
    | r :: rest => do
      let out := out ++ (if keepsAt = some i then w.keeping else []).toArray ++ (← before beside i).toArray
      if w.isMoved r then return ← go (i + 1) out waiting found rest
      match ← last w.free r with
      | some (more, l) => match rest with
        | [] => return (out ++ more.toArray, l)
        | _ => .error "a block that goes on after its end"
      | none =>
        -- A class: its function, what it extends, and its `prototype`.
        if w.isClass r then
          let some d := r.result | throw "a class that is not kept"
          let some e := r.args.head? | throw "a class without a scope"
          let get : List Il.Ins := if w.inOrder then [] else [.op (w.prototypeOf d) (.host (.plain Moves.prototypeOfClass)) [d]]
          let keeps := (w.makes d r.slot e).drop 1
          let closure : List Il.Ins := (w.makes d r.slot e).take 1
          if ((w.program.ones[r.slot]?).bind (·.extending)) = some false then
            return ← go (i + 1) (out ++ (closure ++ [Il.Ins.op d (.host (.plain "class")) [d]] ++ keeps ++ get).toArray) waiting found rest
          match rest with
          | q :: rest =>
            let [d', base] := q.args | throw "a class that extends nothing"
            if q.op ≠ "class.extend" || d' ≠ d then throw "a class that extends nothing"
            -- What it extends is looked at first: nothing can tell that from after the function is made.
            let looks := Il.Ins.op w.free (.host (.other "what a class extends")) [base]
            let first := if w.inOrder then closure ++ [looks] else looks :: closure
            return ← go (i + 2) (out ++ (first ++ [Il.Ins.op d (.host (.plain "class extending")) [d, base, w.free]] ++ keeps ++ get).toArray) waiting found rest
          | [] => throw "a class that extends nothing"
        -- The key of what is defined is made a property key before the function is made.
        if let some (how, o, k, f) ← w.computed r then
          let key : Il.Ins := if w.isKey k then .move w.free k else .op w.free .toKey [k]
          return ← go (i + 1) (out ++ ([key] ++ waiting ++ [Il.Ins.op w.free' (.host (.other how)) [o, w.free, f]]).toArray) [] found rest
        let is ← ins w r
        -- What keeps in a scope one that is not made yet waits with it.
        let keeps := r.op = "env.set" && waiting.any fun x => (Erase.writes x).any r.args.contains
        if !w.inOrder && (waits r rest || keeps) then go (i + 1) out (waiting ++ is) found rest else
        if let some method := ← early r rest w.code then
          let at_ := w.besides (r.result.getD 0)
          let get : List Il.Ins := if w.inOrder then [] else [.op at_ (.host (.get method)) [r.result.getD 0]]
          return ← go (i + 1) (out ++ (is ++ get).toArray) waiting ((r.result.getD 0, at_) :: found) rest
        if r.op = "method.call" then match r.args with
          | o :: args =>
            let (lookup, f) := match found.lookup o, is with
              | some f, .op _ get at_ :: _ => (if w.inOrder then [.op f get at_] else [], f)
              | _, _ => (is.take 1, w.free)
            go (i + 1) (out ++ (lookup ++ waiting ++ [Il.Ins.op (r.result.getD w.free) (.host .call) (f :: o :: args)]).toArray) [] found rest
          | [] => throw "a call of no method"
        else go (i + 1) (out ++ is.toArray) waiting found rest
  let (body, last) ← go 0 start.toArray [] [] b.code
  return ⟨b.params, body, last, b.handler⟩

/-- A function of the program, and what it was compiled to. Two things are read in either of two ways, which say the same: whether an array
pattern says that it closes an iterator that threw, and whether an `undefined` that ends a call by a name is one the call was written with. -/
def Program.pair (p : Program) (i : Nat) (closing exact real inOrder : Bool := false) : R (Fn × Il.Func) := do
  let some o := p.ones[i]? | throw "no function"
  let f ← if closing then o.closing.getD o.fn else o.fn
  let c ← o.code
  if c.superTwice then throw "a `super()` that may run after another"
  let n := c.values
  let module := if o.top then c.all.findSome? fun r => if r.op = "module.env.set" then r.args.head? else none else none
  let given := module.getD (n + 1)
  let own := if (p.kept.getD i []).isEmpty then given else n + 2
  let w : With := { real, inOrder, exact, program := p, self := i, one := o, code := c, env := if c.scope then 0 else n, given, own, called := n + 6, free := n + 3, free' := n + 4, held := n + 5 }
  let w := { w with second := (c.all.filterMap fun (r : Raw) => if r.op = "global.get" || w.isClass r then r.result else none).toArray }
  let start : List Il.Ins := if o.top && module.isNone then .const w.free .undef :: w.makesModule w.free 0 else []
  let keepsAt ← w.keepsAt
  let blocks ← c.blocks.zipIdx.mapM fun (b, k) => w.block k (if k = 0 then start else []) (if k = 0 then some keepsAt else none) b
  let params := (List.range c.params).drop (if c.scope then 1 else 0)
  return (f, ⟨c.this, w.env :: (n + 1) :: params, n + 8 + w.second.size,
    blocks.toArray⟩)

/-- The ways to read it (`closing`, `exact`), those that differ -/
def Program.readings (p : Program) (i : Nat) : List (Bool × Bool) :=
  match p.ones[i]? with
  | none => []
  | some o =>
    let blankEnds := match o.code with
      | .error _ => false
      | .ok c => c.all.any fun r => r.op = "call.direct" && r.args.getLast?.any fun a => c.all.any fun q => q.op = "const.undefined" && q.result = some a
    [(false, false), (true, false), (false, true), (true, true)].filter fun (closing, exact) =>
      (!closing || o.closing.isSome) && (!exact || blankEnds)

end Js.Read

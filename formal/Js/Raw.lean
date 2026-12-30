/-
A compiled function as bronze wrote it out, instruction by instruction, before
anything is said of what those mean (Read.lean); and what can be seen of it as
it stands there. This is among what is trusted.
-/
import Js.Functions
import Js.Il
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

/-- Whether it gives a generator the prototype that its function has for it (10.1.14), which is no more than a part of starting it here -/
def Raw.adopts (r : Raw) : Bool := r.op = "call.external" && r.key = some (Str.of "bronze_generator_adopt")

/-- Whether the function `g`, of which this is the code, gives the generator it starts the prototype of `g` and of no other: it asks for `g` by
its name, or finds it first in the record it was made in, where it is if `keepsFirst` says so of what makes it. -/
def Code.adoptsAsItself (c : Code) (g : Nat) : Bool := c.all.all fun r => !r.adopts || match r.args with
  | [a, f] => match c.all.filter (·.result = some a), c.all.filter (·.result = some f) with
    | [starts], [finds] => starts.op = "coro.start" &&
      if c.scope then finds.op = "env.get" && finds.args = [0] && finds.depth = 0 && finds.slot = 0 else finds.op = "func.ref" && finds.slot = g
    | _, _ => false
  | _ => false

/-- Whether the function object that `made` makes is put first in the record it is made in, and nothing else is -/
def Code.keepsFirst (c : Code) (made : Raw) : Bool :=
  match made.args with
  | [record] => match c.all.filter fun r => r.op = "env.set" && r.args.head? = some record && r.depth = 0 && r.slot = 0 with
    | [r] => r.args.drop 1 = made.result.toList
    | _ => false
  | _ => false

/-- Whether each use of the template object that `asks` asks for is of that, or, if it is not there yet, of the one that is made: the one block
that is gone through then makes it, does nothing else, and goes on where the other way does, with the new object in place of the one
there was none of. -/
def Code.makesTemplate (c : Code) (asks : Raw) : Bool :=
  match asks.result, c.blocks.filter (·.code.any fun r => r.op = "template.cached" && r.integer = asks.integer) with
  | some cached, [block] =>
    match block.code.filter (fun r => r.op = "is.nullish" && r.args = [cached]), block.code.getLast? with
    | [asked], some goes => match goes.yes, goes.no with
      | some yes, some no => goes.op = "br" && some goes.args = asked.result.map ([·]) && yes.args.isEmpty && yes.block ≠ no.block && no.args.contains cached &&
        -- The question is the only other use, and nobody else comes there.
        (c.all.filter (·.args.contains cached)).length = 1 &&
        (c.all.filter fun r => (r.yes.toList ++ r.no.toList).any (·.args.contains cached)).length = 1 &&
        (c.all.flatMap fun r => (r.yes.toList ++ r.no.toList).filter (·.block = yes.block)).length = 1 &&
        c.blocks.all (·.handler ≠ some yes.block) && match c.blocks[yes.block]? with
        | some makes => makes.params.isEmpty && match makes.code.reverse with
          | on :: made :: rest => on.op = "jump" && made.op = "template.object" && made.integer = asks.integer &&
            rest.all (fun r => ["create.array", "prop.set", "const.undefined", "box"].contains r.op) &&
            match on.yes, made.result with
            | some to, some new => to.block = no.block && to.args = no.args.map fun a => if a = cached then new else a
            | _, _ => false
          | _ => false
        | none => false
      | _, _ => false
    | _, _ => false
  | _, _ => false

end Js.Read

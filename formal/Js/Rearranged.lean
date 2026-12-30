/-
Which functions Read.lean reads otherwise than one instruction after the other,
each for what it does itself, and by which of its rules. Every rule says that
nothing can tell the difference. Of some that is proved (`byName`, `byMoves`, `byBoth`),
where the second and the third checker accept the function. Of the others no
proof here is: so the functions read by them are those of which more is trusted
than what an instruction does.
-/
import Js.Read
namespace Js.Read

/-- Two rules that are proved, and not trusted, of a program each function of which `Erase.erases` accepts (Literal.lean) -/
def byName : List String := ["a function called by its name is one that was made", "a function that compiled code has no object of is made"]

/-- Those that are proved, and not trusted, of a function that `Moves.follows` accepts (InOrder.lean) -/
def byMoves : List String := ["something new is made after the method it is for is looked up", "a method of a built-in object is looked up when that is",
  "what a class extends is looked at before its function is made", "the prototype of a class is read once", "the key of a method is made one before the function"]

/-- One more, if the second checker accepts each function of the program too -/
def byBoth : String := "undefined arguments at the end are not passed"

/-- The rules by which the function `i` is read -/
def Program.rules (p : Program) (i : Nat) (closing exact : Bool) : List String := Id.run do
  let some o := p.ones[i]? | return []
  let .ok c := o.code | return []
  let w : With := { exact, program := p, self := i, one := o, code := c, env := 0, given := 0, own := 0, called := 0, free := 0, free' := 0, held := 0 }
  let all := c.all
  let has (op : String) : Bool := all.any (·.op = op)
  let asked (g : Nat) : Bool := (p.askedAt g).isSome
  let rec inTurn (f : Raw → List Raw → Bool) : List Raw → Bool
    | [] => false
    | r :: rest => f r rest || inTurn f rest
  let anywhere (f : Raw → List Raw → Bool) : Bool := c.blocks.any fun b => inTurn f b.code
  let looksEarly (r : Raw) (rest : List Raw) : Bool := match early r rest c with
    | .ok (some _) => true
    | _ => false
  return [
    (byName[0], all.any fun r => ["call.direct", "func.ref"].contains r.op && !asked r.slot),
    (byName[1], o.unmade.any fun u => !asked u.1),
    ("the one object of a function is there from where that is declared", o.unmade.any fun u => asked u.1),
    ("a call by its name of a function that has one object is one of that", all.any fun r => r.op = "call.direct" && asked r.slot),
    ("a function declared is made later", !o.later.isEmpty),
    (byMoves[0], anywhere waits),
    (byMoves[1], anywhere looksEarly),
    (byMoves[2], has "class.extend"),
    (byMoves[3], all.any fun r => r.op = "prop.get" && r.key = some (Str.of "prototype") &&
      all.any fun q => w.isClass q && q.result = r.args.head?),
    (byMoves[4], has "method.def.computed" || has "accessor.def.computed"),
    (byBoth, !exact && all.any fun r => r.op = "call.direct" && r.args.getLast?.any w.isBlank),
    ("an array of the rest is what is in it", all.any fun r => r.result.any fun d => (w.restOf d).isSome),
    ("the object of a tagged template is there", has "template.object"),
    ("a function is named by an operation", all.any (·.namesFunctions)),
    ("a generator is given its prototype as it starts", all.any (·.adopts)),
    ("what is only asked its type is `typeof` of a name", all.any fun r => r.op = "global.get" && match all.filter fun q => r.result.any q.args.contains with
      | [q] => q.op = "typeof" || q.op = "typeof.is"
      | _ => false),
    ("arguments are listed where they are applied", has "apply.args"),
    ("a pattern says that it closes an iterator that threw", closing)
  ].filterMap fun (rule, is) => if is then some rule else none

end Js.Read

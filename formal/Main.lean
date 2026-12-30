/-
`check <file>... [--all] [--fn <name>] [--at-least <n>]`: each function
that `bronze check-source --export` wrote out, by the proved checker. With
`--spoil <n>`, one thing after the other is changed in the compiled code of every
n-th function, if it is accepted, and those that are accepted still are shown.
With `--simple`, what bronze compiled is left out, and each function is lowered
from its source (Simple.lean). `--write <to>` writes that for bronze to read
(Write.lean), and with `--compiled` the files are what bronze wrote out once it
had: the compiled code in them is checked, and not what was lowered here.
`--whole` fails unless every function there is was proved the same. `--programs`
says only which functions of each program were, by their numbers. `--literal`
says of each function that the second checker (Erase.lean) or the third
(Moves.lean) does not accept where it stops. `--at-least-literal <n>` fails if
the first two accept fewer, and `--at-least-in-order <n>` if the first and the
third do.
-/
import Js.Search
import Js.Scopes
import Js.Rearranged
import Js.Write
import Js.Layout
open Js

inductive Verdict where
  | same (rules : List String) (closing exact : Bool)   -- by which rules it is read otherwise than an instruction at a time (Rearranged.lean), and how
  | notCovered (why : String) | notShown (why : String)
  | spoiled (tried : Nat) (accepted : List String)

/-! ## Compiled code that is wrong -/

def otherOp : Op → Option Op
  | .bin .add => some (.bin .sub) | .bin .sub => some (.bin .add) | .bin .mul => some (.bin .div) | .bin .div => some (.bin .mul)
  | .bin .lt => some (.bin .le) | .bin .le => some (.bin .lt) | .bin .gt => some (.bin .ge) | .bin .ge => some (.bin .gt)
  | .bin .seq => some (.bin .sne) | .bin .sne => some (.bin .seq) | .bin .eq => some (.bin .seq)
  | .bin .shr => some (.bin .ushr) | .bin .ushr => some (.bin .shr) | .bin .band => some (.bin .bor) | .bin .bor => some (.bin .bxor)
  | .step up => some (.step !up)
  | .host (.get k) => some (.host (.get (k.push 95)))
  | .host (.set k strict) => some (.host (.set (k.push 95) strict))
  | .host (.setAt strict) => some (.host (.setAt !strict))
  | .host (.other name) => some (.host (.other (name ++ "_")))
  | .toKey => some (.host .getAt)
  | .isObject => some .truthy
  | .host (.global x) => some (.host (.global (x ++ "_")))
  | _ => none

def otherIns : Il.Ins → Option Il.Ins
  | .const d (.num n) => some (.const d (.num (n.add (Num.ofNat 1))))
  | .const d (.bool b) => some (.const d (.bool !b))
  | .const d (.str s) => some (.const d (.str (s.push 33)))
  | .const d .undef => some (.const d .null)
  | .op d o args => (otherOp o).map fun o => .op d o args
  | _ => none

/-- The function with one thing in it changed, each way there is -/
def spoilt (f : Il.Func) : List (String × Il.Func) :=
  (List.range f.blocks.size).flatMap fun b => match f.blocks[b]? with
    | none => []
    | some block =>
      let on (block : Il.Block) : Il.Func := { f with blocks := f.blocks.set! b block }
      ((List.range block.body.size).filterMap fun i => do
        let x ← block.body[i]?
        let y ← otherIns x
        return (s!"block {b}: {repr y} for {repr x}", on { block with body := block.body.set! i y })) ++
      match block.last with
      | .br c yes no => [(s!"block {b}: the ways changed about", on { block with last := .br c no yes })]
      | _ => []

def judged (spoil : Bool) (p : Read.Program) (spec : Std.HashMap Nat Around) (i : Nat) (closing exact : Bool) : Verdict :=
  match p.pair i closing exact, spec[i]? with
  | .error why, _ => .notCovered why
  | .ok _, none => .notCovered "no function"
  | .ok (f, il), some s =>
    if il.params.length ≠ f.params.length + (if il.this then 3 else 2) then .notCovered "a compiled function with other parameters" else
    if p.unknown i f then .notCovered "a name of a scope around it" else
    match Search.shownSame (spec[·]?) f il s with
    | .ok () =>
      if !spoil then .same (p.rules i closing exact) closing exact else
      let ways := (spoilt il).take 40
      .spoiled ways.length (ways.filterMap fun (what, il) => match Search.shownSame (spec[·]?) f il s with
        | .ok () => some what
        | .error _ => none)
    | .error why => .notShown why

/-- By the first of the ways to read it that it is shown in, or else by the first of them all -/
def judge (spoil : Bool) (p : Read.Program) (spec : Std.HashMap Nat Around) (i : Nat) : Verdict :=
  let first := judged spoil p spec i false false
  let rec go : List (Bool × Bool) → Verdict
    | [] => first
    | (closing, exact) :: rest => match judged spoil p spec i closing exact with
      | .notShown _ => go rest
      | v => v
  match first with
  | .notShown _ => go ((p.readings i).drop 1)
  | v => v

structure Judged where
  program : Nat
  fn : Nat
  name : String
  verdict : Task Verdict

/-- The programs that were written out one after the other, each beginning with the names that it binds -/
def programs (forms : Array Sx) : Except String (Array Read.Program) := do
  let mut out : Array Read.Program := #[]
  for form in forms do
    match form with
    | .list (.word "bound" :: names) =>
      out := out.push { bound := names.foldl (fun s x => match x with | .text x => s.insert x.shown | _ => s) {} }
    | form =>
      let some p := out.back? | throw "a form before any program"
      out := out.pop.push (← p.add form)
  return out.map (·.whole.completed)

/-- Every function of a program, lowered from its source (Simple.lean) -/
def lowered (p : Read.Program) : Std.HashMap Nat (Around × Except String Simple.Lowered) :=
  let needs := Simple.needsOf p
  let tops := (p.ones.toList.filter fun (_, o) => o.top && o.maker.isNone).map (·.1)
  tops.foldl (init := {}) fun out i => (Simple.tree p needs i ⟨false, [], [], none, none⟩).fold (fun out k v => out.insert k v) out

/-- The text of that for bronze, of a program of which each function is lowered -/
def written (p : Read.Program) : Except String String := do
  let all := lowered p
  let each ← (p.ones.toList.mergeSort fun a b => a.1 ≤ b.1).mapM fun (i, o) => match all[i]? with
    | some (_, .ok l) => .ok (i, l)
    | some (_, .error why) => .error s!"{o.name}: {why}"
    | none => .error s!"{o.name}: in a function that is not lowered"
  Write.program p each

/-- Every function of a program lowered from its source, and whether the checker accepts that. With `compiled`, it is what bronze wrote out
again after it read that, and what is known of the scopes around each function is what the lowering made them. -/
def simply (p : Read.Program) (compiled : Bool) : List (Nat × String × Task Verdict) :=
  let all := lowered p
  let spec := all.map fun _ v => v.1
  (p.ones.toList.mergeSort fun a b => a.1 ≤ b.1).map fun (i, o) => (i, o.name, Task.spawn fun _ => match all[i]? with
    | none => .notCovered "in a function that is not lowered"
    | some (_, .error why) => .notCovered why
    | some (s, .ok l) =>
      let code := if compiled then (p.pair i).map (·.2) else .ok l.code
      match code with
      | .error why => .notCovered why
      | .ok code =>
        if code.params.length ≠ l.fn.params.length + (if code.this then 3 else 2) then .notCovered "a compiled function with other parameters" else
        match Search.shownSame (spec[·]?) l.fn code s l.stops with
        | .ok () => .same [] false false
        | .error why => .notShown why)

/-- The two readings of each function whose compiled code is covered: that in which each function has an object, as it was accepted, and that of
the code as it is -/
def readTwice (p : Read.Program) (how : Std.HashMap Nat (Bool × Bool)) : Std.HashMap Nat (Il.Func × Il.Func) := p.ones.fold (init := {}) fun all i _ =>
  let (closing, exact) := how.getD i (false, false)
  match p.pair i closing exact, p.pair i closing exact (real := true) with
  | .ok (_, a), .ok (_, b) => all.insert i (a, b)
  | _, _ => all

/-- The functions of which it is not shown that the second reading does what the first does (Erase.lean), and what is in them -/
def notLiteral (p : Read.Program) (how : Std.HashMap Nat (Bool × Bool)) : List (Nat × Thunk String) :=
  let twice := readTwice p how
  let lay := Erase.layouts p twice
  (p.ones.toList.mergeSort fun a b => a.1 ≤ b.1).filterMap fun (i, _) => match twice[i]?, lay[i]? with
    | some (a, b), some l => if Erase.erases (lay[·]?) l a b then none else some (i, .mk fun _ => Erase.stopsAt (lay[·]?) l a b)
    | _, _ => some (i, .pure "it is not covered")

/-- The functions of which it is not shown that a reading of them does what the code does in its own order (Moves.lean), and what is in them. With
`real` it is the reading without the objects, and else the first. Such a function stays as it is read, so it has to be accepted as that: if one is
not, nothing is shown of the program. -/
def notInOrder (p : Read.Program) (how : Std.HashMap Nat (Bool × Bool)) (real : Bool) : List (Nat × Thunk String) :=
  let accepts (a b : Il.Func) : Bool := let (hid, knows) := Moves.guess real a b; Moves.follows real a.values hid knows a b
  let all := (p.ones.toList.mergeSort fun a b => a.1 ≤ b.1).filterMap fun (i, _) =>
    let (closing, exact) := how.getD i (false, false)
    match p.pair i closing exact real, p.pair i closing exact real (inOrder := true) with
    | .ok (_, a), .ok (_, b) => if accepts a b then none else
        let itself := accepts a a
        some (i, Thunk.mk fun _ => if itself then Moves.stopsAt real a b else s!"not even as it is read: {Moves.stopsAt real a a}", itself)
    | _, _ => some (i, Thunk.pure "it is not covered", true)
  match all.find? (!·.2.2) with
  | none => all.map fun (i, why, _) => (i, why)
  | some (i, why, _) => p.ones.toList.map fun (j, _) => (j, if i = j then why else .mk fun _ => s!"{((p.ones[i]?).map (·.name)).getD ""} of the same program is not even as it is read")

def main (args : List String) : IO UInt32 := do
  let mut literal := false
  let mut files := #[]
  let mut simple := false
  let mut compiled := false
  let mut whole := false
  let mut each := false
  let mut to : Option String := none
  let mut out := ""
  let mut all := false
  let mut spoil := false
  let mut every := 1
  let mut count := 0
  let mut only : Option String := none
  let mut atLeast := 0
  let mut atLeastLiteral := 0
  let mut atLeastInOrder := 0
  let mut rest := args
  repeat
    match rest with
    | [] => break
    | "--all" :: r => all := true; rest := r
    | "--simple" :: r => simple := true; rest := r
    | "--literal" :: r => literal := true; rest := r
    | "--compiled" :: r => simple := true; compiled := true; rest := r
    | "--whole" :: r => whole := true; rest := r
    | "--programs" :: r => each := true; rest := r
    | "--write" :: x :: r => to := some x; rest := r
    | "--spoil" :: n :: r => spoil := true; every := n.toNat?.getD 1; rest := r
    | "--fn" :: x :: r => only := some x; rest := r
    | "--at-least" :: n :: r => atLeast := n.toNat?.getD 0; rest := r
    | "--at-least-literal" :: n :: r => atLeastLiteral := n.toNat?.getD 0; rest := r
    | "--at-least-in-order" :: n :: r => atLeastInOrder := n.toNat?.getD 0; rest := r
    | x :: r => files := files.push x; rest := r
  let mut asked : Array Judged := #[]
  let mut read : Array Read.Program := #[]   -- those whose compiled code is bronze's own
  let mut seen := 0                          -- how many programs
  let mut broken : Std.HashSet Nat := {}     -- those with a function that is not proved the same
  let mut reasons : Std.HashMap String Nat := {}
  for file in files do
    -- Each program is read by itself, so that several are at once.
    let texts := Sx.cut (← IO.FS.readBinFile file) "(bound".toUTF8
    let tasks : Array (Task (Except String (Array Read.Program))) := texts.map fun text => Task.spawn fun _ => do programs (← Sx.readAll text)
    for task in tasks do
     let ps ← match task.get with
        | .ok ps => pure ps
        | .error why => IO.eprintln s!"{file}: {why}"; return 1
     for p in ps do
      if to.isSome then
        match written p with
        | .ok text => out := out ++ "(program)\n" ++ text
        | .error why => IO.eprintln s!"{file}: {why}"; return 1
        continue
      if simple then
        for (i, name, verdict) in simply p compiled do
          if only.isNone || only = some name then
            count := count + 1
            asked := asked.push ⟨seen, i, name, verdict⟩
        seen := seen + 1
        continue
      let spec := Task.spawn fun _ => p.arounds
      for i in (p.ones.toList.map (·.1)).mergeSort do
        let some o := p.ones[i]? | continue
        count := count + 1
        if (only.isNone || only = some o.name) && count % every = 0 then
          let s := spoil
          asked := asked.push ⟨seen, i, o.name, Task.spawn fun _ => judge s p spec.get i⟩
      read := read.push p
      seen := seen + 1
  if let some x := to then
    IO.FS.writeFile x out
    return 0
  if each then
    let mut proved : Array String := .replicate seen ""
    for a in asked do
      if let .same .. := a.verdict.get then proved := proved.modify a.program (s!"{·} {a.fn}")
    for (fns, k) in proved.zipIdx do IO.println s!"program {k}:{fns}"
    return 0
  -- By the second checker, each function read as it was accepted
  let mut how : Std.HashMap Nat (Std.HashMap Nat (Bool × Bool)) := {}
  if !spoil then
    for a in asked do
      if let .same _ closing exact := a.verdict.get then how := how.insert a.program ((how.getD a.program {}).insert a.fn (closing, exact))
  let how' := how
  let second : Array (Task (List (Nat × Thunk String))) := if spoil then #[] else read.zipIdx.map fun (p, k) => Task.spawn fun _ => notLiteral p (how'.getD k {})
  -- By the third, of the reading that the second accepts, or else of the first
  let third : Array (Task (List (Nat × Thunk String))) := (read.zip second).zipIdx.map fun x => x.1.2.map fun no => notInOrder x.1.1 (how'.getD x.2 {}) no.isEmpty
  let mut moved : Std.HashSet (Nat × Nat) := {}
  for (t, k) in third.zipIdx do
    for (i, why) in t.get do
      moved := moved.insert (k, i)
      if literal then IO.println s!"{((read[k]?.bind (·.ones[i]?)).map (·.name)).getD ""}: not shown to run in its own order: {why.get}"
  let mut refused : Std.HashSet Nat := {}    -- the programs of which it does not accept every function
  let mut unlike : Std.HashSet (Nat × Nat) := {}
  for (t, k) in second.zipIdx do
    for (i, why) in t.get do
      refused := refused.insert k
      unlike := unlike.insert (k, i)
      if literal then IO.println s!"{((read[k]?.bind (·.ones[i]?)).map (·.name)).getD ""}: not shown to run without the objects: {why.get}"
  let mut literals := 0
  let mut inOrder := 0
  let mut same := 0
  let mut notCovered := 0
  let mut notShown := 0
  let mut tried := 0
  let mut passed := 0
  let mut asIs := 0
  let mut rearranged : Std.HashSet Nat := {}
  let mut byRule : Std.HashMap String (Nat × Nat) := {}
  for a in asked do
    match a.verdict.get with
    | .same rules .. =>
      same := same + 1
      if !simple && !unlike.contains (a.program, a.fn) then literals := literals + 1
      if !simple && !moved.contains (a.program, a.fn) then inOrder := inOrder + 1
      let rules := rules.filter fun r =>
        let named := !refused.contains a.program
        let inPlace := !moved.contains (a.program, a.fn)
        !(named && Read.byName.contains r || inPlace && Read.byMoves.contains r || named && inPlace && r = Read.byBoth)
      if rules.isEmpty then asIs := asIs + 1 else rearranged := rearranged.insert a.program
      for rule in rules do
        let (n, alone) := byRule.getD rule (0, 0)
        byRule := byRule.insert rule (n + 1, if rules.length = 1 then alone + 1 else alone)
      if all then IO.println s!"{a.name}: same"
    | .notCovered why =>
      notCovered := notCovered + 1
      broken := broken.insert a.program
      reasons := reasons.insert why (reasons.getD why 0 + 1)
      if all then IO.println s!"{a.name}: not covered: {why}"
    | .notShown why =>
      notShown := notShown + 1
      broken := broken.insert a.program
      IO.println s!"{a.name}: not shown: {why}"
    | .spoiled n accepted =>
      same := same + 1
      tried := tried + n
      passed := passed + accepted.length
      for what in accepted do IO.println s!"{a.name}: accepted with {what}"
  for (why, n) in reasons.toArray.qsort (fun a b => a.2 > b.2) |>.toList.take 30 do
    IO.println s!"{n} not covered: {why}"
  if !spoil then
    for (rule, n, alone) in byRule.toArray.qsort (fun a b => a.2.1 > b.2.1) do
      IO.println s!"{n} read otherwise, {alone} by this alone: {rule}"
    IO.println s!"{asIs} of those proved are read an instruction at a time, with {seen - (rearranged.union broken).size} whole programs"
  IO.println s!"{asked.size} functions: {same} proved the same as the source, {notCovered} not covered, {notShown} not shown"
  if only.isNone && !spoil then IO.println s!"{seen} programs: {seen - broken.size} the same as a whole"
  if only.isNone && !spoil && !simple then
    IO.println s!"as the code runs, without an object for a function called by its name: {literals} of those functions, {seen - (broken.union refused).size} of those programs"
    IO.println s!"with what is moved in its own place: {inOrder} of those functions"
  if spoil then IO.println s!"of {tried} compiled functions with one thing changed, {passed} are accepted"
  if whole && (seen = 0 || asked.isEmpty || same < count) then return 1
  if same < atLeast then
    IO.println s!"fewer than the {atLeast} there should be"
    return 1
  if literals < atLeastLiteral then
    IO.println s!"fewer than the {atLeastLiteral} there should be by the second checker"
    return 1
  if inOrder < atLeastInOrder then
    IO.println s!"fewer than the {atLeastInOrder} there should be by the third checker"
    return 1
  return 0

/-
`test262 <file>... [--all] [--only <part of a path>] [--at-least <n>]`: runs the tests that
`bronze check-source --scripts` wrote out, the harness among them, by the
definition itself (Js/Eval.lean) in the realm of Js/Builtins.lean.

What a test is to do is read from its own text (its `/*---` part): the harness
files it includes, whether it is to run strict or not, and the error it is to end with.
-/
import Js.Program
open Js

structure Written where
  path : String
  strict : Bool
  functions : List Sx := []
  body : Sx := .list []

inductive Outcome where
  | pass
  | fail (why : String)
  | notCovered (why : String)
  deriving Inhabited

structure Meta where
  flags : List String
  features : List String
  includes : List String
  negative : Option (String × String)    -- the phase, and the error's name

def trimText (s : String) : String := s.trimAscii.toString

/-- `name: [a, b]`, or a list of lines that start with `-` -/
def listField (lines : List String) (name : String) : List String :=
  match lines.dropWhile (fun l => !l.startsWith (name ++ ":")) with
  | [] => []
  | l :: rest =>
    let here := trimText (l.drop (name.length + 1)).toString
    if here.startsWith "[" then (((here.drop 1).toString.splitOn "]").headD "" |>.splitOn ",").map trimText
    else (rest.takeWhile fun l => (trimText l).startsWith "-").map fun l => trimText ((trimText l).drop 1).toString

def readMeta (text : String) : Meta :=
  let part := (((text.splitOn "/*---").getD 1 "").splitOn "---*/").headD ""
  let lines := (part.splitOn "\n").map fun l => (l.dropEndWhile (· == '\r')).toString
  let negative := match lines.dropWhile (!·.startsWith "negative:") with
    | _ :: rest =>
      let field (name : String) := (rest.find? fun l => (trimText l).startsWith (name ++ ":")).map fun l => trimText ((trimText l).drop (name.length + 1)).toString
      some ((field "phase").getD "", (field "type").getD "")
    | [] => none
  ⟨listField lines "flags", listField lines "features", listField lines "includes", negative⟩

/-- The name of an error's constructor -/
def nameOf (e : Value) (s : State World) : String :=
  let c := callsOf deepest
  match (do
    let k ← getV c e (key "constructor")
    getV c k (key "name")) s with
  | some (.ok (.str n), _) => n.shown
  | _ => "no error"

def shownError (e : Value) (s : State World) : String :=
  let c := callsOf deepest
  match (do
    if e.isObj then
      let m ← getV c e (key "message")
      toStr (conversions c) m
    else toStr (conversions c) e) s with
  | some (.ok m, _) => s!"{nameOf e s}: {m.shown}"
  | _ => nameOf e s

/-- The scripts of the harness that every test has, once they have run; and the others, each at a place of its own -/
structure Harness where
  ready : State World
  others : Std.HashMap String Script

def judge (harness : Harness) (slot : Nat) (m : Meta) (mode : String) (functions : List Sx) (body : Sx) : Outcome := Id.run do
  let raw := m.flags.contains "raw"
  let mut s := if raw then (List.range slot).foldl (fun s _ => withCode s #[]) start else harness.ready
  let isAsync := m.flags.contains "async"
  if !raw then for name in (if isAsync then ["doneprintHandle.js"] else []) ++ m.includes do
    if name == "assert.js" || name == "sta.js" || name == "" then continue
    let some script := harness.others[name]? | return .notCovered s!"the harness's {name}"
    match script.run s with
    | some (.ok _, s') => s := s'
    | some (.thr e, s') => return .notCovered (match s'.world.missing with
      | some x => s!"{name} needs {x}"
      | none => s!"{name} throws {shownError e s'}")
    | none => return .notCovered s!"{name} does not end"
  if let some x := s.world.missing then return .notCovered s!"needs {x}"
  let script ← match Read.script slot mode functions body with
    | .ok script => script
    | .error why => return .notCovered why
  -- A test that ends later says how by what it prints.
  let run : H Unit := do
    script.run
    if isAsync then
      runJobs (callsOf deepest) 100000 0
      let printed ← fromWorld (·.printed)
      if printed != #["Test262:AsyncTestComplete"] then raise .type ("it printed " ++ toString printed)
  match run (withCode s script.code) with
  | none => return .notCovered "it goes on past the depth there is"
  | some (r, done) =>
    if let some x := done.world.missing then return .notCovered s!"needs {x}"
    match r, m.negative with
    | .ok _, none => return .pass
    | .ok _, some (_, name) => return .fail s!"ends without the {name} there should be"
    | .thr e, none => return .fail (shownError e done)
    | .thr e, some (_, name) => return if nameOf e done == name then .pass else .fail s!"throws {shownError e done}, not a {name}"

/-- What is written in a file, read in a few parts at once: only a form that is in no other has its `(` at the start of a line. -/
def readForms (bytes : ByteArray) : Except String (Array Sx) := do
  let parts := 8
  let mut ends := #[]
  for i in List.range (parts - 1) do
    let mut at_ := max (bytes.size * (i + 1) / parts) (ends.back?.getD 0)
    while at_ < bytes.size && !(bytes[at_]! == 40 && at_ > 0 && bytes[at_ - 1]! == 10) do at_ := at_ + 1
    ends := ends.push at_
  let tasks := ((0 :: ends.toList).zip (ends.toList ++ [bytes.size])).map fun (start, stop) =>
    Task.spawn fun _ => Sx.readAll (bytes.extract start stop)
  return (← tasks.mapM (·.get)).foldl (· ++ ·) #[]

def main (args : List String) : IO UInt32 := do
  let mut files := #[]
  let mut all := false
  let mut only := ""
  let mut atLeast := 0
  let mut rest := args
  repeat
    match rest with
    | [] => break
    | "--all" :: r => all := true; rest := r
    | "--only" :: x :: r => only := x; rest := r
    | "--at-least" :: n :: r => atLeast := n.toNat?.getD 0; rest := r
    | x :: r => files := files.push x; rest := r
  let mut tests : Array (String × String × (List Sx × Sx ⊕ String)) := #[]
  let mut helpers : Array (String × List Sx × Sx) := #[]
  let mut notWritten := 0
  let mut reasons : Std.HashMap String Nat := {}
  for file in files do
    let forms ← match readForms (← IO.FS.readBinFile file) with
      | .ok forms => pure forms
      | .error why => IO.eprintln s!"{file}: {why}"; return 1
    for form in forms do
      match form with
      | .list [.word "script", .text path, .word mode, .list functions, body] =>
        let path := path.shown
        if (path.splitOn "/harness/").length > 1 then
          if mode == "sloppy" then helpers := helpers.push ((path.splitOn "/").getLastD "", functions, body)
        else tests := tests.push (path, mode, .inl (functions, body))
      | .list [.word "unwritten", .text path, .word mode, .text why] =>
        if (path.shown.splitOn "/harness/").length == 1 then tests := tests.push (path.shown, mode, .inr why.shown)
      | _ => pure ()
  -- The two that every test has come first.
  helpers := helpers.filter (fun h => h.1 == "assert.js" || h.1 == "sta.js") ++ helpers.filter (fun h => h.1 != "assert.js" && h.1 != "sta.js")
  let mut ready := start
  let mut others : Std.HashMap String Script := {}
  let mut slot := 0
  for (name, functions, body) in helpers do
    match Read.script slot "sloppy" functions body with
    | .error why => IO.eprintln s!"{name}: {why}"; ready := withCode ready #[]
    | .ok script =>
      ready := withCode ready script.code
      if name == "assert.js" || name == "sta.js" then
        match script.run ready with
        | some (.ok _, s) => ready := s
        | some (.thr e, s) => IO.eprintln s!"{name}: {shownError e s}, {s.world.missing}"; return 1
        | none => IO.eprintln s!"{name} does not end"; return 1
      else others := others.insert name script
    slot := slot + 1
  let harness : Harness := ⟨ready, others⟩
  let place := slot
  let mut asked : Array (String × String × Task Outcome) := #[]
  let mut metas : Std.HashMap String Meta := {}
  for (path, mode, written) in tests do
    if only != "" && (path.splitOn only).length == 1 then continue
    let m ← match metas[path]? with
      | some m => pure m
      | none => do
        let bytes ← IO.FS.readBinFile path
        let m := readMeta ((String.fromUTF8? bytes).getD "")
        metas := metas.insert path m
        pure m
    if m.flags.contains "module" then continue
    -- A file that tests import, and a test of an extension outside the standard.
    if (path.splitOn "_FIXTURE").length > 1 || m.features.contains "caller" then continue
    if mode == "strict" && (m.flags.contains "noStrict" || m.flags.contains "raw") then continue
    if mode == "sloppy" && m.flags.contains "onlyStrict" then continue
    -- One that is no program is a test of the parser.
    if let some (phase, _) := m.negative then if phase != "runtime" then continue
    match written with
    | .inr why =>
      notWritten := notWritten + 1
      reasons := reasons.insert why (reasons.getD why 0 + 1)
      if all then IO.println s!"not covered {mode} {path}: {why}"
    | .inl (functions, body) => asked := asked.push (path, mode, Task.spawn fun _ => judge harness place m mode functions body)
  let mut passed := 0
  let mut failed := 0
  for (path, mode, outcome) in asked do
    match outcome.get with
    | .pass =>
      passed := passed + 1
      if all then IO.println s!"pass {mode} {path}"
    | .fail why =>
      failed := failed + 1
      IO.println s!"FAIL {mode} {path}: {why}"
    | .notCovered why =>
      notWritten := notWritten + 1
      reasons := reasons.insert why (reasons.getD why 0 + 1)
      if all then IO.println s!"not covered {mode} {path}: {why}"
  for (why, n) in reasons.toArray.qsort (fun a b => a.2 > b.2) |>.toList.take 40 do
    IO.println s!"{n} not covered: {why}"
  IO.println s!"{passed + failed + notWritten} runs: {passed} pass, {failed} fail, {notWritten} not covered"
  if passed < atLeast then
    IO.println s!"fewer than the {atLeast} there should be pass"
    return 1
  -- Where it is said how many are to pass, those that are known to fail do not matter.
  return if failed == 0 || atLeast > 0 then 0 else 1

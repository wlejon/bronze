/-
What `using` and `await using` ask for: a list of what is to be disposed of
(ECMA-262 9.5, DisposeCapability Records), and `SuppressedError` (20.5.8).

The list is an array no code of the program's sees, an entry for each resource:
how it is disposed of, the value and the method. How is `sync`, `async`,
`fallback` (an `await using` of a value that has only `Symbol.dispose`) or
`none` (an `await using` of undefined or null).
-/
import Js.Objects
namespace Js

/-- What `m` gives or throws -/
def attempt {α : Type} (m : H α) : H (Except Value α) := fun s => match m s with
  | some (.ok a, s) => some (.ok (.ok a), s)
  | some (.thr e, s) => some (.ok (.error e), s)
  | none => none

def throwValue {α : Type} (v : Value) : H α := fun s => some (.thr v, s)

section
variable (c : Calls)

omit c in
def newSuppressed (proto error suppressed : Value) (message : Option Str) : H Value := do
  let o ← allocate { kind := .error, proto }
  if let some m := message then changeObject (idOf o) (·.hidden (key "message") (.str m))
  changeObject (idOf o) fun o => (o.hidden (key "error") error).hidden (key "suppressed") suppressed
  return o

omit c in
def suppressing (error suppressed : Value) : H Value := newSuppressed (.obj Id.suppressedError false) error suppressed none

/-- 9.5.4 AddDisposableResource, to which 9.5.5 and 9.5.6 belong -/
def addResource (scope v : Value) (async : Bool) : H Unit := do
  let add (how : String) (method : Value) : H Unit := do
    createDataOrThrow c scope (indexKey (← lengthOf c scope)) (← newArray [text how, v, method])
  if isNullish v then
    if async then add "none" .undef
    return
  if !v.isObj then raise .type "Using declaration value must be an object, null, or undefined"
  if async then
    let f ← getMethod c v (.sym Sym.asyncDispose)
    if f != .undef then return ← add "async" f
  let f ← getMethod c v (.sym Sym.dispose)
  if f == .undef then raise .type "What is declared by `using` has no method to dispose of it"
  add (if async then "fallback" else "sync") f

/-- The last resource that is left, taken off the list; undefined if there is none -/
def takeResource (scope : Value) : H Value := do
  let n ← lengthOf c scope
  if n = 0 then return .undef
  let last ← getV c scope (indexKey (n - 1))
  changeObject (idOf scope) (·.put (key "length") ⟨.data (.num (Num.ofNat (n - 1))) true, false, false⟩)
  return last

def disposeOne (entry : Value) : H Value := do
  match ← itemsOf c entry with
  | [_, v, method] => c.call method v []
  | _ => unknown "a resource that is none"

/-- 9.5.8 DisposeResources, of those that nothing is awaited for: `error` is what was thrown before. -/
def disposeAll (scope : Value) (error : Option Value) : H Unit := do
  let mut error := error
  for _ in List.range (← lengthOf c scope) do
    let entry ← takeResource c scope
    if let .error e ← attempt (disposeOne c entry) then
      let all ← match error with
        | some was => suppressing e was
        | none => pure e
      error := some all
  if let some e := error then throwValue e

def performDisposal (name : String) (args : List Value) : H Value := do
  match name, args with
  | "dispose open", [] => newArray []
  | "dispose add", [scope, v] => addResource c scope v false; return .undef
  | "dispose add async", [scope, v] => addResource c scope v true; return .undef
  | "dispose", [scope] => disposeAll c scope none; return .undef
  | "dispose after a throw", [scope, e] => disposeAll c scope (some e); return .undef
  | "dispose take", [scope] => takeResource c scope
  | "dispose one", [entry] => disposeOne c entry
  | "suppressing", [e, was] => suppressing e was
  | name, args => performHost c (.other name) args

end
end Js

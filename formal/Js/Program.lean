/-
Whole programs: classic scripts that run one after the other in one realm
(ECMA-262 16.1), with functions, whose calls are the definition's (Eval.lean).
-/
import Js.Coroutine
import Js.Functions
namespace Js

/-- As deep as the evaluation of one function goes. A program that goes on past it is taken for one that does not end. -/
def fuel : Nat := 1000000

/-- 10.4.4.6 CreateUnmappedArgumentsObject, 10.4.4.7 CreateMappedArgumentsObject -/
def newArguments (f : Value) (d : Def) (record : Nat) (args : List Value) : H Value := do
  let mapped := !d.fn.strict && d.simple
  let map := if !mapped then [] else (d.fn.params.zipIdx.filter fun (x, i) =>
    i < args.length && !(d.fn.params.drop (i + 1)).contains x).map fun (x, i) => (Str.of (toString i), x)
  let o : Obj := { kind := .arguments record map, proto := .obj Id.object false }
  let o := o.hidden (key "length") (nat args.length)
  let o := args.zipIdx.foldl (fun o (v, i) => o.put (indexKey i) ⟨.data v true, true, true⟩) o
  let values := ((← fromWorld fun w => (w.objects.getD Id.array default).props[key "values"]?).map (·.2.slot)).getD default
  let values := match values with
    | .data v _ => v
    | _ => .undef
  let o := o.hidden (.sym Sym.iterator) values
  let thrower := Value.obj Id.throwTypeError true
  allocate (if mapped then o.hidden (key "callee") f else o.put (key "callee") ⟨.accessor thrower thrower, false, false⟩)

/-- 10.2.11 FunctionDeclarationInstantiation: the record of a call. `this` is none in a derived class's constructor, whose `super()` gives it
one. -/
def enter (f : Value) (d : Def) (scope : Value) (this : Option Value) (args : List Value) (newTarget : Value) : H Value := do
  let cells := (entryCells d.fn .undef args).filter (fun (k, _) => k ≠ .name "this")
  let cells := if d.kind = .arrow then cells else (.name "this", ⟨this, true⟩) :: (.name "new.target", ⟨some newTarget, true⟩) :: cells
  let cells ← match d.rest with
    | some x => do pure ((.name x, ⟨some (← newArray (args.drop d.fn.params.length)), false⟩) :: cells)
    | none => pure cells
  let given := d.usesArguments && !d.fn.params.contains "arguments" && d.rest != some "arguments"
  let env ← newRecord scope (if given then (.name "arguments", ⟨none, false⟩) :: cells else cells)
  if given then
    if let .record a := env then initBinding env "arguments" (← newArguments f d a args)
  return env

/-- 10.2.1.4 OrdinaryCallEvaluateBody of a function of the program's: what it returns, if it does, and the record of the call -/
def runClosure (c : Calls) (f : Value) (d : Def) (scope : Value) (this : Option Value) (args : List Value) (newTarget : Value) : H (Option Value × Value) := do
  let env ← enter f d scope this args newTarget
  let ctx : Ctx World := ⟨hostOf c, d.fn.strict⟩
  match ← evalBlock ctx env fuel d.fn.body with
  | .ret v => return (some v, env)
  | _ => return (none, env)

/-- 10.2.1 [[Call]] -/
def callClosure (c : Calls) (f : Value) (code : Nat) (scope this : Value) (args : List Value) : H Value := do
  let d ← fromWorld (·.definition code)
  if d.kind matches .base | .derived then raise .type "Class constructor cannot be invoked without 'new'"
  let this ← if d.kind = .arrow || d.fn.strict then pure this else sloppyThis this
  if let some kind := d.suspends then return ← startCoroutine c kind f (← enter f d scope (some this) args .undef) d.fn.strict d.fn.body
  return (← runClosure c f d scope (some this) args .undef).1.getD .undef

/-- 10.2.2 [[Construct]] -/
def constructClosure (c : Calls) (f : Value) (code : Nat) (scope : Value) (args : List Value) (newTarget : Value) : H Value := do
  let d ← fromWorld (·.definition code)
  if d.kind = .derived then
    let (r, env) ← runClosure c f d scope none args newTarget
    let r := r.getD .undef
    if r.isObj then return r
    if r != .undef then raise .type "Derived constructors may only return object or undefined"
    return ← getValue ⟨hostOf c, true⟩ (match env with
      | .record a => some a
      | _ => none) "this"
  let p ← getV c newTarget (key "prototype")
  let this ← allocate { kind := .ordinary, proto := if p.isObj then p else .obj Id.object false }
  initializeElements c this f
  let (r, _) ← runClosure c f d scope (some this) args newTarget
  let r := r.getD .undef
  return if r.isObj then r else this

/-- Calls that go at most so deep -/
def callsOf : Nat → Calls
  | 0 => ⟨fun _ _ _ _ => none, fun _ _ _ _ => none⟩
  | n + 1 => {
    call f this args := do
      match (← objectAt (idOf f)).kind with
      | .closure code scope => callClosure (callsOf n) f code scope this args
      | .native name _ => nativeOf (callsOf n) name this args none
      | .partly name given => nativeOf (callsOf n) name this (given ++ args) none
      | .bound target this given => (callsOf n).call target this (given ++ args)
      | _ => raise .type "What is called is not a function"
    construct f args newTarget := do
      match (← objectAt (idOf f)).kind with
      | .closure code scope => constructClosure (callsOf n) f code scope args newTarget
      | .native name _ => nativeOf (callsOf n) name .undef args (some newTarget)
      | .bound target _ given => (callsOf n).construct target (given ++ args) (if newTarget == f then target else newTarget)
      | _ => raise .type "What `new` is used on is not a constructor" }

def deepest : Nat := 400

structure Script where
  code : Array Def
  body : List Stmt
  strict : Bool
  deriving Inhabited

/-- The global environment: record 0 has `this`, and record 1 what scripts declare that is no property of the global object. -/
def start : State World :=
  { world := Realm.make, records := #[⟨.undef, [(.name "this", ⟨some (.obj Id.global false), true⟩)]⟩, ⟨.record 0, []⟩] }

/-- 16.1.6 ScriptEvaluation, with 16.1.7 GlobalDeclarationInstantiation -/
def Script.run (script : Script) : H Unit := do
  let names := (lexical script.body).map (·.1)
  let vars := varsOf script.body
  let declared ← fun s => some (.ok (((s.records[1]?).map (·.cells)).getD []), s)
  for x in names do
    if (cellOf declared (.name x)).isSome then raise .syntax "Identifier has already been declared"
    if let some p ← getOwn Id.global (key x) then if !p.configurable then raise .syntax "Identifier has already been declared"
  for x in vars do
    if (cellOf declared (.name x)).isSome then raise .syntax "Identifier has already been declared"
    if (← getOwn Id.global (key x)).isNone then
      if !(← ordinaryDefine Id.global (key x) (.all .undef true true false)) then raise .type "Cannot declare a global variable"
  fun s => some (.ok (), { s with records := s.records.modify 1 fun r => { r with cells := r.cells ++ lexicalCells script.body } })
  let _ ← evalList (⟨hostOf (callsOf deepest), script.strict⟩ : Ctx World) (.record 1) fuel script.body
  return ()

def withCode (s : State World) (code : Array Def) : State World := { s with world := { s.world with code := s.world.code.push code } }

namespace Read

/-- The numbers of the functions as they are in the whole program, where `first` is that of this script's first -/
partial def numbered (first : Nat) : Sx → Sx
  | .list [.word "function", .nat i] => .list [.word "function", .nat (first + i)]
  | .list xs => .list (xs.map (numbered first))
  | x => x

def definition : Sx → R Def
  | .list [.word "define", .word mode, .word kind, .word suspends, .text name, own, .list params, rest, uses, body] => do
    let strict := mode = "strict"
    let kind ← match kind with
      | "normal" => pure .normal
      | "arrow" => pure .arrow
      | "method" => pure .method
      | "class" => pure .base
      | "derived" => pure .derived
      | _ => .error "a function of another kind"
    let uses := uses matches .word "arguments"
    let suspends ← match suspends with
      | "plain" => pure none
      | "generator" => pure (some .generator)
      | "async" => pure (some .async)
      | "async-generator" => pure (some .asyncGenerator)
      | _ => .error "a function of another kind"
    let body ← stmts strict body
    let body := match suspends with
      | none | some .async => body
      | some k => .expr (other "begin" []) :: ofGenerator (k = .asyncGenerator) body
    let p ← withParams strict uses params rest body
    return ⟨⟨p.names, p.body, strict⟩, kind, name, own matches .word "own", p.rest, uses, p.length, p.simple, suspends⟩
  | _ => .error "a function of another kind"

mutual
/-- The names that something is assigned to, wherever they are bound -/
partial def writtenIn : Expr → List String
  | .update _ _ x => [x]
  | .opr _ args => args.flatMap writtenIn
  | .logic _ a b | .seq a b => writtenIn a ++ writtenIn b
  | .cond c a b => writtenIn c ++ writtenIn a ++ writtenIn b
  | .assign x e | .assignOp _ x e | .assignLogic _ x e => x :: writtenIn e
  | .steps ss _ => ss.flatMap fun
    | .eval e => writtenIn e
    | _ => []
  | .throw e | .init _ e => writtenIn e
  | .scope names e => (writtenIn e).filter fun x => !(names.map (·.1)).contains x
  | .caught e x handler => writtenIn e ++ (writtenIn handler).filter (· ≠ x)
  | _ => []
partial def writtenOf (body : List Stmt) : List String := body.flatMap fun
  | .expr e | .throw e | .ret (some e) | .let _ (some e) | .const _ e | .var _ (some e) => writtenIn e
  | .block body => writtenOf body
  | .ite c a b => writtenIn c ++ writtenOf a ++ writtenOf b
  | .while c body | .doWhile body c => writtenIn c ++ writtenOf body
  | .for init c u body => writtenOf init ++ (c.toList ++ u.toList).flatMap writtenIn ++ writtenOf body
  | .labeled _ s => writtenOf [s]
  | .tryCatch body _ handler => writtenOf body ++ writtenOf handler
  | .tryFinally body final => writtenOf body ++ writtenOf final
  | .switch e cases => writtenIn e ++ cases.flatMap fun (t, body) => t.toList.flatMap writtenIn ++ writtenOf body
  | _ => []
end

/-- A script whose functions are the `slot`th array of the world's code -/
def script (slot : Nat) (mode : String) (functions : List Sx) (body : Sx) : R Script := do
  let first := slot * perScript
  let code ← functions.mapM fun f => definition (numbered first f)
  let strict := mode = "strict"
  let body ← stmts strict (numbered first body)
  -- 9.1.1.1.5: an assignment to it does nothing where the code is not strict, which the definition has no binding for.
  let written := writtenOf body ++ code.flatMap fun d => writtenOf d.fn.body
  if code.any fun d => d.own && !d.fn.strict && written.contains d.name.shown then
    .error "an assignment to the name of a function expression that is not strict"
  return ⟨code.toArray, body, strict⟩

end Read
end Js

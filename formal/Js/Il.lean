/-
Compiled functions, as bronze's lowering leaves them (src/il/il.h), and the
machine that runs them, for any kind of value (Machine.lean).

An instruction here is one of the language's operations on values, or one on
the records that hold the variables functions share. What bronze keeps unboxed
is the same value here; that it is of the type its instruction asks for is
the IL verifier's to see to.
-/
import Js.Machine
namespace Js.Il

inductive Ins where
  | const (d : Nat) (v : Value)
  | move (d a : Nat)
  | op (d : Nat) (o : Op) (args : List Nat)
  | envCreate (d parent slots : Nat)
  | envGet (d env depth slot : Nat) (name : Option String)   -- with a name: it throws of one that has no value yet
  | envSet (env depth slot a : Nat)
  | envBlank (env depth slot : Nat)
  | envUp (d env depth : Nat)                                -- the record so many out
  | take (d : Nat)                                           -- what was thrown
  deriving DecidableEq, Repr, Inhabited

structure Target where
  block : Nat
  args : List Nat := []
  deriving DecidableEq, Repr, Inhabited

inductive Last where
  | jump (t : Target)
  | br (c : Cond Nat) (yes no : Target)
  | ret (a : Nat)
  | thr (a : Nat)
  | none                                                     -- a block that is not covered
  deriving Inhabited

structure Block where
  params : List Nat
  body : Array Ins
  last : Last
  handler : Option Nat
  deriving Inhabited

structure Func where
  this : Bool := false    -- whether its first parameter after the scope is what it is called on
  params : List Nat       -- the values that are its parameters
  values : Nat            -- how many values it has
  blocks : Array Block
  deriving Inhabited

/-- What is done with a record once it is reached -/
inductive Use (V : Type) where
  | get (d : Nat) (name : Option String)
  | set (v : V)
  | blank
  | here (d : Nat)
  deriving DecidableEq

inductive Ctl (V : Type) where
  | run (i : Nat)                                            -- the instruction of the block
  | value (v : V) (d i : Nat)                                -- the value `d` is `v`, and then instruction `i`
  | walk (env : V) (depth slot : Nat) (u : Use V) (i : Nat)
  | raise (k : ErrorKind) (message : String)
  | thrown (v : V)
  | stuck
  deriving DecidableEq

structure I (V : Type) where
  ctl : Ctl V
  block : Nat
  vals : Array V
  exc : V
  deriving DecidableEq

section
variable {V : Type} [Lit V] (f : Func)

def val (vals : Array V) (a : Nat) : V := vals[a]?.getD (lit .undef)

def setAll (vals : Array V) : List Nat → List V → Array V
  | p :: ps, v :: vs => setAll (vals.setIfInBounds p v) ps vs
  | _, _ => vals

def enter (s : I V) (t : Target) : I V :=
  let ps := match f.blocks[t.block]? with
    | some b => b.params
    | none => []
  { s with ctl := .run 0, block := t.block, vals := setAll s.vals ps (t.args.map (val s.vals)) }

def ins (s : I V) (i : Nat) : Ins → Req V (I V)
  | .const d v => .next { s with ctl := .value (lit v) d i }
  | .move d a => .next { s with ctl := .value (val s.vals a) d i }
  | .op d o args => .op o (args.map (val s.vals)) { s with ctl := .value (lit .undef) d i }
  | .envCreate d parent n =>
    .alloc (val s.vals parent) ((List.range n).map fun k => (.slot k, ⟨some (lit .undef), false⟩))
      { s with ctl := .value (lit .undef) d i }
  | .envGet d env depth slot name => .next { s with ctl := .walk (val s.vals env) depth slot (.get d name) i }
  | .envSet env depth slot a => .next { s with ctl := .walk (val s.vals env) depth slot (.set (val s.vals a)) i }
  | .envBlank env depth slot => .next { s with ctl := .walk (val s.vals env) depth slot .blank i }
  | .envUp d env depth => .next { s with ctl := .walk (val s.vals env) depth 0 (.here d) i }
  | .take d => .next { s with ctl := .value s.exc d i }

def last (s : I V) : Last → Req V (I V)
  | .jump t => .next (enter f s t)
  | .br c yes no => match c with
    | .truthy a => .test (.truthy (val s.vals a)) (enter f s yes) (enter f s no)
    | .nullish a => .test (.nullish (val s.vals a)) (enter f s yes) (enter f s no)
    | .same a b => .test (.same (val s.vals a) (val s.vals b)) (enter f s yes) (enter f s no)
  | .ret a => .ret (val s.vals a)
  | .thr a => .next { s with ctl := .thrown (val s.vals a) }
  | .none => .stuck

def step (s : I V) : Req V (I V) :=
  match s.ctl with
  | .run i => match f.blocks[s.block]? with
    | none => .stuck
    | some b => match b.body[i]? with
      | some x => ins s (i + 1) x
      | none => last f s b.last
  | .value v d i => .next { s with ctl := .run i, vals := s.vals.setIfInBounds d v }
  | .walk env (k + 1) slot u i => .parent env { s with ctl := .walk (lit .undef) k slot u i }
  | .walk env 0 slot u i => match u with
    | .get d name => .get env (.slot slot) { s with ctl := .value (lit .undef) d i } (match name with
      | some x => { s with ctl := .raise .reference (uninitializedMessage x) }
      | none => { s with ctl := .stuck })
    | .set v => .init env (.slot slot) v { s with ctl := .run i }
    | .blank => .blank env (.slot slot) { s with ctl := .run i }
    | .here d => .next { s with ctl := .value env d i }
  | .raise k message => .op (.raise k message) [] { s with ctl := .stuck }
  | .thrown v => match f.blocks[s.block]? with
    | some b => match b.handler with
      | some h => .next { s with ctl := .run 0, block := h, exc := v }
      | none => .thr v
    | none => .stuck
  | .stuck => .stuck

def machine : Machine V (I V) where
  step := step f
  deliver s v := match s.ctl with
    | .value _ d i => { s with ctl := .value v d i }
    | .walk _ k slot u i => { s with ctl := .walk v k slot u i }
    | _ => s
  raise s v := { s with ctl := .thrown v }

/-- A call, about to begin; an argument that is not given is `undefined` -/
def start (args : List V) : I V where
  ctl := .run 0
  block := 0
  vals := setAll (Array.replicate f.values (lit .undef)) f.params ((List.range f.params.length).map fun i => args.getD i (lit .undef))
  exc := lit .undef

/-- What a call of the function gives its parameters: first the scope it was made in, two values, the record around it and the module's -/
def passed {V : Type} (il : Func) (scope : List V) (this : V) (args : List V) : List V := scope ++ if il.this then this :: args else args

end
end Js.Il

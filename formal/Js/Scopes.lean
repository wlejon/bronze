/-
What is said of the scopes around each function of a program (`Around`), from
what bronze's own checker wrote of it. Nothing here needs to be right: a
function that is made in other scopes than are said of it is not accepted where
it is made.
-/
import Js.Read
import Js.Accept
namespace Js.Read

/-! ## Names -/

mutual
/-- The names an expression looks up, wherever they are bound -/
partial def namesOf : Expr → List String
  | .lit _ | .func _ => []
  | .ident x | .typeofName x | .update _ _ x => [x]
  | .opr _ args => args.flatMap namesOf
  | .logic _ a b | .seq a b => namesOf a ++ namesOf b
  | .cond c a b => namesOf c ++ namesOf a ++ namesOf b
  | .assign x e | .assignOp _ x e | .assignLogic _ x e | .init x e => x :: namesOf e
  | .steps ss _ => ss.flatMap fun
    | .eval e => namesOf e
    | _ => []
  | .throw e => namesOf e
  | .scope names e => (namesOf e).filter fun x => !(names.map (·.1)).contains x
  | .caught e x handler => namesOf e ++ (namesOf handler).filter (· ≠ x)

/-- The names looked up from outside the statements of a list, which `own` are bound around -/
partial def freeOf (own : List String) (body : List Stmt) : List String :=
  let own := (lexical body).map (·.1) ++ own
  body.flatMap (freeIn own)
partial def freeIn (own : List String) : Stmt → List String
  | .expr e | .throw e | .ret (some e) => out (namesOf e)
  | .let _ (some e) | .const _ e => out (namesOf e)
  | .var x (some e) => out (x :: namesOf e)
  | .block body => freeOf own body
  | .ite c a b => out (namesOf c) ++ freeOf own a ++ freeOf own b
  | .while c body | .doWhile body c => out (namesOf c) ++ freeOf own body
  | .for init c u body =>
    let own := (lexical init).map (·.1) ++ own
    init.flatMap (freeIn own) ++ (c.toList ++ u.toList).flatMap (fun e => (namesOf e).filter (!own.contains ·)) ++ freeOf own body
  | .labeled _ s => freeIn own s
  | .tryCatch body x handler => freeOf own body ++ freeOf (x.toList ++ own) handler
  | .tryFinally body final => freeOf own body ++ freeOf own final
  | .switch e cases =>
    let own' := (lexical (cases.flatMap (·.2))).map (·.1) ++ own
    out (namesOf e) ++ cases.flatMap fun (t, body) =>
      (t.toList.flatMap namesOf).filter (!own'.contains ·) ++ body.flatMap (freeIn own')
  | _ => []
where
  out (xs : List String) : List String := xs.filter (!own.contains ·)
end

/-- The names a function has from around it -/
def freeNames (f : Fn) : List String := (freeOf ("this" :: f.params ++ varsOf f.body) f.body).eraseDups

/-- The names it has a `const` of -/
partial def constantsOf (body : List Stmt) : List String := body.flatMap fun
  | .const x _ | .declare x true => [x]
  | .block body | .while _ body | .doWhile body _ => constantsOf body
  | .ite _ a b | .tryCatch a _ b | .tryFinally a b => constantsOf a ++ constantsOf b
  | .for init _ _ body => constantsOf init ++ constantsOf body
  | .labeled _ s => constantsOf [s]
  | .switch _ cases => constantsOf (cases.flatMap (·.2))
  | _ => []

/-- The expressions in statements -/
partial def expressionsOf (body : List Stmt) : List Expr := body.flatMap fun
  | .expr e | .throw e | .ret (some e) | .let _ (some e) | .const _ e | .var _ (some e) => [e]
  | .block body => expressionsOf body
  | .while c body | .doWhile body c => c :: expressionsOf body
  | .ite c a b => c :: expressionsOf a ++ expressionsOf b
  | .tryCatch a _ b | .tryFinally a b => expressionsOf a ++ expressionsOf b
  | .for init c u body => c.toList ++ u.toList ++ expressionsOf init ++ expressionsOf body
  | .labeled _ s => expressionsOf [s]
  | .switch e cases => e :: cases.flatMap fun (t, body) => t.toList ++ expressionsOf body
  | _ => []

/-- The functions an expression makes, each with the constants that scopes of the expression itself bind around it: a class has such -/
partial def madeIn (own : List String) : Expr → List (Nat × List String)
  | .func g => [(g, own)]
  | .opr _ args => args.flatMap (madeIn own)
  | .logic _ a b | .seq a b | .caught a _ b => madeIn own a ++ madeIn own b
  | .cond c a b => madeIn own c ++ madeIn own a ++ madeIn own b
  | .assign _ e | .assignOp _ _ e | .assignLogic _ _ e | .init _ e | .throw e => madeIn own e
  | .steps ss _ => ss.flatMap fun
    | .eval e => madeIn own e
    | _ => []
  | .scope names e => madeIn ((names.filter (·.2)).map (·.1) ++ own) e
  | _ => []

/-! ## The scopes -/

/-- Where compiled code itself looks a name up, and whether it takes for granted that this has a value by then -/
def Code.placeOf (c : Code) (x : String) : Option (Where × Bool) := c.all.findSome? fun r => do
  if !(← r.key).shown = x then none
  if r.op = "call.direct" || r.op = "func.ref" then return (.function r.slot, true)
  if !["env.get", "env.get.tdz", "env.set"].contains r.op then none
  let (e, up) := c.outward 64 (← r.args.head?) r.depth
  if c.scope && e = 0 then return (.closure up r.slot, r.op = "env.get")
  let q ← c.all.find? fun q => q.result = some e
  if q.op = "module.env.get" then return (.module up r.slot, r.op = "env.get")
  none

/-- Whether a scope of the program may bind it: what it names, and what `Source.lean` and bronze name for themselves, which is no name of the
language's and so none of the global object's -/
def Program.binds (p : Program) (x : String) : Bool := p.bound.contains x || x.startsWith "%"

/-- With what bronze's own checker left out, where it stopped before the end of a function: a name that no scope of the program binds is of
the global object, and where the others are is in the compiled code. -/
def Program.completed (p : Program) : Program :=
  { p with ones := p.ones.map fun _ o => match o.code, o.fn with
      | .ok c, .ok f =>
        let whole (h : Hint) : Hint :=
          if !h.places.isEmpty || h.elsewhere || h.number.isSome then h
          else if !p.binds h.name then { h with elsewhere := true }
          else match c.placeOf h.name with
            | some (at_, sure) => { h with places := [at_], initialized := h.initialized || sure }
            | none => h
        let more := (freeNames f).filterMap fun x =>
          if !p.binds x || o.hints.any (·.name = x) then none else
          (c.placeOf x).map fun (at_, sure) => (⟨x, sure, false, false, none, [at_], false⟩ : Hint)
        { o with hints := o.hints.map whole ++ more }
      | _, _ => { o with hints := o.hints.map fun h => if h.places.isEmpty && h.number.isNone && !p.binds h.name then { h with elsewhere := true } else h } }

def One.has (o : One) (x : String) : Bool := o.hints.any fun h => h.name = x && (!h.elsewhere || !h.places.isEmpty)

/-- The function that has the scope a name is bound in, for one that has it from around it -/
def Program.owner (p : Program) (i : Nat) (x : String) : Option Nat :=
  (p.makers i).find? fun m => !(p.ones[m]?).any (·.has x)

/-- The function that has the scope a name is bound in, and whether that is a scope of one of its expressions -/
abbrev Shared := Std.HashMap (Option Nat × String × Bool) Flags

/-- The names that expressions bind around each function -/
def Program.bindings (p : Program) : Std.HashMap Nat (List String) := p.ones.fold (init := {}) fun s _ o => match o.fn with
  | .ok f => ((expressionsOf f.body).flatMap (madeIn [])).foldl (init := s) fun s (g, names) => if names.isEmpty then s else s.insert g names
  | .error _ => s

def Program.binder (p : Program) (inside : Std.HashMap Nat (List String)) (i : Nat) (x : String) : Option Nat × String × Bool :=
  let by_ := p.owner i x
  let child := (i :: p.makers i).find? fun g => ((p.ones[g]?).bind (·.maker)) = by_
  (by_, x, by_.isSome && (child.bind (inside[·]?)).any (·.contains x))

/-- What all that reach a binding take for granted of it, together -/
def Program.flags (p : Program) (inside : Std.HashMap Nat (List String)) : Shared :=
  let constants : Std.HashMap Nat (List String) := p.ones.fold (init := {}) fun s i o => match o.fn with
    | .ok f => s.insert i (constantsOf f.body)
    | .error _ => s
  p.ones.fold (init := {}) fun s i o => o.hints.foldl (init := s) fun s h =>
    if !o.has h.name then s else
    let binder := p.binder inside i h.name
    let constant := binder.2.2 || match binder.1.bind (constants[·]?) with
      | some all => all.contains h.name
      | none => h.constant || h.number.isSome
    let old := s.getD binder ⟨false, false, false, none⟩
    s.insert binder ⟨old.init || h.initialized, old.fixed || h.fixed, old.constant || constant, old.number.or h.number⟩

partial def Program.absent (p : Program) (i : Nat) : List String := match p.ones[i]? with
  | none => []
  | some o =>
    -- One of its own names that it is not known where they are is not said to be in none.
    let mine := List.filter (!·.startsWith "%") <| match o.fn with
      | .ok f => freeNames f
      | .error _ => (o.hints.filter fun h => !o.has h.name).map (·.name)
    let inner := p.ones.fold (init := []) fun s k q => if q.maker = some i then p.absent k ++ s else s
    ((mine ++ inner).filter fun x => !o.has x).eraseDups

def Program.around (p : Program) (inside : Std.HashMap Nat (List String)) (flags : Shared) (i : Nat) (o : One) : Around :=
  if o.top then (if o.maker.isSome then ⟨true, [], p.absent i, none, none⟩ else ⟨false, [], [], none, none⟩) else
  let level := p.level i
  let outers := (o.hints.filter fun h => o.has h.name).map fun h =>
    let own := h.places.findSome? fun
      | .closure up slot => some (⟨false, up, slot⟩ : Js.Place)
      | .module up slot => some ⟨true, level + up, slot⟩
      | .function _ => none
    let place := own.or <| h.places.findSome? fun
      | .function g => match p.askedAt g, p.keeps i g with
        | some slot, _ => some ⟨true, level, slot⟩
        | none, .ok (up, slot) => some ⟨true, up, slot⟩
        | none, .error _ => none
      | _ => none
    (⟨h.name, place, flags.getD (p.binder inside i h.name) ⟨false, false, false, none⟩⟩ : Outer)
  let reach (ofModule : Bool) (least : Option Nat) : Option Nat := outers.foldl (init := least) fun d q => match q.place with
    | some at_ => if at_.ofModule = ofModule then some (max (d.getD 0) at_.up) else d
    | none => d
  let scope := match o.code with
    | .ok c => c.scope
    | .error _ => false
  ⟨true, outers, p.absent i, reach false (if scope then some 0 else none), reach true (some level)⟩

/-- What is said of each function -/
def Program.arounds (p : Program) : Std.HashMap Nat Around :=
  let inside := p.bindings
  let flags := p.flags inside
  p.ones.map fun i o => p.around inside flags i o

/-- A name that a scope of the program binds, and that nothing is known of for the function -/
def Program.unknown (p : Program) (i : Nat) (f : Fn) : Bool := (freeNames f).any fun x => p.bound.contains x && !(p.ones[i]?).any (·.has x)

end Js.Read

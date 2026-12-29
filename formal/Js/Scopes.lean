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

/-! ## The scopes -/

def One.has (o : One) (x : String) : Bool := o.hints.any fun h => h.name = x && (!h.elsewhere || !h.places.isEmpty)

/-- The function that has the scope a name is bound in, for one that has it from around it -/
def Program.owner (p : Program) (i : Nat) (x : String) : Option Nat :=
  (p.makers i).find? fun m => !(p.ones[m]?).any (·.has x)

abbrev Shared := Std.HashMap (Option Nat × String) Flags

/-- What all that reach a binding take for granted of it, together -/
def Program.flags (p : Program) : Shared :=
  let constants : Std.HashMap Nat (List String) := p.ones.fold (init := {}) fun s i o => match o.fn with
    | .ok f => s.insert i (constantsOf f.body)
    | .error _ => s
  p.ones.fold (init := {}) fun s i o => o.hints.foldl (init := s) fun s h =>
    if !o.has h.name then s else
    let by_ := p.owner i h.name
    let constant := match by_.bind (constants[·]?) with
      | some all => all.contains h.name
      | none => h.constant || h.number.isSome
    let old := s.getD (by_, h.name) ⟨false, false, false, none⟩
    s.insert (by_, h.name) ⟨old.init || h.initialized, old.fixed || h.fixed, old.constant || constant, old.number.or h.number⟩

partial def Program.absent (p : Program) (i : Nat) : List String := match p.ones[i]? with
  | none => []
  | some o =>
    let mine := match o.fn with
      | .ok f => freeNames f
      | .error _ => (o.hints.filter fun h => !o.has h.name).map (·.name)
    let inner := p.ones.fold (init := []) fun s k q => if q.maker = some i then p.absent k ++ s else s
    ((mine ++ inner).filter fun x => !o.has x).eraseDups

def Program.around (p : Program) (flags : Shared) (i : Nat) (o : One) : Around :=
  if o.top then ⟨false, [], [], none, none⟩ else
  let level := p.level i
  let outers := (o.hints.filter fun h => o.has h.name).map fun h =>
    let own := h.places.findSome? fun
      | .closure up slot => some (⟨false, up, slot⟩ : Js.Place)
      | .module up slot => some ⟨true, level + up, slot⟩
      | .function _ => none
    let place := own.or <| h.places.findSome? fun
      | .function g => match p.keeps i g with
        | .ok (up, slot) => some ⟨true, up, slot⟩
        | .error _ => none
      | _ => none
    (⟨h.name, place, flags.getD (p.owner i h.name, h.name) ⟨false, false, false, none⟩⟩ : Outer)
  let reach (ofModule : Bool) (least : Option Nat) : Option Nat := outers.foldl (init := least) fun d q => match q.place with
    | some at_ => if at_.ofModule = ofModule then some (max (d.getD 0) at_.up) else d
    | none => d
  let scope := match o.code with
    | .ok c => c.scope
    | .error _ => false
  ⟨true, outers, p.absent i, reach false (if scope then some 0 else none), reach true (some level)⟩

/-- What is said of each function -/
def Program.arounds (p : Program) : Std.HashMap Nat Around :=
  let flags := p.flags
  p.ones.map fun i o => p.around flags i o

/-- A name that a scope of the program binds, and that nothing is known of for the function -/
def Program.unknown (p : Program) (i : Nat) (f : Fn) : Bool := (freeNames f).any fun x => p.bound.contains x && !(p.ones[i]?).any (·.has x)

end Js.Read

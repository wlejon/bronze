/-
What `erases` (Erase.lean) goes by, found from the two readings of a program's
functions. Nothing here is trusted: what is wrong is not accepted.
-/
import Js.Erase
import Js.Read
namespace Js.Erase
open Il

/-- The functions that are made: which, in which register's record or how far out from it, and whether they are kept -/
def madeIn (f : Func) : List (Nat × Nat × Nat × Option Nat) := f.blocks.toList.flatMap fun b => go b.body.toList
where
  go : List Ins → List (Nat × Nat × Nat × Option Nat)
    | .envUp h e u :: .op d (.host (.closure g)) [h', o] :: rest =>
      if h = h' then (g, e, u, slot d o rest) :: go rest else (g, h', 0, slot d o rest) :: go rest
    | .op d (.host (.closure g)) (e :: o :: _) :: rest => (g, e, 0, slot d o rest) :: go rest
    | _ :: rest => go rest
    | [] => []
  slot (d o : Nat) : List Ins → Option Nat
    | .envSet o' 0 k d' :: _ => if o = o' && d = d' then some k else none
    | _ => none

/-- The calls by names, with the scope each gives -/
def callsIn (f : Func) : List (Nat × Option (Nat × Nat)) := f.blocks.toList.flatMap fun b =>
  b.body.toList.zipIdx.filterMap fun (x, i) => match x with
    | .op _ (.host (.direct g)) (e :: _) =>
      some (g, (((b.body.toList.take i).reverse.take 2).findSome? fun
        | .envUp c e' u => if c = e then some (some (e', u)) else none
        | .const c .undef => if c = e then some none else none
        | _ => none).getD (some (e, 0)))
    | _ => none

/-- Which records are how far out from which -/
def upsOf (l : Layout) (f : Func) : List (Nat × Nat × Nat) :=
  let made := f.blocks.toList.flatMap fun b => b.body.toList.filterMap fun
    | .envCreate d p _ => if l.own = some d then none else some (d, p)
    | _ => none
  (made.foldl (init := (#[] : Array (Nat × Nat × Nat))) fun ups (d, p) =>
    let more := (if l.stable p then [(d, p, 1)] else []) ++ (ups.toList.filter (·.1 = p)).map fun (_, b, n) => (d, b, n + 1)
    more.foldl (fun ups u => if ups.contains u then ups else ups.push u) ups).toList

/-- The registers that have a record as each block begins -/
def knownOf (l : Layout) (f : Func) : List (List Nat) :=
  let every := (l.ups.map (·.1)).eraseDups
  let made (b : Block) : List Nat := b.body.toList.filterMap fun
    | .envCreate d _ _ => if l.own = some d then none else some d
    | _ => none
  let pass (ks : Array (List Nat)) : Array (List Nat) := f.blocks.toList.zipIdx.foldl (init := ks) fun ks (b, k) =>
    let before := ks[k]?.getD []
    let after := made b ++ before
    let into (ks : Array (List Nat)) (t : Nat) (has : List Nat) := ks.modify t (·.filter has.contains)
    let ks := match b.handler with
      | some h => into ks h before
      | none => ks
    match b.last with
    | .jump t => into ks t.block after
    | .br _ y n => into (into ks y.block after) n.block after
    | _ => ks
  let rec go : Nat → Array (List Nat) → Array (List Nat)
    | 0, _ => Array.replicate f.blocks.size []
    | n + 1, ks => let next := pass ks; if next == ks then ks else go n next
  (go (f.blocks.size * (every.length + 1) + 1) ((Array.replicate f.blocks.size every).setIfInBounds 0 [])).toList

variable (p : Read.Program) (fs : Std.HashMap Nat (Func × Func))

def layoutOf (i : Nat) : Option Layout := do
  let o ← p.ones[i]?
  let .ok c := o.code | none
  let (f, _) ← fs[i]?
  let n := c.values
  let kept := p.kept.getD i []
  let module := if o.top then c.all.findSome? fun r => if r.op = "module.env.set" then r.args.head? else none else none
  let homes := kept.map fun g => match (madeIn f).find? (·.1 = g) with
    | some (_, e, u, _) => (⟨g, e, u⟩ : Home)
    | none => ⟨g, 0, 0⟩
  let l : Layout := { top := o.top, hasScope := c.scope, values := f.values, env := if c.scope then 0 else n, given := module.getD (n + 1), own := if kept.isEmpty then none else some (n + 2),
                      held := n + 5, called := n + 6, level := p.level i, homes, ups := [], needs := [], known := [] }
  -- A function without a scope of its own is at home anywhere.
  let l := { l with homes := homes.map fun (h : Home) => match (p.ones[h.fn]?).map (fun (o : Read.One) => o.code) with
    | some (.ok c) => if c.scope then h else { h with base := l.env, up := 0 }
    | _ => h }
  let l := { l with ups := upsOf l f }
  return { l with known := knownOf l f }

/-- What a function needs, from what it calls and from what those that it makes need -/
def needsOf (l : Layout) (i : Nat) (all : Std.HashMap Nat Layout) : List Need :=
  let ((f, r) : Func × Func) := fs.getD i default
  -- How far out from the register the function's own scope is
  let far (e : Nat) : Nat := if e = l.env then 0 else ((l.ups.find? fun (r, b, _) => r = e && b = l.env).map (·.2.2)).getD 0
  let hasScope (g : Nat) : Bool := (all[g]?).any (·.hasScope)
  let called := (callsIn r).filterMap fun (g, scope) =>
    if ((p.ones[g]?).bind (·.maker)) = some i then none else do
      let .ok (out, slot) := p.keeps i g | none
      let h ← ((all[(← (p.ones[g]?).bind (·.maker))]?).bind (·.homes[slot]?))
      let up := match scope with
        | some (e, u) => if hasScope g then u - far e - h.up else 0
        | none => 0
      return (⟨g, out, slot, up, h.up⟩ : Need)
  let inner := (madeIn f).flatMap fun (g, e, u, _) => match all[g]? with
    | none => []
    | some k => k.needs.filterMap fun q =>
      let up := if hasScope q.fn then q.up + u - far e else 0
      match l.own, q.out with
      | some _, 0 => none
      | some _, o + 1 => some { q with out := o, up }
      | none, _ => some { q with up }
  (called ++ inner).eraseDups

/-- Of a program, by the readings of its functions -/
def layouts : Std.HashMap Nat Layout :=
  let first : Std.HashMap Nat Layout := p.ones.fold (init := {}) fun all i _ => match layoutOf p fs i with
    | some l => all.insert i l
    | none => all
  -- Those that are made further in first
  let order := (p.ones.toList.map (·.1)).mergeSort fun a b => (p.makers a).length > (p.makers b).length || ((p.makers a).length = (p.makers b).length && a ≤ b)
  order.foldl (init := first) fun all i => match all[i]? with
    | some l => all.insert i { l with needs := needsOf p fs l i all }
    | none => all

/-- Where `erases` stops, for one that it does not accept -/
def stopsAt (lay : Nat → Option Layout) (l : Layout) (a b : Func) : String :=
  let blocks := (List.range a.blocks.size).filterMap fun k => match a.blocks[k]?, b.blocks[k]? with
    | some x, some y =>
      if block lay l k x y then none else
      let (xs, ys) := (x.body.toList, y.body.toList)
      let on (i j : Nat) := body lay l (xs.length + ys.length + 1) (k ≠ 0 || l.own.isNone) ((l.known[k]?).getD []) (xs.take i) (ys.take j)
      let far := (List.range (xs.length + 1)).flatMap fun i => (List.range (ys.length + 1)).filterMap fun j => if (on i j).isSome then some (i, j) else none
      let (i, j) := far.getLastD (0, 0)
      some (if i = xs.length && j = ys.length then
        s!"block {k} after its instructions: {repr (on i j)}, {repr l.known}, params {x.params}, handler {repr x.handler}" else
        s!"block {k}: {(repr ((xs.drop i).take 4)).pretty 10000} and {(repr ((ys.drop j).take 4)).pretty 10000}")
    | _, _ => some "blocks"
  blocks.headD "the function's parameters"

end Js.Erase

/-
Finds the table of paired states that `accept` (Accept.lean) is given. Nothing
here is proved and nothing here is trusted: a table that is wrong is not
accepted.

Both sides are run from a pair of states until they are at a loop, or where
paths of the compiled function come together. The pair there is looked for in
the table. One that is no case of what the table has for that place makes it
more general: what differs becomes a symbol, the same one where it differs in
the same way, and that pair is run from again.
-/
import Js.Accept
import Std.Data.HashMap
namespace Js.Search

def keep {σ : Type} {m : Type → Type} [MonadStateOf σ m] (s : σ) : m Unit := MonadStateOf.set s

/-! ## The terms in a state -/

section
variable {m : Type → Type} [Monad m] {V V' : Type} (g : V → m V')

def cellsM (cells : List (Key × Cell V)) : m (List (Key × Cell V')) :=
  cells.mapM fun (k, c) => return (k, ⟨← c.value.mapM g, c.constant⟩)

def compM : CompV V → m (CompV V')
  | .ret v => return .ret (← g v)
  | .normal => return .normal
  | .brk l => return .brk l
  | .cont l => return .cont l

def frameM : Frame V → m (Frame V')
  | .args op done rest => return .args op (← done.mapM g) rest
  | .put r x v => return .put (← r.mapM g) x (← v.mapM g)
  | .putDone v => return .putDone (← g v)
  | .opRight op r x e => return .opRight op (← r.mapM g) x e
  | .opDo op r x old => return .opDo op (← r.mapM g) x (← g old)
  | .logicPut k r x e => return .logicPut k (← r.mapM g) x e
  | .updNumeric u p r x => return .updNumeric u p (← r.mapM g) x
  | .updStep u p r x => return .updStep u p (← r.mapM g) x
  | .updPut p r x old => return .updPut p (← r.mapM g) x (← g old)
  | .steps vs rest i => return .steps (← vs.mapM g) rest i
  | .initAt x v => return .initAt x (← g v)
  | .caught env x h => return .caught (← g env) x h
  | .caseTest v h a => return .caseTest (← g v) h a
  | .enterSwitch v cs => return .enterSwitch (← g v) cs
  | .leave env => return .leave (← g env)
  | .tryCatch env x h => return .tryCatch (← g env) x h
  | .tryFinally env f => return .tryFinally (← g env) f
  | .finallyComp c => return .finallyComp (← compM g c)
  | .finallyThrow v => return .finallyThrow (← g v)
  | .logic k b => return .logic k b
  | .cond a b => return .cond a b
  | .seq b => return .seq b
  | .ref u x => return .ref u x
  | .initName x => return .initName x
  | .enterExpr e => return .enterExpr e
  | .exprDone => return .exprDone
  | .decl x => return .decl x
  | .ite a b => return .ite a b
  | .ret => return .ret
  | .throw => return .throw
  | .whileTest l e b => return .whileTest l e b
  | .doTest l e b => return .doTest l e b
  | .forTest l t e u b => return .forTest l t e u b
  | .forUpdate l t e u b => return .forUpdate l t e u b
  | .switchValue cs => return .switchValue cs
  | .enterCall b => return .enterCall b
  | .enterBlock b => return .enterBlock b
  | .enterCatch h => return .enterCatch h
  | .enterFor l i e u b => return .enterFor l i e u b
  | .enterPass l t e u b => return .enterPass l t e u b
  | .enterNext l t e u b => return .enterNext l t e u b
  | .list r => return .list r
  | .breakable => return .breakable
  | .labeled l => return .labeled l
  | .whileBody l e b => return .whileBody l e b
  | .doBody l e b => return .doBody l e b
  | .forInit l t e u b => return .forInit l t e u b
  | .forBody l t e u b => return .forBody l t e u b

def ctlM : Ctl V → m (Ctl V')
  | .val v => return .val (← g v)
  | .steps vs rest i => return .steps (← vs.mapM g) rest i
  | .thr v => return .thr (← g v)
  | .comp c => return .comp (← compM g c)
  | .cases v r a => return .cases (← g v) r a
  | .begin b cells => return .begin b (← cellsM g cells)
  | .expr e => return .expr e
  | .args o as_ => return .args o as_
  | .raise k t => return .raise k t
  | .unbound u x => return .unbound u x
  | .stmt l s => return .stmt l s
  | .block b => return .block b
  | .list b => return .list b
  | .while l e b => return .while l e b
  | .doWhile l e b => return .doWhile l e b
  | .for l t e u b => return .for l t e u b

def jM (s : J V) : m (J V') := return ⟨← ctlM g s.ctl, ← g s.env, ← s.stack.mapM (frameM g)⟩

def iM (g : T → m T) (s : Il.I T) : m (Il.I T) := do
  let ctl ← match s.ctl with
    | .value v d i => pure (.value (← g v) d i)
    | .walk e k n (.set v) i => pure (.walk (← g e) k n (.set (← g v)) i)
    | .walk e k n u i => pure (.walk (← g e) k n u i)
    | .thrown v => pure (.thrown (← g v))
    | c => pure c
  return ⟨ctl, s.block, ← s.vals.mapM g, ← g s.exc⟩

end

/-- The terms, in the order they are gone through -/
def termsOf {S : Type} (go : (T → StateM (Array T) T) → S → StateM (Array T) S) (s : S) : Array T :=
  (go (fun t => do modify (·.push t); return t) s #[]).2

def refill {S : Type} (go : (T → StateM (List T) T) → S → StateM (List T) S) (s : S) (ts : Array T) : S :=
  (go (fun t => do match ← get with
    | [] => return t
    | u :: rest => keep rest; return u) s ts.toList).1

def jTerms (s : J T) : Array T := termsOf (fun g => jM g) s
def iTerms (s : Il.I T) : Array T := termsOf (fun g => iM g) s

/-! ## Only what is of use -/

def symbols : T → List Nat → List Nat
  | .sym n, out => n :: out
  | .val _, out => out
  | .app1 _ a, out => symbols a out
  | .app2 _ a b, out => symbols a (symbols b out)

def rename (as_ : Std.HashMap Nat Nat) : T → T
  | .sym n => .sym (as_.getD n 0)
  | .val v => .val v
  | .app1 o a => .app1 o (rename as_ a)
  | .app2 o a b => .app2 o (rename as_ a) (rename as_ b)

def condTerms : Cond T → List T
  | .truthy a | .nullish a => [a]
  | .same a b => [a, b]

def recTerms (r : SRec) : List T := r.parent.toList ++ r.cells.filterMap (·.2.value) ++ r.finds.filterMap fun p => p.2.map .sym

def _root_.Js.Entry.ids (e : Entry) : List Nat := e.left.1 :: (e.right.map (·.1)).toList

/-- What value a shared binding has now -/
def now (c : Conf) (e : Entry) : Entry := { e with was := if e.outer then (valueOf c.a.store e.left).bind (·.value) else none }

/-- The pair without the symbols, records, facts and shared bindings that nothing in its states leads to -/
partial def tidy (c : Conf) : Conf :=
  let entries := c.shared ++ c.unsure
  let rec reach (todo : List Nat) (seen : Std.HashMap Nat Nat) (order : Array Nat) : Std.HashMap Nat Nat × Array Nat :=
    match todo with
    | [] => (seen, order)
    | n :: rest =>
      if seen.contains n then reach rest seen order else
      let more := (c.a.store ++ c.b.store).filter (·.id == n) |>.flatMap recTerms
      let others := (entries.filter fun e => e.ids.contains n).flatMap Entry.ids
      reach (more.foldr symbols (others ++ rest)) (seen.insert n order.size) (order.push n)
  let start := (jTerms c.a.state ++ iTerms c.b.state).foldr symbols []
  let (as_, order) := reach start {} #[]
  let f := rename as_
  let id (n : Nat) := as_.getD n 0
  let store (s : List SRec) := (s.filter (as_.contains ·.id)).map fun r =>
    { r with id := id r.id, parent := r.parent.map f, cells := mapCells f r.cells, finds := r.finds.map fun p => (p.1, p.2.map id) }
  let shared (es : List Entry) := (es.filter fun e => e.ids.all as_.contains).map fun e =>
    let e := now c e
    { e with left := (id e.left.1, e.left.2), right := e.right.map fun q => (id q.1, q.2), was := e.was.map f }
  { K := order.map fun n => c.K[n]?.getD anyTag
    facts := (c.facts.filter fun q => (condTerms q.1).all fun t => (symbols t []).all as_.contains).map (fun q => (q.1.map f, q.2)) |>.eraseDups
    a := ⟨c.a.state.map f, store c.a.store⟩
    b := ⟨c.b.state.map f, store c.b.store⟩
    shared := shared c.shared
    unsure := shared c.unsure
    pending := c.pending.map fun p => ⟨p.code, f p.v, f p.e, f p.m⟩ }

/-! ## A pair as a case of another -/

/-- What two records have in the same places -/
def together (r q : SRec) : List (T × T) :=
  (r.parent.toList.zip q.parent.toList) ++
  (r.cells.filterMap fun (k, x) => do return (← x.value, ← (← cellOf q.cells k).value)) ++
  r.finds.filterMap fun (k, i) => do return (.sym (← i), .sym (← (← findsOf q.finds k)))

/-- Whether two shared bindings may be the same, of `e` and of `c` -/
def like (x y : Entry) : Bool := x.left.2 = y.left.2 && x.flags = y.flags && x.outer = y.outer && x.right.map (·.2) = y.right.map (·.2)

/-- What the symbols of `e` are in `c`, by going through both at once -/
partial def matching (e c : Conf) : Array T :=
  let θ := (jTerms e.a.state).zip (jTerms c.a.state) |>.foldl (fun θ (t, u) => go t u θ) (Array.replicate e.K.size none)
  let θ := (iTerms e.b.state).zip (iTerms c.b.state) |>.foldl (fun θ (t, u) => go t u θ) θ
  (entries θ (e.shared.length + e.unsure.length)).map (·.getD (.val .undef))
where
  go : T → T → Array (Option T) → Array (Option T)
    | .sym i, u, θ => match θ[i]? with
      | some none =>
        let θ := both i u e.a.store c.a.store (θ.set! i (some u))
        both i u e.b.store c.b.store θ
      | _ => θ
    | .app1 _ a, .app1 _ a', θ => go a a' θ
    | .app2 _ a b, .app2 _ a' b', θ => go b b' (go a a' θ)
    | _, _, θ => θ
  both (i : Nat) (u : T) (es cs : List SRec) (θ : Array (Option T)) : Array (Option T) :=
    match es.find? (·.id == i), look cs u with
    | some r, some q => (together r q).foldl (fun θ (t, u) => go t u θ) θ
    | _, _ => θ
  /-- One record of a shared binding tells the other. -/
  entries (θ : Array (Option T)) : Nat → Array (Option T)
    | 0 => θ
    | n + 1 =>
      let found := (e.shared ++ e.unsure).findSome? fun x => match x.right with
        | none => none
        | some p =>
          let l := (θ[x.left.1]?).join
          let r := (θ[p.1]?).join
          if l.isSome = r.isSome then none else
          ((c.shared ++ c.unsure).find? fun y => like x y && (l = some (.sym y.left.1) || r = y.right.map (.sym ·.1))).map fun y =>
            if l.isNone then (x.left.1, y.left.1) else (p.1, (y.right.map (·.1)).getD 0)
      match found with
      | some (i, j) => entries (go (.sym i) (.sym j) θ) n
      | none => θ

/-- What is shared in the first of two pairs and in the second is not yet, though both sides know it there and agree: a function that reaches it
was made on the way to the one and not on that to the other. -/
def toShare (e c : Conf) (θ : Array T) : List Entry :=
  if !c.pending.isEmpty || !c.synced then [] else
  let at_ (p : Nat × Key) : Option (Nat × Key) := match θ[p.1]? with
    | some (.sym i) => some (i, p.2)
    | _ => none
  e.shared.filterMap fun x => do
    if x.outer then none else
    let left ← at_ x.left
    let right ← match x.right with
      | none => some none
      | some p => (at_ p).map some
    if (c.shared ++ c.unsure).any fun y => y.left = left || (right.isSome && y.right = right) then none else
    let y : Entry := ⟨left, right, x.flags, false, none⟩
    if c.agrees y then some y else none

/-- The second of two pairs with all of that shared -/
def shareAs (e c : Conf) : Conf := match toShare e c (matching e c) with
  | [] => c
  | more => (c.published (fun _ => none) more).getD c

/-! ## A pair that two are cases of -/

structure Join where
  seen : Std.HashMap (T × T) Nat := {}
  pairs : Array (T × T) := #[]
  K : T.Kinds := #[]

def union (a b : Tags) : Tags := a ++ b.filter (!a.contains ·)

partial def join (e c : T.Kinds) (t u : T) : StateM Join T := do
  match t, u with
  | .val v, .val w => if v = w then return .val v
  | .app1 o a, .app1 o' a' => if o = o' then return .app1 o (← join e c a a')
  | .app2 o a b, .app2 o' a' b' => if o = o' then return .app2 o (← join e c a a') (← join e c b b')
  | _, _ => pure ()
  match (← get).seen[(t, u)]? with
  | some n => return .sym n
  | none =>
    let s ← get
    keep { seen := s.seen.insert (t, u) s.pairs.size, pairs := s.pairs.push (t, u), K := s.K.push (union (t.tags e) (u.tags c)) : Join }
    return .sym s.pairs.size

/-- The bindings that both have, both with a value or both without -/
def joinCells (e c : T.Kinds) (xs ys : List (Key × Cell T)) : StateM Join (List (Key × Cell T)) :=
  xs.filterMapM fun (k, x) => do
    match cellOf ys k with
    | none => return none
    | some y =>
      if x.constant ≠ y.constant then return none
      match x.value, y.value with
      | some v, some w => return some (k, ⟨some (← join e c v w), x.constant⟩)
      | none, none => return some (k, ⟨none, x.constant⟩)
      | _, _ => return none

/-- The records of a side, by the pairs of symbols that stand for one in each -/
partial def joinStore (eK cK : T.Kinds) (es cs : List SRec) (n : Nat) (out : List SRec) : StateM Join (List SRec) := do
  match (← get).pairs[n]? with
  | none => return out
  | some (t, u) => match look es t, look cs u with
    | some r, some q => do
      let parent ← match r.parent, q.parent with
        | some p, some p' => some <$> join eK cK p p'
        | _, _ => pure none
      let cells ← joinCells eK cK r.cells q.cells
      let finds ← r.finds.filterMapM fun (k, i) => do
        match i, findsOf q.finds k with
        | none, some none => return some (k, none)
        | some i, some (some j) => match ← join eK cK (.sym i) (.sym j) with
          | .sym m => return some (k, some m)
          | _ => return none
        | _, _ => return none
      let whole := r.whole && q.whole && cells.length = r.cells.length && cells.length = q.cells.length
      joinStore eK cK es cs (n + 1) (⟨n, parent, cells, whole, finds⟩ :: out)
    | _, _ => joinStore eK cK es cs (n + 1) out

/-- The shared bindings both have, those of which either does not know the value among them -/
def joinEntries (eK cK : T.Kinds) (e c : Conf) : StateM Join (List Entry) :=
  (e.shared ++ e.unsure).filterMapM fun x => do
    let seen := (← get).seen
    let known (i j : Nat) := seen.contains (.sym i, .sym j)
    let some y := (c.shared ++ c.unsure).find? fun y => like x y && (known x.left.1 y.left.1 || match x.right, y.right with
      | some p, some q => known p.1 q.1
      | _, _ => false) | return none
    let .sym l ← join eK cK (.sym x.left.1) (.sym y.left.1) | return none
    let right ← match x.right, y.right with
      | some p, some q => match ← join eK cK (.sym p.1) (.sym q.1) with
        | .sym r => pure (some (r, p.2))
        | _ => pure none
      | _, _ => pure none
    return some ⟨(l, x.left.2), right, x.flags, x.outer, none⟩

/-- What a term of the first of two pairs may be in the one they are cases of -/
def candidates (j : Join) (t : T) : List T :=
  let whole := (j.pairs.toList.zipIdx.filter fun (p, _) => p.1 == t).map fun (_, i) => T.sym i
  let parts := match t with
    | .sym _ => []
    | .val v => [.val v]
    | .app1 o a => (candidates j a).map (.app1 o)
    | .app2 o a b => (candidates j a).flatMap fun a => (candidates j b).map (.app2 o a)
  (whole ++ parts).take 6

def second (j : Join) : T → T
  | .sym i => (j.pairs[i]?.map (·.2)).getD (.val .undef)
  | .val v => .val v
  | .app1 o a => .app1 o (second j a)
  | .app2 o a b => .app2 o (second j a) (second j b)

def joinFacts (j : Join) (e c : Conf) : List Fact :=
  -- What is `true` in one of them and only known to be so in the other
  (j.pairs.toList.zipIdx.filterMap fun ((t, u), i) => match t, u with
    | .val (.bool b), _ | _, .val (.bool b) =>
      if known e.K e.facts (.truthy t) = some b && known c.K c.facts (.truthy u) = some b then some (.truthy (.sym i), b) else none
    | _, _ => none) ++
  e.facts.flatMap fun (q, b) =>
    let all : List (Cond T) := match q with
      | .truthy a => (candidates j a).map fun a => .truthy a
      | .nullish a => (candidates j a).map fun a => .nullish a
      | .same a a' => (candidates j a).flatMap fun a => (candidates j a').map fun a' => .same a a'
    (all.filter fun q => known c.K c.facts (q.map (second j)) = some b).map (·, b)

def general (e c : Conf) : Option Conf :=
  let work : StateM Join (List T × List T × List SRec × List SRec × List Entry) := do
    let a ← ((jTerms e.a.state).zip (jTerms c.a.state)).toList.mapM fun (t, u) => join e.K c.K t u
    let b ← ((iTerms e.b.state).zip (iTerms c.b.state)).toList.mapM fun (t, u) => join e.K c.K t u
    let mut sa := []
    let mut sb := []
    let mut sh := []
    -- A record of one side may lead to one of the other.
    let mut n := 0
    repeat
      sa ← joinStore e.K c.K e.a.store c.a.store 0 []
      sb ← joinStore e.K c.K e.b.store c.b.store 0 []
      sh ← joinEntries e.K c.K e c
      let now := (← get).pairs.size
      if now == n then break
      n := now
    return (a, b, sa, sb, sh)
  let ((a, b, sa, sb, sh), j) := work {}
  -- A binding that is shared in one of them and is not in the other, or that is known on one side only, is not known.
  let has (s : List SRec) (p : Nat × Key) := (valueOf s p).isSome
  let known := sh.filter fun x => has sa x.left && x.right.all (has sb)
  let sharedOf (d : Conf) (left : Bool) (p : Nat × Key) : Bool :=
    let of : T := match j.pairs[p.1]? with
      | some (t, u) => if left then t else u
      | none => .val .undef
    d.shared.any fun x => (of = .sym x.left.1 && x.left.2 = p.2) || x.right.any fun q => of = .sym q.1 && q.2 = p.2
  let drop (s : List SRec) : List SRec := s.map fun r =>
    let cells := r.cells.filter fun (k, _) =>
      known.any (fun x => x.left = (r.id, k) || x.right = some (r.id, k)) || !(sharedOf e true (r.id, k) || sharedOf c false (r.id, k))
    { r with cells, whole := r.whole && cells.length = r.cells.length }
  -- Of records that are one in either of the two, only that with the most in it is known: those of a pair are apart.
  let apart (s : List SRec) : List SRec :=
    let one (r q : SRec) : Bool := match j.pairs[r.id]?, j.pairs[q.id]? with
      | some (t, u), some (t', u') => t == t' || u == u'
      | _, _ => false
    (s.mergeSort fun r q => r.cells.length + r.finds.length ≥ q.cells.length + q.finds.length).foldl
      (fun kept r => if kept.any (one r) then kept else kept ++ [r]) []
  some (tidy
    { K := j.K, facts := joinFacts j e c
      a := ⟨refill (fun g => jM g) e.a.state a.toArray, apart (drop sa)⟩
      b := ⟨refill (fun g => iM g) e.b.state b.toArray, apart (drop sb)⟩
      shared := known, unsure := sh.filter fun x => x.outer && !known.contains x })

/-! ## Where to stop -/

structure Places where
  heads : Array Bool      -- the blocks a loop goes back to
  joins : Array Bool      -- and those entered from more than one place
  live : Array (Std.HashSet Nat)   -- the values that are of use yet where a block begins
  /-- If it is known, where the source is when a block begins that is entered from more than one place. The two meet there and nowhere else. -/
  stops : Std.HashMap Nat (J Unit) := {}

/-- The values an instruction goes by, and the one it makes -/
def usedBy : Il.Ins → List Nat × Option Nat
  | .const d _ | .take d => ([], some d)
  | .move d a => ([a], some d)
  | .op d _ args => (args, some d)
  | .envCreate d p _ => ([p], some d)
  | .envGet d e _ _ _ | .envUp d e _ => ([e], some d)
  | .envSet e _ _ a => ([e, a], none)
  | .envBlank e _ _ => ([e], none)

partial def liveOf (f : Il.Func) : Array (Std.HashSet Nat) :=
  let into (live : Array (Std.HashSet Nat)) (b : Il.Block) : Std.HashSet Nat :=
    let of (k : Nat) := live.getD k {}
    let to (t : Il.Target) (s : Std.HashSet Nat) : Std.HashSet Nat :=
      let ps := ((f.blocks[t.block]?).map (·.params)).getD []
      t.args.foldl (·.insert ·) ((ps.take t.args.length).foldl (·.erase ·) (of t.block) |>.fold (·.insert ·) s)
    let out : Std.HashSet Nat := match b.last with
      | .jump t => to t {}
      | .br c y n => to y (to n (match c with
        | .truthy a | .nullish a => {a}
        | .same a a' => {a, a'}))
      | .ret a | .thr a => {a}
      | .none => {}
    -- What the handler goes by is of use from where something may throw.
    let orThrown (s : Std.HashSet Nat) : Std.HashSet Nat := match b.handler with
      | some h => (of h).fold (·.insert ·) s
      | none => s
    let out := match b.last with
      | .thr _ => orThrown out
      | _ => out
    b.body.foldr (init := out) fun x s =>
      let (uses, d) := usedBy x
      let s := match d with
        | some d => s.erase d
        | none => s
      let s := match x with
        | .op .. | .envGet .. => orThrown s
        | _ => s
      uses.foldl (·.insert ·) s
  let rec go (n : Nat) (live : Array (Std.HashSet Nat)) : Array (Std.HashSet Nat) :=
    let (live, more) := (List.range f.blocks.size).foldr (init := (live, false)) fun b (live, more) => match f.blocks[b]? with
      | none => (live, more)
      | some block =>
        let s := into live block
        if s.size = (live.getD b {}).size then (live, more) else (live.set! b s, true)
    match n, more with
    | n + 1, true => go n live
    | _, _ => live
  go 60 (Array.replicate f.blocks.size {})

def ways (b : Il.Block) : List Nat :=
  (match b.last with
  | .jump t => [t.block]
  | .br _ y n => [y.block, n.block]
  | _ => []) ++ b.handler.toList

partial def placesOf (f : Il.Func) : Places :=
  let rec go (b : Nat) (s : Array Nat × Array Bool) : Array Nat × Array Bool :=
    match f.blocks[b]? with
    | none => s
    | some block =>
      let s := (ways block).foldl (fun (state, heads) t => match state[t]? with
        | some 0 => go t (state, heads)
        | some 1 => (state, heads.set! t true)
        | _ => (state, heads)) (s.1.set! b 1, s.2)
      (s.1.set! b 2, s.2)
  let n := f.blocks.size
  let heads := (go 0 (Array.replicate n 0, Array.replicate n false)).2
  let counts := f.blocks.foldl (fun c b => (ways b).foldl (fun c t => c.modify t (· + 1)) c) (Array.replicate n 0)
  { heads, joins := counts.map (· > 1), live := liveOf f }

/-- The pair with nothing said of the values that are of no use any more. A record one of them still has would else be two that may be one. -/
def loosened (at_ : Places) (c : Conf) : Conf :=
  let live := at_.live.getD c.b.state.block {}
  let (vals, K) := (c.b.state.vals.zipIdx.foldl (init := (([] : List T), c.K)) fun (out, K) (t, i) =>
    if live.contains i then (t :: out, K) else (.sym K.size :: out, K.push anyTag))
  { c with K, b := { c.b with state := { c.b.state with vals := vals.reverse } } }

inductive Stand where
  | goes | asks | makes | does | stops
  | reveals (i : Nat)     -- it needs the value of the `i`th of the shared bindings that it is not known of whether they have one
  deriving BEq

inductive Plan where
  | act (a : Act)
  | meet

def stand {S : Type} (m : Machine T S) (c : Conf) (side : Side S) : Stand :=
  if (silent m c.K c.facts side).isSome then .goes else match m.step side.state with
    | .test .. => .asks
    | .op (.host (.plain _)) .. => .does
    | .op o .. => if o.makes.isSome then .makes else .stops
    | .get a k .. | .set a k .. | .init a k .. | .blank a k .. => match look side.store a with
      | some r => match c.unsure.findIdx? fun e => e.left = (r.id, k) || e.right = some (r.id, k) with
        | some i => .reveals i
        | none => .stops
      | none => .stops
    | _ => .stops

/-- What to do with a pair. With `merge`, paths come together where the compiled function's do. -/
def plan (strict : Bool) (il : Il.Func) (at_ : Places) (merge p₁ p₂ : Bool) (c : Conf) : Plan :=
  let a := stand (Js₁ strict) c c.a
  let b := stand (Il₂ il) c c.b
  let headA := p₁ && match c.a.state.ctl with
    | .while .. | .doWhile .. | .for .. => true
    | _ => false
  let first := p₂ && match c.b.state.ctl with
    | .run 0 => true
    | _ => false
  let headB := first && at_.heads.getD c.b.state.block false
  let joinB := first && merge && at_.joins.getD c.b.state.block false
  let out (p : Plan) : Plan := if c.pending.isEmpty then p else .act (.publish [])
  let stop := if first then at_.stops[c.b.state.block]? else none
  if at_.stops.size > 0 && stop.isNone && b == .goes then .act .right
  else if stop.any fun key => p₁ && key.stack.length == c.a.state.stack.length && decide (key = c.a.state.map fun _ => ()) then out .meet
  else if a == .goes && (!headA || at_.stops.size > 0) then .act .left
  -- Not where the source is at a loop already: that is where the two are to meet, a step further.
  else if joinB && !headB && p₁ && !headA then out .meet
  else if b == .goes && !headB then .act .right
  else if headA && headB then out .meet
  else if a == .goes then .act .left
  else if b == .goes then .act .right
  else match a, b with
    | .reveals i, _ | _, .reveals i => .act (.reveal i)
    | .asks, _ => .act .splitLeft
    | _, .asks => .act .splitRight
    | .makes, .makes => .act .made
    | .does, .does => .act .plain
    | _, _ => out (.act .both)

structure Row where
  key : J Unit
  block : Nat
  conf : Conf
  widened : Nat := 0

def keyOf (c : Conf) : J Unit := c.a.state.map fun _ => ()

def shown {S : Type} (m : Machine T S) (s : S) : String :=
  match m.step s with
  | .op o args _ => s!"{repr o} of {repr args}"
  | .test .. => "a condition"
  | .ret v => s!"the result {repr v}"
  | .thr v => s!"the throw of {repr v}"
  | .find _ k .. => s!"a variable that is not known, looking for {repr k}"
  | .get a k .. | .set a k .. | .init a k .. | .blank a k .. => s!"a variable that is not known, {repr k} of {repr a}"
  | .parent a _ | .copy a _ | .alloc a .. => s!"a scope that is not known, {repr a}"
  | .stuck => "something not covered"
  | .next _ => "a step"

structure Seek where
  table : Array Row
  todo : List Nat
  left : Nat              -- how many steps more it may take
  fine : Bool := false    -- whether pairs in which compiled code has other Booleans are kept apart, but at the start of a loop

abbrev F := ExceptT String (StateM Seek)

/-- What is thrown when a loop turned out to be more general: what was found from what it was before is of no use. -/
def again : String := "again"

/-- Whether they have the same Booleans, where both have one that is known -/
def alike (e c : Conf) : Bool := ((iTerms e.b.state).zip (iTerms c.b.state)).toList.all fun
  | (.val (.bool a), .val (.bool b)) => a == b
  | _ => true

def meet (at_ : Places) (c : Conf) : F Unit := do
  let s ← get
  let head (b : Nat) : Bool := at_.heads.getD b false
  let key := keyOf c
  let places := (Array.range s.table.size).filter fun i => match s.table[i]? with
    | some e => i ≠ 0 && e.block == c.b.state.block && decide (e.key = key) && (!s.fine || head e.block || alike e.conf c)
    | none => false
  for i in places do
    let some e := s.table[i]? | continue
    if e.conf.covers (matching e.conf c) c then return
    let d := shareAs e.conf c
    if e.conf.covers (matching e.conf d) d then return
  let c := loosened at_ c
  for i in places do
    let some e := s.table[i]? | continue
    if e.widened > 60 then throw "a loop whose states do not settle"
    let c := shareAs e.conf c
    if let some g := general (shareAs c e.conf) c then
      if !g.covers (matching g c) c then throw "a pair of states that is no case of the one made from it"
      let table := s.table.set! i { e with conf := g, widened := e.widened + 1 }
      if head e.block && table.any (fun r => r.block ≠ 0 && !head r.block) then
        let table := (table.toList.zipIdx.filter fun (r, i) => i = 0 || head r.block).map (·.1) |>.toArray
        keep { s with table, todo := (List.range table.size).reverse }
        throw again
      keep { s with table, todo := if s.todo.contains i then s.todo else i :: s.todo }
      return
  if s.table.size > max 400 at_.stops.size then throw "too many places"
  let t := tidy c
  keep { s with table := s.table.push { key, block := c.b.state.block, conf := t }, todo := s.table.size :: s.todo }

/-- What is left of `n` when there is one less for each part of the term; it stops at none. -/
def room : T → Nat → Nat
  | _, 0 => 0
  | .sym _, n + 1 | .val _, n + 1 => n
  | .app1 _ a, n + 1 => room a n
  | .app2 _ a b, n + 1 => room b (room a n)

/-- Terms that are squared again and again are soon too large to look at. -/
def tooLarge (c : Conf) : Bool :=
  let n := (iTerms c.b.state).foldl (fun n t => room t n) ((jTerms c.a.state).foldl (fun n t => room t n) 20000)
  (c.a.store ++ c.b.store).foldl (fun n r => (recTerms r).foldl (fun n t => room t n) n) n == 0

/-- Why what was made cannot be given out -/
def notPublished (spec : Nat → Option Around) (c : Conf) : String :=
  match c.shared.find? fun e => !c.agrees e with
  | some e => s!"the variable {repr e.left.2} is not the same on both sides when other code may see it"
  | none =>
    (c.pending.findSome? fun p => match spec p.code with
      | none => some s!"makes function {p.code}, of which nothing is known"
      | some s =>
        if !c.fitsAround s p.v p.e p.m then
          let why := match s.absent.find? fun x => walk c.a.store (.name x) (c.a.store.length + 1) p.v ≠ some none with
            | some x => s!"`{x}` is in one"
            | none => if !{ c with }.fitsAround { s with depth := none, ofModule := none } p.v p.e p.m then "the source has none, or one that is not known"
              else s!"compiled code has fewer than {repr s.depth}, or than {repr s.ofModule} to the module's"
          some s!"makes function {p.code} in other scopes than it is said to have: {why}" else
        (s.outers.find? fun o => (c.shares p.v p.e p.m [o] c.shared).isNone).map fun o =>
          s!"makes function {p.code}, and its `{o.name}` is not where it is said to be, or not as it is said to be").getD
      "makes functions that take different things for granted"

partial def visit (spec : Nat → Option Around) (strict : Bool) (il : Il.Func) (at_ : Places) (merge p₁ p₂ : Bool) (c : Conf) : F Unit := do
  let s ← get
  if s.left = 0 then throw "too many ways through it"
  if s.left % 32 = 0 && tooLarge c then throw "values that grow without end"
  keep { s with left := s.left - 1 }
  let on := visit spec strict il at_ merge
  let m₁ := Js₁ strict
  let m₂ := Il₂ il
  let differ {α : Type} : F α := throw s!"does {shown m₂ c.b.state} where the source has {shown m₁ c.a.state}"
  match plan strict il at_ merge p₁ p₂ c with
  | .meet => meet at_ c
  | .act a => match a with
    | .left => match silent m₁ c.K c.facts c.a with
      | some (K, a) => on true p₂ { c with K, a }
      | none => differ
    | .right => match silent m₂ c.K c.facts c.b with
      | some (K, b) => on p₁ true { c with K, b }
      | none => differ
    | .splitLeft => match m₁.step c.a.state with
      | .test q yes no => do
        on true p₂ { c with facts := learnt q true :: c.facts, a := { c.a with state := yes } }
        on true p₂ { c with facts := learnt q false :: c.facts, a := { c.a with state := no } }
      | _ => differ
    | .splitRight => match m₂.step c.b.state with
      | .test q yes no => do
        on p₁ true { c with facts := learnt q true :: c.facts, b := { c.b with state := yes } }
        on p₁ true { c with facts := learnt q false :: c.facts, b := { c.b with state := no } }
      | _ => differ
    | .both => do
      if !c.synced then throw (notPublished spec c)
      match m₁.step c.a.state, m₂.step c.b.state with
      | .op o args s, .op o' args' s' => do
        let q := asked o args
        let q' := asked o' args'
        if q.op ≠ q'.op || q.args ≠ q'.args || q.op.makes.isSome then differ
        if !q.op.isRaise then
          on true true (c.on (givesTags q.op (q.args.map (T.tags c.K))) (m₁.deliver s (answer q (.sym c.K.size))) (m₂.deliver s' (answer q' (.sym c.K.size))))
        on true true (c.on anyTag (m₁.raise s (.sym c.K.size)) (m₂.raise s' (.sym c.K.size)))
      | .ret v, .ret v' => if v = v' then return else differ
      | .thr v, .thr v' => if v = v' then return else differ
      | _, _ => differ
    | .made => match m₁.step c.a.state, m₂.step c.b.state with
      | .op o [v] s, .op o' [e, m] s' => match o.makes, o'.makes with
        | some i, some j => do
          if i ≠ j then differ
          on true true { c with
            K := c.K.push [.obj], pending := c.pending ++ [⟨i, v, e, m⟩]
            a := ⟨m₁.deliver s (.sym c.K.size), c.a.store⟩, b := ⟨m₂.deliver s' (.sym c.K.size), c.b.store⟩ }
        | _, _ => differ
      | _, _ => differ
    | .plain => match m₁.step c.a.state, m₂.step c.b.state with
      | .op o args s, .op o' args' s' => do
        if o ≠ o' || args ≠ args' then differ
        on true true { c with
          K := c.K.push anyTag, a := ⟨m₁.deliver s (.sym c.K.size), c.a.store⟩, b := ⟨m₂.deliver s' (.sym c.K.size), c.b.store⟩ }
      | _, _ => differ
    | .publish more => match c.published spec more with
      | some d => on p₁ p₂ d
      | none => throw (notPublished spec c)
    | .reveal i => match (c.front i).revealed with
      | some (d, d') => do
        on p₁ p₂ d
        if let some d' := d' then on p₁ p₂ d'
      | none => throw "a variable around it whose value cannot be looked at"
    | _ => differ

partial def fill (spec : Nat → Option Around) (strict : Bool) (il : Il.Func) (at_ : Places) (merge : Bool) : F Unit := do
  let s ← get
  match s.todo with
  | [] => return
  | i :: rest =>
    keep { s with todo := rest }
    if let some e := s.table[i]? then
      tryCatch (visit spec strict il at_ merge false false e.conf) fun why => if why = again then return else throw why
    fill spec strict il at_ merge

/-- The table as the checker is told to go through it -/
def policy (strict : Bool) (il : Il.Func) (at_ : Places) (merge : Bool) (table : Array Row) : Policy := fun p₁ p₂ c =>
  match plan strict il at_ merge p₁ p₂ c with
  | .act a => a
  | .meet =>
    let key := keyOf c
    let places := (List.range table.size).filterMap fun i => do
      let e ← table[i]?
      if i ≠ 0 && e.block == c.b.state.block && decide (e.key = key) then some (i, e.conf) else none
    let found := places.findSome? fun (i, e) =>
      let θ := matching e c
      if e.covers θ c then some (Act.cover i θ) else none
    let shared := fun (_ : Unit) => places.findSome? fun (_, e) =>
      let d := shareAs e c
      if e.covers (matching e d) d then some (Act.publish (toShare e c (matching e c))) else none
    (found <|> shared ()).getD .stop

structure Found where
  table : Array Conf
  policy : Policy
  fuel : Nat

def search (spec : Nat → Option Around) (f : Fn) (il : Il.Func) (s : Around) (merge : Bool) (steps : Nat) (fine : Bool := false)
    (stops : Std.HashMap Nat (J Unit) := {}) : Except String Found :=
  let at_ := { placesOf il with stops }
  let c := beginning f il s
  let first : Row := { key := keyOf c, block := 0, conf := c }
  match (fill spec f.strict il at_ merge).run { table := #[first], todo := [0], left := steps, fine } with
  | (.ok (), s) => .ok ⟨s.table.map (·.conf), policy f.strict il at_ merge s.table, 10000000⟩
  | (.error why, _) => .error why

/-- Whether the function is accepted, with a table found for it. `stops` is as in `Places`, and nothing if that is not known. -/
def shownSame (spec : Nat → Option Around) (f : Fn) (il : Il.Func) (s : Around) (stops : Std.HashMap Nat (J Unit) := {}) : Except String Unit := do
  let one (_ : Unit) : Except String Found := match search spec f il s false 4000 with
    | .ok t => .ok t
    | .error why => if stops.isEmpty then .error why else match search spec f il s true 1000000 false stops with
      | .ok t => .ok t
      | .error _ => .error why
  let tries := match one () with
    | .ok t => .ok t
    | .error first =>
      if first ≠ "too many ways through it" then .error first else match search spec f il s true 1000000 with
      | .ok t => .ok t
      | .error why => match search spec f il s true 200000 true with
        | .ok t => .ok t
        | .error _ => .error why
  let t ← tries
  if accept spec f il s t.table t.policy t.fuel then .ok () else .error "the table that was found is not accepted"

theorem shownSame_accepted {spec : Nat → Option Around} {f : Fn} {il : Il.Func} {s : Around} {stops : Std.HashMap Nat (J Unit)}
    (ok : shownSame spec f il s stops = .ok ()) :
    ∃ tab policy fuel, accept spec f il s tab policy fuel = true := by
  unfold shownSame at ok
  simp only [bind, Except.bind] at ok
  split at ok
  · cases ok
  · next t _ =>
    split at ok
    · next a => exact ⟨t.table, t.policy, t.fuel, a⟩
    · cases ok

end Js.Search

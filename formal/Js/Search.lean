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
variable {m : Type → Type} [Monad m] (g : T → m T)

def cellsM (cells : List (Key × Cell T)) : m (List (Key × Cell T)) :=
  cells.mapM fun (k, c) => return (k, ⟨← c.value.mapM g, c.constant⟩)

def compM : CompV T → m (CompV T)
  | .ret v => return .ret (← g v)
  | c => return c

def frameM : Frame T → m (Frame T)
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
  | f => return f

def ctlM : Ctl T → m (Ctl T)
  | .val v => return .val (← g v)
  | .steps vs rest i => return .steps (← vs.mapM g) rest i
  | .thr v => return .thr (← g v)
  | .comp c => return .comp (← compM g c)
  | .cases v r a => return .cases (← g v) r a
  | .begin b cells => return .begin b (← cellsM g cells)
  | c => return c

def jM (s : J T) : m (J T) := return ⟨← ctlM g s.ctl, ← g s.env, ← s.stack.mapM (frameM g)⟩

def iM (s : Il.I T) : m (Il.I T) := do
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

def recTerms (r : SRec) : List T := r.parent :: r.cells.filterMap (·.2.value)

/-- The pair without the symbols, records and facts that nothing in its states leads to -/
partial def tidy (c : Conf) : Conf :=
  let rec reach (todo : List Nat) (seen : Std.HashMap Nat Nat) (order : Array Nat) : Std.HashMap Nat Nat × Array Nat :=
    match todo with
    | [] => (seen, order)
    | n :: rest =>
      if seen.contains n then reach rest seen order else
      let more := (c.a.store ++ c.b.store).filter (·.id == n) |>.flatMap recTerms
      reach (more.foldr symbols rest) (seen.insert n order.size) (order.push n)
  let start := (jTerms c.a.state ++ iTerms c.b.state).foldr symbols []
  let (as_, order) := reach start {} #[]
  let f := rename as_
  let store (s : List SRec) := (s.filter (as_.contains ·.id)).map fun r => { r.map f with id := as_.getD r.id 0 }
  { K := order.map fun n => c.K[n]?.getD anyTag
    facts := (c.facts.filter fun q => (condTerms q.1).all fun t => (symbols t []).all as_.contains).map (fun q => (q.1.map f, q.2)) |>.eraseDups
    a := ⟨c.a.state.map f, store c.a.store⟩
    b := ⟨c.b.state.map f, store c.b.store⟩ }

/-! ## A pair as a case of another -/

/-- What the symbols of `e` are in `c`, by going through both at once -/
partial def matching (e c : Conf) : Array T :=
  let rec go : T → T → Array (Option T) → Array (Option T)
    | .sym i, u, θ => match θ[i]? with
      | some none =>
        let θ := θ.set! i (some u)
        let θ := both i u e.a.store c.a.store θ
        both i u e.b.store c.b.store θ
      | _ => θ
    | .app1 _ a, .app1 _ a', θ => go a a' θ
    | .app2 _ a b, .app2 _ a' b', θ => go b b' (go a a' θ)
    | _, _, θ => θ
  let θ := (jTerms e.a.state).zip (jTerms c.a.state) |>.foldl (fun θ (t, u) => go t u θ) (Array.replicate e.K.size none)
  let θ := (iTerms e.b.state).zip (iTerms c.b.state) |>.foldl (fun θ (t, u) => go t u θ) θ
  θ.map (·.getD (.val .undef))
where
  both (i : Nat) (u : T) (es cs : List SRec) (θ : Array (Option T)) : Array (Option T) :=
    match es.find? (·.id == i), look cs u with
    | some r, some q => (recTerms r).zip (recTerms q) |>.foldl (fun θ (t, u) => go' t u es cs θ) θ
    | _, _ => θ
  go' (t u : T) (es cs : List SRec) (θ : Array (Option T)) : Array (Option T) :=
    match t, u with
    | .sym i, u => match θ[i]? with
      | some none => both i u es cs (θ.set! i (some u))
      | _ => θ
    | .app1 _ a, .app1 _ a' => go' a a' es cs θ
    | .app2 _ a b, .app2 _ a' b' => go' b b' es cs (go' a a' es cs θ)
    | _, _ => θ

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

def joinCells (e c : T.Kinds) (xs ys : List (Key × Cell T)) : OptionT (StateM Join) (List (Key × Cell T)) := do
  if xs.length ≠ ys.length then failure
  (xs.zip ys).mapM fun ((k, x), (k', y)) => do
    if k ≠ k' || x.constant ≠ y.constant then failure
    match x.value, y.value with
    | some v, some w => return (k, ⟨some (← join e c v w), x.constant⟩)
    | none, none => return (k, ⟨none, x.constant⟩)
    | _, _ => failure

/-- The records of a side, by the pairs of symbols that stand for one in each -/
partial def joinStore (eK cK : T.Kinds) (es cs : List SRec) (n : Nat) (out : List SRec) : OptionT (StateM Join) (List SRec) := do
  match (← get).pairs[n]? with
  | none => return out
  | some (t, u) => match look es t, look cs u with
    | some r, some q => do
      let parent ← join eK cK r.parent q.parent
      let cells ← joinCells eK cK r.cells q.cells
      joinStore eK cK es cs (n + 1) (⟨n, parent, cells⟩ :: out)
    | _, _ => joinStore eK cK es cs (n + 1) out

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
  e.facts.flatMap fun (q, b) =>
    let all : List (Cond T) := match q with
      | .truthy a => (candidates j a).map fun a => .truthy a
      | .nullish a => (candidates j a).map fun a => .nullish a
      | .same a a' => (candidates j a).flatMap fun a => (candidates j a').map fun a' => .same a a'
    (all.filter fun q => known c.K c.facts (q.map (second j)) = some b).map (·, b)

def general (e c : Conf) : Option Conf :=
  let work : OptionT (StateM Join) (List T × List T × List SRec × List SRec) := do
    let a ← ((jTerms e.a.state).zip (jTerms c.a.state)).toList.mapM fun (t, u) => join e.K c.K t u
    let b ← ((iTerms e.b.state).zip (iTerms c.b.state)).toList.mapM fun (t, u) => join e.K c.K t u
    let mut sa := []
    let mut sb := []
    -- A record of one side may lead to one of the other.
    let mut n := 0
    repeat
      sa ← joinStore e.K c.K e.a.store c.a.store 0 []
      sb ← joinStore e.K c.K e.b.store c.b.store 0 []
      let now := (← get).pairs.size
      if now == n then break
      n := now
    return (a, b, sa, sb)
  match work {} with
  | (some (a, b, sa, sb), j) =>
    some (tidy
      { K := j.K, facts := joinFacts j e c
        a := ⟨refill (fun g => jM g) e.a.state a.toArray, sa⟩
        b := ⟨refill (fun g => iM g) e.b.state b.toArray, sb⟩ })
  | _ => none

/-! ## Where to stop -/

structure Places where
  heads : Array Bool      -- the blocks a loop goes back to
  joins : Array Bool      -- and those entered from more than one place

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
  ⟨heads, counts.map (· > 1)⟩

inductive Stand where
  | goes | asks | stops
  deriving BEq

inductive Plan where
  | act (a : Act)
  | meet

def stand {S : Type} (m : Machine T S) (c : Conf) (side : Side S) : Stand :=
  if (silent m c.K c.facts side).isSome then .goes else match m.step side.state with
    | .test .. => .asks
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
  if a == .goes && !headA then .act .left
  else if joinB && !headB && p₁ then .meet
  else if b == .goes && !headB then .act .right
  else if headA && headB then .meet
  else if a == .goes then .act .left
  else if b == .goes then .act .right
  else if a == .asks then .act .splitLeft
  else if b == .asks then .act .splitRight
  else .act .both

structure Entry where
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
  | .find .. | .get .. | .set .. | .init .. | .parent .. | .copy .. | .alloc .. | .blank .. => "a variable that is not known"
  | .stuck => "something not covered"
  | .next _ => "a step"

structure St where
  table : Array Entry
  todo : List Nat
  left : Nat              -- how many steps more it may take

abbrev F := ExceptT String (StateM St)

def meet (c : Conf) : F Unit := do
  let s ← get
  let key := keyOf c
  let places := (Array.range s.table.size).filter fun i => match s.table[i]? with
    | some e => i ≠ 0 && e.block == c.b.state.block && decide (e.key = key)
    | none => false
  for i in places do
    let some e := s.table[i]? | continue
    if e.conf.covers (matching e.conf c) c then return
  for i in places do
    let some e := s.table[i]? | continue
    if e.widened > 60 then throw "a loop whose states do not settle"
    if let some g := general e.conf c then
      if !g.covers (matching g c) c then throw "a pair of states that is no case of the one made from it"
      keep { s with table := s.table.set! i { e with conf := g, widened := e.widened + 1 }, todo := if s.todo.contains i then s.todo else i :: s.todo }
      return
  if s.table.size > 400 then throw "too many places"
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

partial def visit (strict : Bool) (il : Il.Func) (at_ : Places) (merge p₁ p₂ : Bool) (c : Conf) : F Unit := do
  let s ← get
  if s.left = 0 then throw "too many ways through it"
  if s.left % 32 = 0 && tooLarge c then throw "values that grow without end"
  keep { s with left := s.left - 1 }
  let on := visit strict il at_ merge
  let m₁ := Js₁ strict
  let m₂ := Il₂ il
  let differ {α : Type} : F α := throw s!"does {shown m₂ c.b.state} where the source has {shown m₁ c.a.state}"
  match plan strict il at_ merge p₁ p₂ c with
  | .meet => meet c
  | .act a => match a with
    | .left => match silent m₁ c.K c.facts c.a with
      | some (K, a) => on true p₂ ⟨K, c.facts, a, c.b⟩
      | none => differ
    | .right => match silent m₂ c.K c.facts c.b with
      | some (K, b) => on p₁ true ⟨K, c.facts, c.a, b⟩
      | none => differ
    | .splitLeft => match m₁.step c.a.state with
      | .test q yes no => do
        on true p₂ ⟨c.K, learnt q true :: c.facts, { c.a with state := yes }, c.b⟩
        on true p₂ ⟨c.K, learnt q false :: c.facts, { c.a with state := no }, c.b⟩
      | _ => differ
    | .splitRight => match m₂.step c.b.state with
      | .test q yes no => do
        on p₁ true ⟨c.K, learnt q true :: c.facts, c.a, { c.b with state := yes }⟩
        on p₁ true ⟨c.K, learnt q false :: c.facts, c.a, { c.b with state := no }⟩
      | _ => differ
    | .both => match m₁.step c.a.state, m₂.step c.b.state with
      | .op o args s, .op o' args' s' => do
        let q := asked o args
        let q' := asked o' args'
        if q.op ≠ q'.op || q.args ≠ q'.args then differ
        if !isRaise o then
          on true true ⟨c.K.push (givesTags q.op (q.args.map (T.tags c.K))), c.facts,
            { c.a with state := m₁.deliver s (answer q (.sym c.K.size)) }, { c.b with state := m₂.deliver s' (answer q' (.sym c.K.size)) }⟩
        on true true ⟨c.K.push anyTag, c.facts, { c.a with state := m₁.raise s (.sym c.K.size) }, { c.b with state := m₂.raise s' (.sym c.K.size) }⟩
      | .ret v, .ret v' => if v = v' then return else differ
      | .thr v, .thr v' => if v = v' then return else differ
      | _, _ => differ
    | _ => differ

partial def fill (strict : Bool) (il : Il.Func) (at_ : Places) (merge : Bool) : F Unit := do
  let s ← get
  match s.todo with
  | [] => return
  | i :: rest =>
    keep { s with todo := rest }
    if let some e := s.table[i]? then visit strict il at_ merge false false e.conf
    fill strict il at_ merge

/-- The table as the checker is told to go through it -/
def policy (strict : Bool) (il : Il.Func) (at_ : Places) (merge : Bool) (table : Array Entry) : Policy := fun p₁ p₂ c =>
  match plan strict il at_ merge p₁ p₂ c with
  | .act a => a
  | .meet =>
    let key := keyOf c
    let found := (List.range table.size).findSome? fun i => do
      let e ← table[i]?
      if i ≠ 0 && e.block == c.b.state.block && decide (e.key = key) then
        let θ := matching e.conf c
        if e.conf.covers θ c then some (Act.cover i θ) else none
      else none
    found.getD .stop

structure Found where
  table : Array Conf
  policy : Policy
  fuel : Nat

def search (f : Fn) (il : Il.Func) (merge : Bool) (steps : Nat) : Except String Found :=
  let at_ := placesOf il
  let c := beginning f il
  let first : Entry := { key := keyOf c, block := 0, conf := c }
  match (fill f.strict il at_ merge).run { table := #[first], todo := [0], left := steps } with
  | (.ok (), s) => .ok ⟨s.table.map (·.conf), policy f.strict il at_ merge s.table, 1000000⟩
  | (.error why, _) => .error why

/-- Whether the function is accepted, with a table found for it -/
def shownSame (f : Fn) (il : Il.Func) : Except String Unit := do
  let tries := match search f il false 4000 with
    | .ok t => .ok t
    | .error first => match search f il true 60000 with
      | .ok t => .ok t
      | .error why => .error (if first = "too many ways through it" then why else first)
  let t ← tries
  if accept f il t.table t.policy t.fuel then .ok () else .error "the table that was found is not accepted"

theorem shownSame_accepted {f : Fn} {il : Il.Func} (ok : shownSame f il = .ok ()) : ∃ tab policy fuel, accept f il tab policy fuel = true := by
  unfold shownSame at ok
  simp only [bind, Except.bind] at ok
  split at ok
  · cases ok
  · next t _ =>
    split at ok
    · next a => exact ⟨t.table, t.policy, t.fuel, a⟩
    · cases ok

end Js.Search

/-
A lowering of the source to compiled functions that does nothing cleverly: the
source's machine (Machine.lean) is run ahead of time, its values being the
registers that will have them. What it asks for is written down as
instructions, and a state it may be in again is the beginning of a block.

Every binding of the source has a slot, in a record that is made where the
source makes its own, and every call looks its function up. So there is nothing
here of any one form of the language, and what `Source.lean` can write as the
machine's steps can be lowered.

Nothing here needs to be right: what is lowered is given to the checker
(`shownSame`), and is taken only if that accepts it.
-/
import Js.Search
import Js.Scopes
namespace Js.Simple

/-- What stands for a value while a function is lowered -/
inductive R where
  | reg (n : Nat)
  | lit (v : Value)
  | up (env n : Nat)          -- the record so many out from that in a register
  | outer (i : Nat)           -- the record of the `i`th name from around the function
  deriving DecidableEq, Repr, Inhabited

instance : Lit R := ⟨.lit⟩

/-- What is known of a record the function makes -/
structure Scope where
  id : Nat
  names : List (String × Bool)      -- and whether each is constant; the place in the list is the slot
  counts : Bool                     -- whether it is written down which get a value: a loop's, which is copied
  sure : List String                -- those that have one
  deriving DecidableEq, Inhabited

/-- A block that may be entered from more than one place: the state it begins in, and the records its parameters are -/
structure Key where
  state : J R
  scopes : List (Nat × List Scope)
  deriving DecidableEq

/-- The block being written -/
structure Cur where
  id : Nat
  body : Array Il.Ins := #[]
  next : Nat                                      -- the first register that is free
  scopes : Std.HashMap Nat (List Scope)           -- of each register with a record: that one, and those out from it
  joins : List Nat                                -- how much is left to do where ways come together, the nearest first
  throws : Bool := false                          -- whether something in it may throw
  own : Bool := false                             -- whether it is at the beginning of a block for just this state
  outward : Std.HashMap Nat Nat := {}             -- of a loop's record in a register, which is copied: the register of the record around it
  held : Option (Option Nat) := none              -- while a class is made that extends another, which is one instruction: where a throw of it goes

structure Work where
  blocks : Array Il.Block := #[]
  table : Std.HashMap UInt64 (List (Key × Nat)) := {}
  todo : List (Cur × J R) := []
  values : Nat := 0
  records : Nat := 1
  made : List (Nat × Around) := []

abbrev M := ExceptT String (StateM Work)

section
variable (s : Around) (needs : Nat → List String) (generator : Nat → Bool)

def fresh : M Nat := do
  let w ← get
  Search.keep { w with blocks := w.blocks.push default }
  return w.blocks.size

def later (c : Cur) (st : J R) : M Unit := modify fun w => { w with todo := (c, st) :: w.todo }

def finish (c : Cur) (last : Il.Last) (handler : Option Nat := none) : M Unit :=
  modify fun w => { w with blocks := w.blocks.modify c.id fun b => ⟨b.params, c.body, last, handler⟩, values := max w.values c.next }

def Cur.push (c : Cur) (x : Il.Ins) : Cur := { c with body := c.body.push x }

/-- The register that has a value -/
def Cur.reg (c : Cur) : R → M (Cur × Nat)
  | .reg n => return (c, n)
  | .lit v => return ({ c.push (.const c.next v) with next := c.next + 1 }, c.next)
  | _ => throw "a scope where a value is"

def Cur.regs (c : Cur) : List R → M (Cur × List Nat)
  | [] => return (c, [])
  | r :: rs => do
    let (c, n) ← c.reg r
    let (c, ns) ← c.regs rs
    return (c, n :: ns)

/-! ## Names -/

def Cur.around (c : Cur) (e : Nat) : List Scope := c.scopes.getD e []

/-- Where a name's record is, from the record in a register -/
def Cur.find (c : Cur) (e : Nat) (x : String) : Option R :=
  match (c.around e).findIdx? fun r => r.names.any (·.1 = x) with
  | some k => some (.up e k)
  | none => (s.outers.findIdx? (·.name = x)).map .outer

inductive Spot where
  | slot (env depth slot : Nat) (constant sure : Bool)
  | number (n : Num)

def Cur.spot (c : Cur) (a : R) (x : String) : M Spot := do
  let here (e k : Nat) : M Spot := do
    let some r := (c.around e)[k]? | throw "a record that is not known"
    let some i := r.names.findIdx? (·.1 = x) | throw "a record without the name"
    return .slot e k i ((r.names[i]?).any (·.2)) (r.sure.contains x)
  match a with
  | .reg e => here e 0
  | .up e k => here e k
  | .outer i => do
    let some o := s.outers[i]? | throw "a name of nowhere"
    match o.place, o.flags.number with
    | some p, _ => return .slot (if p.ofModule then 1 else 0) p.up p.slot o.flags.constant o.flags.init
    | none, some n => return .number n
    | none, none => throw s!"`{x}`, which compiled code does not have"
  | .lit _ => throw "a record that is none"

def nameOf : Js.Key → M String
  | .name x => return x
  | _ => throw "a binding with no name"

/-- The name has a value from here on, wherever its record is known. -/
def Cur.gives (c : Cur) (a : R) (x : String) : Cur :=
  let id := match a with
    | .reg e => ((c.around e)[0]?).map (·.id)
    | .up e k => ((c.around e)[k]?).map (·.id)
    | _ => none
  { c with scopes := c.scopes.map fun _ rs => rs.map fun r =>
      if r.counts && some r.id = id && !r.sure.contains x then { r with sure := x :: r.sure } else r }

/-- What is said of the scopes around a function that is made with the record in a register -/
def Cur.aroundOf (c : Cur) (e : Nat) (names : List String) : Around :=
  let rs := c.around e
  let found := names.eraseDups.map fun x => (x, match rs.findIdx? fun r => r.names.any (·.1 = x) with
    | some k =>
      let r := rs[k]?.getD default
      let i := (r.names.findIdx? (·.1 = x)).getD 0
      some (⟨x, some ⟨false, k, i⟩, ⟨false, false, (r.names[i]?).any (·.2), none⟩⟩ : Outer)
    | none => (s.outers.find? (·.name = x)).map fun o =>
      { o with place := o.place.map fun p => if p.ofModule then p else { p with up := p.up + rs.length } })
  let outers := found.filterMap (·.2)
  let depth := outers.foldl (init := some 0) fun d o => match o.place with      -- the record itself, as it makes its own in it
    | some p => if p.ofModule then d else some (max (d.getD 0) p.up)
    | none => d
  ⟨true, outers, (found.filter (·.2.isNone)).map (·.1), depth, s.ofModule⟩

/-! ## Blocks that are entered from more than one place -/

structure Naming where
  args : Array R := #[]
  records : List (Nat × Nat) := []       -- of the records, by what is known of them, the parameters
  scopes : List (Nat × List Scope) := []
  ids : List (Nat × Nat) := []
  outward : List (Nat × Nat) := []

partial def Cur.name (c : Cur) (e : Nat) : StateM Naming Nat := do
  if e < 2 then return e
  let w ← get
  let rs := c.around e
  let id := (rs[0]?.map (·.id)).getD 0
  if let some n := w.records.lookup id then return n
  let n := w.args.size + 2
  let mut ids := w.ids
  let mut out := []
  for r in rs do
    match ids.lookup r.id with
    | some i => out := { r with id := i } :: out
    | none =>
      out := { r with id := ids.length + 1 } :: out
      ids := (r.id, ids.length + 1) :: ids
  Search.keep { w with args := w.args.push (.reg e), records := (id, n) :: w.records, scopes := (n, out.reverse) :: w.scopes, ids }
  if let some p := c.outward[e]? then
    let p ← c.name p
    modify fun w => { w with outward := (n, p) :: w.outward }
  return n

def Cur.canonical (c : Cur) (st : J R) : J R × Naming :=
  let go (r : R) : StateM Naming R := match r with
    | .reg n => if n < 2 || c.scopes.contains n then .reg <$> c.name n else plain r
    | .up e k => do return .up (← c.name e) k
    | .outer i => return .outer i
    | .lit _ => plain r
  (Search.jM go st).run {}
where
  plain (r : R) : StateM Naming R := do
    let w ← get
    Search.keep { w with args := w.args.push r }
    return .reg (w.args.size + 2)

def tagOf : Frame R → UInt64
  | .args .. => 1 | .logic .. => 2 | .cond .. => 3 | .seq _ => 4 | .ref .. => 5 | .put .. => 6 | .putDone _ => 7 | .opRight .. => 8
  | .opDo .. => 9 | .logicPut .. => 10 | .steps vs rest g => mixHash 11 (hash (vs.length, rest.length, g)) | .initName x => hash x
  | .exprDone => 12 | .decl x => mixHash 13 (hash x) | .ite a b => mixHash 14 (hash (a.length, b.length)) | .ret => 15 | .throw => 16
  | .list rest => mixHash 17 (hash rest.length) | .leave _ => 18 | .tryCatch .. => 19 | .tryFinally .. => 20
  | .finallyComp _ => 21 | .finallyThrow _ => 22 | .labeled l => hash l | _ => 23

def ctlTag : Ctl R → UInt64
  | .val _ => 1 | .thr _ => 2 | .comp .normal => 3 | .comp (.brk _) => 4 | .comp (.cont _) => 5 | .comp (.ret _) => 6
  | .list body => mixHash 7 (hash body.length) | .while .. => 8 | .doWhile .. => 9 | .for .. => 10 | _ => 11

def Key.hash (k : Key) : UInt64 := k.state.stack.foldl (fun h f => mixHash h (tagOf f)) (mixHash (ctlTag k.state.ctl) k.state.stack.length.toUInt64)

/-- The end of a block that goes on in the one for the state, which is written if there is none yet -/
def jump (c : Cur) (st : J R) : M Unit := do
  let (state, w) := c.canonical st
  let (c, args) ← c.regs w.args.toList
  let key : Key := ⟨state, w.scopes⟩
  let old := (← get).table.getD key.hash []
  let params := (List.range args.length).map (· + 2)
  let b ← match old.find? fun (k, _) => decide (k = key) with
    | some (_, b) => pure b
    | none => do
      let b ← fresh
      let n := st.stack.length
      let head := match st.ctl with
        | .while .. | .doWhile .. | .for .. => true
        | _ => false
      modify fun q => { q with table := q.table.insert key.hash ((key, b) :: old), records := max q.records (w.ids.length + 1) }
      later { id := b, next := args.length + 2, scopes := .ofList w.scopes, outward := .ofList w.outward, joins := c.joins.filter fun j => if head then j ≤ n else j < n, own := true } state
      pure b
  finish c (.jump ⟨b, args⟩)
  modify fun q => { q with blocks := q.blocks.modify b fun x => { x with params } }

/-- The same registers, in a block of its own -/
def Cur.split (c : Cur) (handler : Option Nat := none) : M Cur := do
  let b ← fresh
  finish c (.jump ⟨b, []⟩) handler
  return { c with id := b, body := #[], throws := false }

/-! ## Steps -/

def catches : Frame R → Bool
  | .tryCatch .. | .caught .. | .tryFinally .. => true
  | _ => false

variable (strict : Bool)

/-- Where a throw is caught, if it is in this function -/
partial def caughtAt (st : J R) : Option (J R) := match (J.machine strict).step st with
  | .thr _ => none
  | .next st' => match st'.ctl with
    | .thr _ => caughtAt st'
    | _ => some st
  | _ => some st

/-- One instruction that may throw, and where that goes: `raised` with what was thrown. It is the first of its block if it is caught, so that no
value of the block is of use where that goes. -/
def Cur.throwing (c : Cur) (x : Il.Ins) (raised : R → J R) : M (Cur × Option Nat) := do
  match caughtAt strict (raised (.reg c.next)) with
  | none => return ({ c.push x with throws := true }, none)
  | some _ =>
    let c ← if c.body.isEmpty then pure c else c.split
    let h ← fresh
    if let some st := caughtAt strict (raised (.reg c.next)) then
      later { c with id := h, body := #[.take c.next], next := c.next + 1 } st
    return (c.push x, some h)

def Cur.may (c : Cur) (x : Il.Ins) (raised : R → J R) : M Cur := do
  if c.held.isSome then return c.push x      -- the block stays whole, and has where its throws go
  match ← c.throwing strict x raised with
  | (c, none) => return c
  | (c, some h) => c.split (some h)

def canThrow : Op → Bool
  | .host (.plain _) | .host (.closure _) | .truthy | .nullish | .isUndef | .isObject | .step _ | .concat => false
  | _ => true

/-- What is raised where a binding has no value, or may not be written -/
def raisedOf (st : J R) : M (Op × (R → J R)) := match (J.machine strict).step st with
  | .op o [] s => return (o, fun v => (J.machine strict).raise s v)
  | _ => throw "an error of another kind"

/-- The value of a binding, which throws if there is none -/
def Cur.fetch (c : Cur) (at_ : Spot) (x : String) (empty : J R) : M (Cur × Nat) := do
  let d := c.next
  let c := { c with next := d + 1 }
  match at_ with
  | .number n => return (c.push (.const d (.num n)), d)
  | .slot e k i _ true => return (c.push (.envGet d e k i none), d)
  | .slot e k i _ false => do
    let (_, raised) ← raisedOf strict empty
    return (← c.may strict (.envGet d e k i (some x)) raised, d)

def truth (c : Cond R) : Option Bool := match c with
  | .truthy (.lit v) => some (Cond.truthy v).holds
  | .nullish (.lit v) => some (Cond.nullish v).holds
  | .same (.lit a) (.lit b) => some (Cond.same a b).holds
  | _ => none

/-- One step of the machine; nothing if the block is at its end. -/
def step (c : Cur) (st : J R) : M (Option (Cur × J R)) := do
  let m := J.machine strict (V := R)
  let deliver (s : J R) (d : Nat) : J R := m.deliver s (.reg d)
  match m.step st with
  | .next s =>
    -- Ways come together after what may catch.
    let grown := s.stack.length = st.stack.length + 1 && (s.stack.head?.any catches)
    return some ({ c with joins := if grown then st.stack.length :: c.joins else c.joins }, s)
  | .op o args on => do
    let (c, args) ← c.regs args
    let d := c.next
    let c := { c with next := d + 1 }
    match o with
    | .host (.other "what a class extends") => do
      let (c, h) ← c.throwing strict (.op d o args) (m.raise on)
      return some ({ c with held := some h }, deliver on d)
    | .host (.plain "class extending") => do
      let c := c.push (.op d o args)
      let c ← match c.held with
        | some (some h) => c.split (some h)
        | _ => pure c
      return some ({ c with held := none }, deliver on d)
    | .raise .. => do
      let c ← c.may strict (.op d o args) (m.raise on)
      finish c (.ret d)
      return none
    | .host (.closure g) => do
      let [e] := args | throw "a function made in no scope"
      -- A generator function is in a slot of a record of its own, where bronze's runtime looks for its prototype.
      let own := generator g
      let (c, e, d) ← if !own then pure (c, e, d) else do
        let id := (← get).records
        modify fun w => { w with records := id + 1 }
        pure ({ c.push (.envCreate d e 2) with next := d + 2, scopes := c.scopes.insert d (⟨id, [], false, []⟩ :: c.around e) }, d, d + 1)
      let around := c.aroundOf s e (needs g)
      let w ← get
      match w.made.lookup g with
      | some old => if old ≠ around then throw "a function that is made in two kinds of scopes"
      | none => Search.keep { w with made := (g, around) :: w.made }
      let c := c.push (.op d o [e, 1])
      return some (if own then c.push (.envSet e 0 0 d) else c, deliver on d)
    | _ =>
      let c ← if canThrow o then c.may strict (.op d o args) (m.raise on) else pure (c.push (.op d o args))
      return some (c, deliver on d)
  | .test q yes no => do
    if let some b := truth q then return some (c, if b then yes else no)
    let (c, q) ← match q with
      | .truthy a => do let (c, a) ← c.reg a; pure (c, Cond.truthy a)
      | .nullish a => do let (c, a) ← c.reg a; pure (c, Cond.nullish a)
      | .same a b => do
        let (c, a) ← c.reg a
        let (c, b) ← c.reg b
        pure (c, Cond.same a b)
    let y ← fresh
    let n ← fresh
    finish c (.br q ⟨y, []⟩ ⟨n, []⟩)
    let arm (b : Nat) : Cur := { c with id := b, body := #[], throws := false, joins := min yes.stack.length no.stack.length :: c.joins }
    later (arm n) no
    later (arm y) yes
    return none
  | .alloc parent cells s => do
    let .reg p := parent | throw "a scope in none"
    let d := c.next
    let mut c := { c with next := d + 1 }.push (.envCreate d p cells.length)
    let mut names := []
    let mut sure := []
    for ((k, x), i) in cells.zipIdx do
      let name ← nameOf k
      names := (name, x.constant) :: names
      match x.value with
      | some v =>
        sure := name :: sure
        if v ≠ .lit .undef then
          let (c', r) ← c.reg v
          c := c'.push (.envSet d 0 i r)
      | none => c := c.push (.envBlank d 0 i)
    let counts := match s.stack.head? with
      | some (.enterFor ..) => true
      | _ => false
    let id := (← get).records
    modify fun w => { w with records := id + 1 }
    return some ({ c with scopes := c.scopes.insert d (⟨id, names.reverse, counts, sure⟩ :: c.around p), outward := if counts then c.outward.insert d p else c.outward }, deliver s d)
  | .copy a s => do
    let .reg e := a | throw "a copy of no record"
    let some r := (c.around e)[0]? | throw "a copy of a record that is not known"
    if r.names.any fun (x, _) => !r.sure.contains x then throw "a loop's variable that may have no value"
    let some p := c.outward[e]? | throw "a copy of a record that is not a loop's"
    let d := c.next
    let mut c := { c with next := d + 1 }.push (.envCreate d p r.names.length)
    for i in List.range r.names.length do
      c := { (c.push (.envGet c.next e 0 i none)).push (.envSet d 0 i c.next) with next := c.next + 1 }
    let id := (← get).records
    modify fun w => { w with records := id + 1 }
    return some ({ c with scopes := c.scopes.insert d ({ r with id } :: (c.around e).drop 1), outward := c.outward.insert d p }, deliver s d)
  | .find a k on absent => do
    let .reg e := a | throw "a name looked for in no scope"
    match c.find s e (← nameOf k) with
    | some r => return some (c, m.deliver on r)
    | none => return some (c, absent)
  | .get a k on empty => do
    let x ← nameOf k
    let (c, d) ← c.fetch strict (← c.spot s a x) x empty
    return some (c, deliver on d)
  | .set a k v on empty constant => do
    let x ← nameOf k
    let at_ ← c.spot s a x
    let (c, r) ← c.reg v
    let (c, _) ← match at_ with
      | .slot _ _ _ _ false => c.fetch strict at_ x empty
      | _ => pure (c, 0)
    match at_ with
    | .slot e k i false _ => return some (c.push (.envSet e k i r), on)
    | _ => return some (c, constant)
  | .init a k v on => do
    let x ← nameOf k
    let (c, r) ← c.reg v
    match ← c.spot s a x with
    | .slot e k i _ _ => return some ((c.push (.envSet e k i r)).gives a x, on)
    | .number _ => throw "a number that is given a value"
  | .ret v => do
    let (c, r) ← c.reg v
    finish c (.ret r)
    return none
  | .thr v => do
    let (c, r) ← c.reg v
    finish c (.thr r)
    return none
  | _ => throw "something that is not lowered"

/-- Whether a block of its own begins here -/
def Cur.begins (c : Cur) (st : J R) : Bool := match st.ctl with
  | .while .. | .doWhile .. | .for .. => true
  | .thr _ => st.stack.head?.any catches
  | .val _ | .comp _ | .list _ => c.joins.head?.any (st.stack.length ≤ ·)
  | _ => false

partial def block (c : Cur) (st : J R) : M Unit := do
  if !c.own && c.held.isNone && c.begins st then jump c st
  else if let some (c, st) ← step s needs generator strict { c with own := false } st then block c st

partial def blocks : Nat → M Unit
  | 0 => throw "too much of it"
  | n + 1 => do
    let w ← get
    match w.todo with
    | [] => return
    | (c, st) :: rest =>
      Search.keep { w with todo := rest }
      block s needs generator strict c st
      blocks n
end

structure Lowered where
  fn : Fn
  code : Il.Func
  made : List (Nat × Around)              -- what is said of the scopes around those it makes
  stops : Std.HashMap Nat (J Unit)        -- where the source is at each block that is entered from more than one place

/-- A function whose call starts another, its body, with what it is given: that is made in the scope this one was made in, or in its own, which
binds nothing, if it is the top level. -/
def starting (s : Around) (needs : Nat → List String) (f : Fn) : Option Lowered := match f.body with
  | [.ret (some (.opr (.host (.other how)) (.func body :: args)))] =>
    if !how.startsWith "start " then none else
    let n := f.params.length
    let given := (if args.length > n then [2] else []) ++ (List.range n).map (· + 3)
    let code : Array Il.Ins := #[.op (n + 3) (.host (.closure body)) [0, 1], .op (n + 4) (.host (.other how)) ((n + 3) :: given)]
    some ⟨f, ⟨true, List.range (n + 3), n + 5, #[⟨[], code, .ret (n + 4), none⟩]⟩, [(body, if s.inside then s else ⟨true, [], needs body, none, none⟩)], {}⟩
  | _ => none

/-- The function lowered. `needs` are the names a function has from around it, those of the functions in it too, and `generator` says which
functions start a generator. The top level and its body (`isTop`) are given no scope. -/
def lower (s : Around) (isTop : Bool) (needs : Nat → List String) (generator : Nat → Bool) (f : Fn) : Except String Lowered :=
  if let some l := starting s needs f then .ok l else
  let n := f.params.length
  let st : J R := J.start f (.reg (if isTop then n + 3 else 0)) (entryOf f (.reg 2) ((List.range n).map fun i => .reg (i + 3)))
  let first : Cur := { id := 0, body := if isTop then #[.const (n + 3) .undef] else #[], next := n + 4, scopes := {}, joins := [] }
  match (blocks s needs generator f.strict 100000).run { blocks := #[default], todo := [(first, st)] } with
  | (.ok (), w) =>
    let stops := w.table.fold (init := {}) fun m _ ks => ks.foldl (init := m) fun m (k, b) => m.insert b (k.state.map fun _ => ())
    .ok ⟨f, ⟨true, List.range (n + 3), w.values, w.blocks⟩, w.made, stops⟩
  | (.error why, _) => .error why

/-! ## A program -/

/-- The names each function has from around it, for itself and for those in it -/
partial def needsOf (p : Read.Program) : Std.HashMap Nat (List String) :=
  let inside : Std.HashMap Nat (List Nat) := p.ones.fold (init := {}) fun m i o => match o.maker with
    | some f => m.insert f (i :: m.getD f [])
    | none => m
  let rec go (i : Nat) (out : Std.HashMap Nat (List String)) : Std.HashMap Nat (List String) :=
    let children := inside.getD i []
    let out := children.foldl (fun out k => go k out) out
    let own := match p.ones[i]? with
      | some ⟨_, _, _, _, .ok f, _, _, _, _, _, _⟩ => Read.freeNames f
      | _ => []
    out.insert i (children.foldl (fun all k => all ++ out.getD k []) own).eraseDups
  p.ones.fold (init := {}) fun out i o => if o.maker.isNone then go i out else out

/-- Whether a call of the function starts a generator, which gets the function's prototype -/
def _root_.Js.Read.Program.generator (p : Read.Program) (g : Nat) : Bool := match p.ones[g]? with
  | none => false
  | some o => match o.code with
    | .ok c => c.all.any (·.adopts)
    | .error _ => false

/-- The function and all in it, lowered, and why those are not that could not be -/
partial def tree (p : Read.Program) (needs : Std.HashMap Nat (List String)) (i : Nat) (s : Around) :
    Std.HashMap Nat (Around × Except String Lowered) :=
  go [(i, s)] {}
where
  go : List (Nat × Around) → Std.HashMap Nat (Around × Except String Lowered) → Std.HashMap Nat (Around × Except String Lowered)
    | [], out => out
    | (i, s) :: rest, out =>
      if out.contains i then go rest out else
      match ((p.ones[i]?).map (·.fn)).getD (.error "no function") with
      | .error why => go rest (out.insert i (s, .error why))
      | .ok f => match lower s (p.isTop i) (needs.getD · []) p.generator f with
        | .error why => go rest (out.insert i (s, .error s!"not lowered: {why}"))
        | .ok l => go (l.made ++ rest) (out.insert i (s, .ok l))

end Js.Simple

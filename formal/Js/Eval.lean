/-
What ECMA-262 has a function's body do: Evaluation of expressions (13) and
statements (14), environment records (9.1) and the entry of a function
(10.2.11). `fuel` bounds the depth of the evaluation, and `none` is one that
goes on past it; what a program does is what it does with enough.
-/
import Js.Syntax
namespace Js

/-- A declarative environment record (9.1.1.1): the one around it, `undef` for
none, and its bindings. -/
structure Rec where
  parent : Value
  cells : List (Key × Cell Value)
  deriving Inhabited, Repr

/-- The records there are, and the host's world. -/
structure State (W : Type) where
  records : Array Rec
  world : W

def cellOf {V : Type} (cells : List (Key × Cell V)) (k : Key) : Option (Cell V) :=
  match cells with
  | [] => none
  | (k', c) :: rest => if k' = k then some c else cellOf rest k

def putCell {V : Type} (cells : List (Key × Cell V)) (k : Key) (v : V) : List (Key × Cell V) :=
  match cells with
  | [] => []
  | (k', c) :: rest => if k' = k then (k', { c with value := some v }) :: rest else (k', c) :: putCell rest k v

section
variable {W : Type}

/-- 9.1.2.1 GetIdentifierReference: the innermost record from `env` out that has
the name. There are no more records to look in than there are records. -/
def resolveIn (records : Array Rec) (k : Key) : Nat → Value → Option Nat
  | 0, _ => none
  | n + 1, .record a => match records[a]? with
    | some r => if (cellOf r.cells k).isSome then some a else resolveIn records k n r.parent
    | none => none
  | _, _ => none

def State.resolve (s : State W) (env : Value) (x : String) : Option Nat :=
  resolveIn s.records (.name x) s.records.size env

def State.cell (s : State W) (a : Nat) (k : Key) : Option (Cell Value) :=
  s.records[a]?.bind fun r => cellOf r.cells k

def State.put (s : State W) (a : Nat) (k : Key) (v : Value) : State W :=
  { s with records := s.records.modify a fun r => { r with cells := putCell r.cells k v } }

/-- 9.1.2.2 NewDeclarativeEnvironment, with its bindings created -/
def newRecord (parent : Value) (cells : List (Key × Cell Value)) : M (State W) Value := fun s =>
  some (.ok (.record s.records.size), { s with records := s.records.push ⟨parent, cells⟩ })

/-- 9.1.1.1.4 InitializeBinding, in the record `env` -/
def initBinding (env : Value) (x : String) (v : Value) : M (State W) Unit := fun s =>
  match env with
  | .record a => some (.ok (), s.put a (.name x) v)
  | _ => some (.ok (), s)

/-- A host whose steps leave the program's records as they are. -/
def Host.lift (h : Host W) : Host (State W) where
  toPrimitive v hint s := (h.toPrimitive v hint s.world).map fun (r, w) => (r, { s with world := w })
  primitive v hint s r s' e := by
    cases e' : h.toPrimitive v hint s.world with
    | none => simp [e'] at e
    | some p => obtain ⟨q, w⟩ := p; simp [e'] at e; exact h.primitive v hint _ r w (by rw [e', e.1])
  error k m s := let (e, w) := h.error k m s.world; (e, { s with world := w })
  instanceOf a b s := (h.instanceOf a b s.world).map fun (r, w) => (r, { s with world := w })
  has a b s := (h.has a b s.world).map fun (r, w) => (r, { s with world := w })
  perform op args s := (h.perform op args s.world).map fun (r, w) => (r, { s with world := w })

def uninitializedMessage (x : String) : String :=
  if x = "%this" then "Must call super constructor in derived class before accessing 'this' or returning from derived constructor"
  else "Cannot access '" ++ x ++ "' before initialization"
def constantMessage (_ : String) : String := "Assignment to constant variable."

/-- What a statement completes with (6.2.4), a throw apart. -/
inductive Comp where
  | normal
  | brk (l : Option String)
  | cont (l : Option String)
  | ret (v : Value)
  deriving DecidableEq, Repr

/-- What the evaluation takes from around the function: the host, and whether the code is strict. -/
structure Ctx (W : Type) where
  host : Host (State W)
  strict : Bool

/-- 6.2.5.5 GetValue of a name's reference -/
def getValue (c : Ctx W) (ref : Option Nat) (x : String) : M (State W) Value := fun s =>
  match ref with
  | none => perform c.host (.host (.global x)) [] s
  | some a => match s.cell a (.name x) with
    | some ⟨some v, _⟩ => some (.ok v, s)
    | _ => fail c.host .reference (uninitializedMessage x) s

/-- 6.2.5.6 PutValue to a name's reference, and the value -/
def putValue (c : Ctx W) (ref : Option Nat) (x : String) (v : Value) : M (State W) Unit := fun s =>
  match ref with
  | none => match perform c.host (.host (.setGlobal x c.strict)) [v] s with
    | none => none
    | some (.ok _, s) => some (.ok (), s)
    | some (.thr e, s) => some (.thr e, s)
  | some a => match s.cell a (.name x) with
    | some ⟨some _, constant⟩ =>
      if constant then fail c.host .type (constantMessage x) s else some (.ok (), s.put a (.name x) v)
    | _ => fail c.host .reference (uninitializedMessage x) s

/-- Bindings that have no value yet; whether each is constant -/
def blankCells (names : List (String × Bool)) : List (Key × Cell Value) := names.map fun (x, constant) => (.name x, ⟨none, constant⟩)

/-- Whether the right operand of `&&`, `||` or `??` is evaluated (13.13) -/
def goesOn (k : LogicOp) (v : Value) : Bool :=
  match k with
  | .and => toBoolean v
  | .or => !(toBoolean v)
  | .nullish => isNullish v

def resolve (env : Value) (x : String) : M (State W) (Option Nat) := fun s => some (.ok (s.resolve env x), s)

mutual
/-- Evaluation of an expression, and GetValue of what it gives -/
def evalExpr (c : Ctx W) (env : Value) : Nat → Expr → M (State W) Value
  | 0, _ => fun _ => none
  | _ + 1, .lit v => pure v
  | _ + 1, .ident x => do                                       -- 13.1.3
    let ref ← resolve env x
    getValue c ref x
  | _ + 1, .typeofName x => do                                  -- 13.5.3.1
    let ref ← resolve env x
    match ref with
    | none => do
      let v ← perform c.host (.host (.typeofGlobal x)) []
      perform c.host (.un .typeOf) [v]
    | some _ => do
      let v ← getValue c ref x
      perform c.host (.un .typeOf) [v]
  | _ + 1, .func i => perform c.host (.host (.closure i)) [env]
  | n + 1, .opr op args => do
    let vs ← evalArgs c env n args
    perform c.host op vs
  | n + 1, .logic k a b => do                                   -- 13.13.1
    let l ← evalExpr c env n a
    if goesOn k l then evalExpr c env n b else pure l
  | n + 1, .cond e a b => do                                    -- 13.14.1
    let v ← evalExpr c env n e
    if toBoolean v then evalExpr c env n a else evalExpr c env n b
  | n + 1, .seq a b => do                                       -- 13.16.1
    let _ ← evalExpr c env n a
    evalExpr c env n b
  | n + 1, .assign x e => do                                    -- 13.15.2, `=`
    let ref ← resolve env x
    let v ← evalExpr c env n e
    putValue c ref x v
    pure v
  | n + 1, .assignOp op x e => do                               -- 13.15.2, `op=`
    let ref ← resolve env x
    let l ← getValue c ref x
    let r ← evalExpr c env n e
    let v ← perform c.host (.bin op) [l, r]
    putValue c ref x v
    pure v
  | n + 1, .assignLogic k x e => do                             -- 13.15.2, `&&=`, `||=`, `??=`
    let ref ← resolve env x
    let l ← getValue c ref x
    if goesOn k l then do
      let v ← evalExpr c env n e
      putValue c ref x v
      pure v
    else pure l
  | _ + 1, .update up isPrefix x => do                          -- 13.4
    let ref ← resolve env x
    let l ← getValue c ref x
    let old ← perform c.host .toNumeric [l]
    let v ← perform c.host (.step up) [old]
    putValue c ref x v
    pure (if isPrefix then v else old)
  | n + 1, .steps ss g => evalSteps c env n [] ss g
  | n + 1, .scope names e => do
    let inner ← newRecord env (blankCells names)
    evalExpr c inner n e
  | n + 1, .init x e => do
    let v ← evalExpr c env n e
    let ref ← resolve env x
    match ref with
    | some a => do
      initBinding (.record a) x v
      pure v
    | none => pure v
  | n + 1, .throw e => do
    let v ← evalExpr c env n e
    M.throw v
  | n + 1, .caught e x handler => fun s =>
    match evalExpr c env n e s with
    | some (.thr v, s) => (do
        let inner ← newRecord env [(.name x, ⟨some v, false⟩)]
        evalExpr c inner n handler) s
    | r => r

/-- Each step in turn; `vs` is the values of those before. -/
def evalSteps (c : Ctx W) (env : Value) : Nat → List Value → List Step → Nat → M (State W) Value
  | 0, _, _, _ => fun _ => none
  | _ + 1, vs, [], g => pure (pick vs g)
  | n + 1, vs, .eval e :: rest, g => do
    let v ← evalExpr c env n e
    evalSteps c env n (vs ++ [v]) rest g
  | n + 1, vs, .op o args :: rest, g => do
    let v ← perform c.host o (args.map (pick vs))
    evalSteps c env n (vs ++ [v]) rest g
  | n + 1, vs, .only q want g' :: rest, g =>
    if (q.map (pick vs)).holds = want then evalSteps c env n vs rest g else pure (pick vs g')

/-- 13.3.8.1 ArgumentListEvaluation: each in turn -/
def evalArgs (c : Ctx W) (env : Value) : Nat → List Expr → M (State W) (List Value)
  | 0, _ => fun _ => none
  | _ + 1, [] => pure []
  | n + 1, e :: rest => do
    let v ← evalExpr c env n e
    let vs ← evalArgs c env n rest
    pure (v :: vs)
end

/-- The bindings BlockDeclarationInstantiation makes (14.2.3): none has a value yet. -/
def lexicalCells (body : List Stmt) : List (Key × Cell Value) := blankCells (lexical body)

/-- 14.7.1.1 LoopContinues -/
def loopContinues (labels : List String) : Comp → Bool
  | .normal | .cont none => true
  | .cont (some l) => labels.contains l
  | _ => false

/-- What a loop or a `switch` completes with, whose body completed so (14.1.1 LabelledEvaluation) -/
def afterBreak : Comp → Comp
  | .brk none => .normal
  | c => c

/-- CreatePerIterationEnvironment (14.7.4.4): the `let`s of a `for`'s head anew, with the values they have -/
def copyRecord (lets : Bool) (env : Value) : M (State W) Value := fun s =>
  if lets then match env with
    | .record a => match s.records[a]? with
      | some r => newRecord r.parent r.cells s
      | none => some (.ok env, s)
    | _ => some (.ok env, s)
  else some (.ok env, s)

/-- Whether a `for`'s head declares a `let`. -/
def hasLets (init : List Stmt) : Bool := (lexical init).any fun (_, constant) => !constant

def bodies : List (Option Expr × List Stmt) → List Stmt
  | [] => []
  | (_, body) :: rest => body ++ bodies rest

/-- The clauses from the `default` on. -/
def fromDefault : List (Option Expr × List Stmt) → List (Option Expr × List Stmt)
  | [] => []
  | (none, body) :: rest => (none, body) :: rest
  | (some _, _) :: rest => fromDefault rest

mutual
/-- Evaluation of a statement; `labels` are the labels right before it. -/
def evalStmt (c : Ctx W) (env : Value) : Nat → List String → Stmt → M (State W) Comp
  | 0, _, _ => fun _ => none
  | n + 1, _, .expr e => do                                     -- 14.5.1
    let _ ← evalExpr c env n e
    pure .normal
  | n + 1, _, .let x e => do                                    -- 14.3.1.2
    let v ← match e with
      | some e => evalExpr c env n e
      | none => pure .undef
    initBinding env x v
    pure .normal
  | n + 1, _, .const x e => do
    let v ← evalExpr c env n e
    initBinding env x v
    pure .normal
  | _ + 1, _, .declare .. => pure .normal
  | _ + 1, _, .var _ none => pure .normal                       -- 14.3.2.1
  | n + 1, _, .var x (some e) => do
    let ref ← resolve env x
    let v ← evalExpr c env n e
    putValue c ref x v
    pure .normal
  | n + 1, _, .block body => evalBlock c env n body             -- 14.2.2
  | n + 1, _, .ite e a b => do                                  -- 14.6.2
    let v ← evalExpr c env n e
    if toBoolean v then evalBlock c env n a else evalBlock c env n b
  | n + 1, labels, .while e body => do                          -- 14.7.3.2
    let r ← evalWhile c env n labels e body
    pure (afterBreak r)
  | n + 1, labels, .doWhile body e => do                        -- 14.7.2.2
    let r ← evalDo c env n labels e body
    pure (afterBreak r)
  | n + 1, labels, .for init e u body => do                     -- 14.7.4.2
    let inner ← newRecord env (lexicalCells init)
    let _ ← evalList c inner n init
    let first ← copyRecord (hasLets init) inner
    let r ← evalFor c first n labels (hasLets init) e u body
    pure (afterBreak r)
  | _ + 1, _, .brk l => pure (.brk l)                           -- 14.9.2
  | _ + 1, _, .cont l => pure (.cont l)                         -- 14.8.2
  | _ + 1, _, .ret none => pure (.ret .undef)                   -- 14.10.1
  | n + 1, _, .ret (some e) => do
    let v ← evalExpr c env n e
    pure (.ret v)
  | n + 1, _, .throw e => do                                    -- 14.14.1
    let v ← evalExpr c env n e
    M.throw v
  | n + 1, labels, .labeled l s => do                           -- 14.13.4
    let r ← evalStmt c env n (l :: labels) s
    pure (if r = .brk (some l) then .normal else r)
  | n + 1, _, .tryCatch body x handler => fun s =>              -- 14.15.3
    match evalBlock c env n body s with
    | some (.thr v, s) => (do                                   -- 14.15.2 CatchClauseEvaluation
        let inner ← match x with
          | some x => newRecord env [(.name x, ⟨some v, false⟩)]
          | none => pure env
        evalBlock c inner n handler) s
    | r => r
  | n + 1, _, .tryFinally body final => fun s =>
    match evalBlock c env n body s with
    | none => none
    | some (r, s) => match evalBlock c env n final s with
      | some (.ok .normal, s) => some (r, s)
      | f => f
  | n + 1, _, .switch e cases => do                             -- 14.12.4
    let v ← evalExpr c env n e
    let inner ← newRecord env (lexicalCells (bodies cases))
    let found ← evalCases c inner n v cases
    let r ← evalList c inner n (bodies (found.getD (fromDefault cases)))
    pure (afterBreak r)

/-- A block: its declarations in a record of their own, and its statements -/
def evalBlock (c : Ctx W) (env : Value) : Nat → List Stmt → M (State W) Comp
  | 0, _ => fun _ => none
  | n + 1, body => do
    let inner ← newRecord env (lexicalCells body)
    evalList c inner n body

/-- A StatementList: up to the first that does not complete normally -/
def evalList (c : Ctx W) (env : Value) : Nat → List Stmt → M (State W) Comp
  | 0, _ => fun _ => none
  | _ + 1, [] => pure .normal
  | n + 1, s :: rest => do
    let r ← evalStmt c env n [] s
    if r = .normal then evalList c env n rest else pure r

def evalWhile (c : Ctx W) (env : Value) : Nat → List String → Expr → List Stmt → M (State W) Comp
  | 0, _, _, _ => fun _ => none
  | n + 1, labels, e, body => do
    let v ← evalExpr c env n e
    if toBoolean v then do
      let r ← evalBlock c env n body
      if loopContinues labels r then evalWhile c env n labels e body else pure r
    else pure .normal

def evalDo (c : Ctx W) (env : Value) : Nat → List String → Expr → List Stmt → M (State W) Comp
  | 0, _, _, _ => fun _ => none
  | n + 1, labels, e, body => do
    let r ← evalBlock c env n body
    if loopContinues labels r then do
      let v ← evalExpr c env n e
      if toBoolean v then evalDo c env n labels e body else pure .normal
    else pure r

/-- 14.7.4.3 ForBodyEvaluation, from its step 3, in the record of this pass -/
def evalFor (c : Ctx W) (env : Value) : Nat → List String → Bool → Option Expr → Option Expr → List Stmt → M (State W) Comp
  | 0, _, _, _, _, _ => fun _ => none
  | n + 1, labels, lets, e, u, body => do
    let v ← match e with
      | some e => evalExpr c env n e
      | none => pure (.bool true)
    if toBoolean v then do
      let r ← evalBlock c env n body
      if loopContinues labels r then do
        let next ← copyRecord lets env
        let _ ← match u with
          | some u => evalExpr c next n u
          | none => pure .undef
        evalFor c next n labels lets e u body
      else pure r
    else pure .normal

/-- 14.12.2 CaseBlockEvaluation: the clauses from the first whose expression is
the value, asked in order; none if there is no such clause. -/
def evalCases (c : Ctx W) (env : Value) : Nat → Value → List (Option Expr × List Stmt) →
    M (State W) (Option (List (Option Expr × List Stmt)))
  | 0, _, _ => fun _ => none
  | _ + 1, _, [] => pure none
  | n + 1, v, (none, _) :: rest => evalCases c env n v rest
  | n + 1, v, (some e, body) :: rest => do
    let t ← evalExpr c env n e
    if strictEqual v t then pure (some ((some e, body) :: rest)) else evalCases c env n v rest
end

/-- The bindings of a function's parameters, the last of a name first, its `var`s and `this` (10.2.11) -/
def entryCells (f : Fn) (this : Value) (args : List Value) : List (Key × Cell Value) :=
  (f.params.zipIdx.map fun (x, i) => (Key.name x, (⟨some (args[i]?.getD .undef), false⟩ : Cell Value))).reverse ++
    ((.name "this", ⟨some this, true⟩) ::
      (((varsOf f.body).filter fun x => !f.params.contains x).map fun x => (.name x, ⟨some .undef, false⟩)))

/-- 10.2.1.4 OrdinaryCallEvaluateBody, of a function made in the record `scope` -/
def evalCall (h : Host (State W)) (f : Fn) (scope this : Value) (args : List Value) (n : Nat) : M (State W) Value := do
  let c : Ctx W := ⟨h, f.strict⟩
  let env ← newRecord scope (entryCells f this args)
  let r ← evalBlock c env n f.body
  match r with
  | .ret v => pure v
  | _ => pure .undef

end
end Js

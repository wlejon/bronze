/-
Machines that run a function one step at a time, for any kind of value `V` that
has the language's values in it. A machine does nothing itself: at each step it
makes one request (`Req`) of whoever runs it, and says how it goes on. So one
machine serves for running (`V` is `Value`) and for reasoning (`V` is a term
that stands for a value).

`J` is the machine of the source: the evaluator of Eval.lean with what is left
to do written down as a stack of frames. `JsMachine.lean` shows it is the same.
-/
import Js.Eval
namespace Js

/-- What a machine asks for. A state after which a value is delivered is
followed by that value. -/
inductive Req (V S : Type) where
  | next (s : S)
  | op (o : Op) (args : List V) (s : S)                    -- its value is delivered to `s`, or raised in it
  | test (c : Cond V) (yes no : S)
  | alloc (parent : V) (cells : List (Key × Cell V)) (s : S)  -- a new record is delivered
  | copy (record : V) (s : S)                              -- a new record like it is delivered
  | find (record : V) (k : Key) (s absent : S)             -- the record from there out that has `k` is delivered
  | parent (record : V) (s : S)                            -- the record around it is delivered
  | get (record : V) (k : Key) (s empty : S)               -- the binding's value is delivered
  | set (record : V) (k : Key) (v : V) (s empty constant : S)
  | init (record : V) (k : Key) (v : V) (s : S)
  | blank (record : V) (k : Key) (s : S)                   -- the binding is one that has no value yet
  | ret (v : V)
  | thr (v : V)
  | stuck

structure Machine (V S : Type) where
  step : S → Req V S
  deliver : S → V → S
  raise : S → V → S

inductive CompV (V : Type) where
  | normal
  | brk (l : Option String)
  | cont (l : Option String)
  | ret (v : V)
  deriving DecidableEq

/-- What is done with a name's reference once it is resolved. -/
inductive RefUse where
  | read
  | typeOf
  | assign (e : Expr)
  | op (op : BinOp) (e : Expr)
  | logic (k : LogicOp) (e : Expr)
  | update (up isPrefix : Bool)
  deriving BEq

inductive Frame (V : Type) where
  -- waiting for an expression's value
  | args (op : Op) (done : List V) (rest : List Expr)      -- `done` is the last first
  | logic (k : LogicOp) (b : Expr)
  | cond (a b : Expr)
  | seq (b : Expr)
  | ref (u : RefUse) (x : String)
  | put (at_ : Option V) (x : String) (gives : Option V)
  | putDone (v : V)
  | opRight (op : BinOp) (at_ : Option V) (x : String) (e : Expr)
  | opDo (op : BinOp) (at_ : Option V) (x : String) (old : V)
  | logicPut (k : LogicOp) (at_ : Option V) (x : String) (e : Expr)
  | updNumeric (up isPrefix : Bool) (at_ : Option V) (x : String)
  | updStep (up isPrefix : Bool) (at_ : Option V) (x : String)
  | updPut (isPrefix : Bool) (at_ : Option V) (x : String) (old : V)
  | steps (vs : List V) (rest : List Step) (gives : Nat)   -- `vs` is the values of the steps before
  | initName (x : String)
  | initAt (x : String) (v : V)                            -- for the record that has `x`
  | enterExpr (e : Expr)                                   -- for a record
  | caught (env : V) (x : String) (handler : Expr)
  -- waiting for an expression of a statement
  | exprDone
  | decl (x : String)
  | ite (a b : List Stmt)
  | ret
  | throw
  | whileTest (labels : List String) (e : Expr) (body : List Stmt)
  | doTest (labels : List String) (e : Expr) (body : List Stmt)
  | forTest (labels : List String) (lets : Bool) (e u : Option Expr) (body : List Stmt)
  | forUpdate (labels : List String) (lets : Bool) (e u : Option Expr) (body : List Stmt)
  | switchValue (cases : List (Option Expr × List Stmt))
  | caseTest (v : V) (here : List (Option Expr × List Stmt)) (all : List (Option Expr × List Stmt))
  -- waiting for a record
  | enterCall (body : List Stmt)
  | enterBlock (body : List Stmt)
  | enterCatch (handler : List Stmt)
  | enterFor (labels : List String) (init : List Stmt) (e u : Option Expr) (body : List Stmt)
  | enterPass (labels : List String) (lets : Bool) (e u : Option Expr) (body : List Stmt)
  | enterNext (labels : List String) (lets : Bool) (e u : Option Expr) (body : List Stmt)
  | enterSwitch (v : V) (cases : List (Option Expr × List Stmt))
  -- waiting for a statement
  | leave (env : V)
  | list (rest : List Stmt)
  | breakable
  | labeled (l : String)
  | whileBody (labels : List String) (e : Expr) (body : List Stmt)
  | doBody (labels : List String) (e : Expr) (body : List Stmt)
  | forInit (labels : List String) (lets : Bool) (e u : Option Expr) (body : List Stmt)
  | forBody (labels : List String) (lets : Bool) (e u : Option Expr) (body : List Stmt)
  | tryCatch (env : V) (x : Option String) (handler : List Stmt)
  | tryFinally (env : V) (final : List Stmt)
  | finallyComp (c : CompV V)
  | finallyThrow (v : V)

inductive Ctl (V : Type) where
  | expr (e : Expr)
  | args (op : Op) (args : List Expr)
  | steps (vs : List V) (rest : List Step) (gives : Nat)
  | val (v : V)
  | thr (v : V)
  | raise (k : ErrorKind) (message : String)
  | unbound (u : RefUse) (x : String)      -- no record has the name
  | stmt (labels : List String) (s : Stmt)
  | block (body : List Stmt)
  | list (body : List Stmt)
  | comp (c : CompV V)
  | while (labels : List String) (e : Expr) (body : List Stmt)
  | doWhile (labels : List String) (e : Expr) (body : List Stmt)
  | for (labels : List String) (lets : Bool) (e u : Option Expr) (body : List Stmt)
  | cases (v : V) (rest all : List (Option Expr × List Stmt))
  | begin (body : List Stmt) (cells : List (Key × Cell V))

structure J (V : Type) where
  ctl : Ctl V
  env : V
  stack : List (Frame V)

section
variable {V : Type} [Lit V]

def liftCells (cells : List (Key × Cell Value)) : List (Key × Cell V) :=
  cells.map fun (k, c) => (k, ⟨c.value.map lit, c.constant⟩)

namespace J
variable (strict : Bool) (env : V) (K : List (Frame V))

/-- Evaluates the operands that are left, and then does the operation. -/
def operands (op : Op) (done : List V) : List Expr → Req V (J V)
  | [] => .op op done.reverse ⟨.val (lit .undef), env, K⟩
  | e :: rest => .next ⟨.expr e, env, .args op done rest :: K⟩

/-- GetValue of a reference -/
def read (ref : Option V) (x : String) : Req V (J V) :=
  match ref with
  | none => .op (.host (.global x)) [] ⟨.val (lit .undef), env, K⟩
  | some a => .get a (.name x) ⟨.val (lit .undef), env, K⟩ ⟨.raise .reference (uninitializedMessage x), env, K⟩

def useRef (ref : Option V) (x : String) : RefUse → Req V (J V)
  | .read => read env K ref x
  | .typeOf => match ref with
    | none => .op (.host (.typeofGlobal x)) [] ⟨.val (lit .undef), env, .args (.un .typeOf) [] [] :: K⟩
    | some a => read env (.args (.un .typeOf) [] [] :: K) (some a) x
  | .assign e => .next ⟨.expr e, env, .put ref x none :: K⟩
  | .op op e => read env (.opRight op ref x e :: K) ref x
  | .logic k e => read env (.logicPut k ref x e :: K) ref x
  | .update up isPrefix => read env (.updNumeric up isPrefix ref x :: K) ref x

def resolve (x : String) (u : RefUse) : Req V (J V) :=
  .find env (.name x) ⟨.val (lit .undef), env, .ref u x :: K⟩ ⟨.unbound u x, env, K⟩

def testLogic (k : LogicOp) (v : V) (yes no : J V) : Req V (J V) :=
  match k with
  | .and => .test (.truthy v) yes no
  | .or => .test (.truthy v) no yes
  | .nullish => .test (.nullish v) yes no

def expr : Expr → Req V (J V)
  | .lit v => .next ⟨.val (lit v), env, K⟩
  | .ident x => resolve env K x .read
  | .typeofName x => resolve env K x .typeOf
  | .func i => .op (.host (.closure i)) [env] ⟨.val (lit .undef), env, K⟩
  | .opr op args => .next ⟨.args op args, env, K⟩
  | .logic k a b => .next ⟨.expr a, env, .logic k b :: K⟩
  | .cond c a b => .next ⟨.expr c, env, .cond a b :: K⟩
  | .seq a b => .next ⟨.expr a, env, .seq b :: K⟩
  | .assign x e => resolve env K x (.assign e)
  | .assignOp op x e => resolve env K x (.op op e)
  | .assignLogic k x e => resolve env K x (.logic k e)
  | .update up isPrefix x => resolve env K x (.update up isPrefix)
  | .steps ss g => .next ⟨.steps [] ss g, env, K⟩
  | .scope names e => .alloc env (liftCells (blankCells names)) ⟨.val (lit .undef), env, .enterExpr e :: K⟩
  | .init x e => .next ⟨.expr e, env, .initName x :: K⟩
  | .throw e => .next ⟨.expr e, env, .throw :: K⟩
  | .caught e x handler => .next ⟨.expr e, env, .caught env x handler :: K⟩

/-- The steps that are left, after those whose values are `vs` -/
def steps (vs : List V) (gives : Nat) : List Step → Req V (J V)
  | [] => .next ⟨.val (pick vs gives), env, K⟩
  | .eval e :: rest => .next ⟨.expr e, env, .steps vs rest gives :: K⟩
  | .op o args :: rest => .op o (args.map (pick vs)) ⟨.val (lit .undef), env, .steps vs rest gives :: K⟩
  | .only c want g :: rest =>
    let on : J V := ⟨.steps vs rest gives, env, K⟩
    let ends : J V := ⟨.val (pick vs g), env, K⟩
    .test (c.map (pick vs)) (if want then on else ends) (if want then ends else on)

/-- PutValue of `v` to a reference; the state after is given a value. -/
def put (ref : Option V) (x : String) (v : V) (gives : V) : Req V (J V) :=
  match ref with
  | none => .op (.host (.setGlobal x strict)) [v] ⟨.val (lit .undef), env, .putDone gives :: K⟩
  | some a => .set a (.name x) v ⟨.val gives, env, K⟩ ⟨.raise .reference (uninitializedMessage x), env, K⟩
      ⟨.raise .type (constantMessage x), env, K⟩

/-- A value, for the frame that waits for it -/
def value (v : V) : Frame V → Req V (J V)
  | .args op done rest => operands env K op (v :: done) rest
  | .logic k b => testLogic k v ⟨.expr b, env, K⟩ ⟨.val v, env, K⟩
  | .cond a b => .test (.truthy v) ⟨.expr a, env, K⟩ ⟨.expr b, env, K⟩
  | .seq b => .next ⟨.expr b, env, K⟩
  | .ref u x => useRef env K (some v) x u
  | .put ref x gives => put strict env K ref x v (gives.getD v)
  | .putDone g => .next ⟨.val g, env, K⟩
  | .opRight op ref x e => .next ⟨.expr e, env, .opDo op ref x v :: K⟩
  | .opDo op ref x old => .op (.bin op) [old, v] ⟨.val (lit .undef), env, .put ref x none :: K⟩
  | .logicPut k ref x e => testLogic k v ⟨.expr e, env, .put ref x none :: K⟩ ⟨.val v, env, K⟩
  | .updNumeric up isPrefix ref x => .op .toNumeric [v] ⟨.val (lit .undef), env, .updStep up isPrefix ref x :: K⟩
  | .updStep up isPrefix ref x => .op (.step up) [v] ⟨.val (lit .undef), env, .updPut isPrefix ref x v :: K⟩
  | .updPut isPrefix ref x old => put strict env K ref x v (if isPrefix then v else old)
  | .steps vs rest g => .next ⟨.steps (vs ++ [v]) rest g, env, K⟩
  | .initName x => .find env (.name x) ⟨.val (lit .undef), env, .initAt x v :: K⟩ ⟨.val v, env, K⟩
  | .initAt x v' => .init v (.name x) v' ⟨.val v', env, K⟩
  | .enterExpr e => .next ⟨.expr e, v, .leave env :: K⟩
  | .leave env' => .next ⟨.val v, env', K⟩
  | .caught _ _ _ => .next ⟨.val v, env, K⟩
  | .exprDone => .next ⟨.comp .normal, env, K⟩
  | .decl x => .init env (.name x) v ⟨.comp .normal, env, K⟩
  | .ite a b => .test (.truthy v) ⟨.block a, env, K⟩ ⟨.block b, env, K⟩
  | .ret => .next ⟨.comp (.ret v), env, K⟩
  | .throw => .next ⟨.thr v, env, K⟩
  | .whileTest labels e body => .test (.truthy v) ⟨.block body, env, .whileBody labels e body :: K⟩ ⟨.comp .normal, env, K⟩
  | .doTest labels e body => .test (.truthy v) ⟨.doWhile labels e body, env, K⟩ ⟨.comp .normal, env, K⟩
  | .forTest labels lets e u body =>
    .test (.truthy v) ⟨.block body, env, .forBody labels lets e u body :: K⟩ ⟨.comp .normal, env, K⟩
  | .forUpdate labels lets e u body => .next ⟨.for labels lets e u body, env, K⟩
  | .switchValue cases => .alloc env (liftCells (lexicalCells (bodies cases))) ⟨.val (lit .undef), env, .enterSwitch v cases :: K⟩
  | .caseTest w here all => .test (.same w v) ⟨.list (bodies here), env, K⟩ ⟨.cases w here.tail all, env, K⟩
  | .enterCall body => .next ⟨.block body, v, K⟩
  | .enterBlock body => .next ⟨.list body, v, .leave env :: K⟩
  | .enterCatch handler => .next ⟨.block handler, v, .leave env :: K⟩
  | .enterFor labels init e u body => .next ⟨.list init, v, .forInit labels (hasLets init) e u body :: .leave env :: K⟩
  | .enterPass labels lets e u body => .next ⟨.for labels lets e u body, v, K⟩
  | .enterNext labels lets e u body => match u with
    | some u' => .next ⟨.expr u', v, .forUpdate labels lets e u body :: K⟩
    | none => .next ⟨.for labels lets e u body, v, K⟩
  | .enterSwitch w cases => .next ⟨.cases w cases cases, v, .leave env :: K⟩
  | _ => .stuck

/-- A record like the one of this pass of a `for`, or that one -/
def pass (lets : Bool) (f : Frame V) : Req V (J V) :=
  if lets then .copy env ⟨.val (lit .undef), env, f :: K⟩ else .next ⟨.val env, env, f :: K⟩

def afterBreak : CompV V → CompV V
  | .brk none => .normal
  | c => c

def loopContinues (labels : List String) : CompV V → Bool
  | .normal | .cont none => true
  | .cont (some l) => labels.contains l
  | _ => false

def leavesLabel (l : String) : CompV V → CompV V
  | .brk (some l') => if l' = l then .normal else .brk (some l')
  | c => c

/-- A statement's completion, for the frame that waits for it -/
def completion (c : CompV V) : Frame V → Req V (J V)
  | .leave env' => .next ⟨.comp c, env', K⟩
  | .list rest => match c with
    | .normal => .next ⟨.list rest, env, K⟩
    | c => .next ⟨.comp c, env, K⟩
  | .breakable => .next ⟨.comp (afterBreak c), env, K⟩
  | .labeled l => .next ⟨.comp (leavesLabel l c), env, K⟩
  | .whileBody labels e body =>
    if loopContinues labels c then .next ⟨.while labels e body, env, K⟩ else .next ⟨.comp c, env, K⟩
  | .doBody labels e body =>
    if loopContinues labels c then .next ⟨.expr e, env, .doTest labels e body :: K⟩ else .next ⟨.comp c, env, K⟩
  | .forInit labels lets e u body => pass env K lets (.enterPass labels lets e u body)
  | .forBody labels lets e u body =>
    if loopContinues labels c then pass env K lets (.enterNext labels lets e u body) else .next ⟨.comp c, env, K⟩
  | .tryCatch _ _ _ => .next ⟨.comp c, env, K⟩
  | .tryFinally env' final => .next ⟨.block final, env', .finallyComp c :: K⟩
  | .finallyComp c' => match c with
    | .normal => .next ⟨.comp c', env, K⟩
    | c => .next ⟨.comp c, env, K⟩
  | .finallyThrow v => match c with
    | .normal => .next ⟨.thr v, env, K⟩
    | c => .next ⟨.comp c, env, K⟩
  | _ => .stuck

/-- A throw, at a frame -/
def thrown (v : V) : Frame V → Req V (J V)
  | .tryCatch env' x handler => match x with
    | some x => .alloc env' [(.name x, ⟨some v, false⟩)] ⟨.val (lit .undef), env', .enterCatch handler :: K⟩
    | none => .next ⟨.block handler, env', K⟩
  | .caught env' x handler => .alloc env' [(.name x, ⟨some v, false⟩)] ⟨.val (lit .undef), env', .enterExpr handler :: K⟩
  | .tryFinally env' final => .next ⟨.block final, env', .finallyThrow v :: K⟩
  | _ => .next ⟨.thr v, env, K⟩

def stmt (labels : List String) : Stmt → Req V (J V)
  | .expr e => .next ⟨.expr e, env, .exprDone :: K⟩
  | .let x (some e) => .next ⟨.expr e, env, .decl x :: K⟩
  | .let x none => .next ⟨.val (lit .undef), env, .decl x :: K⟩
  | .const x e => .next ⟨.expr e, env, .decl x :: K⟩
  | .declare _ _ => .next ⟨.comp .normal, env, K⟩
  | .var _ none => .next ⟨.comp .normal, env, K⟩
  | .var x (some e) => .next ⟨.expr (.assign x e), env, .exprDone :: K⟩
  | .block body => .next ⟨.block body, env, K⟩
  | .ite c a b => .next ⟨.expr c, env, .ite a b :: K⟩
  | .while e body => .next ⟨.while labels e body, env, .breakable :: K⟩
  | .doWhile body e => .next ⟨.doWhile labels e body, env, .breakable :: K⟩
  | .for init e u body =>
    .alloc env (liftCells (lexicalCells init)) ⟨.val (lit .undef), env, .enterFor labels init e u body :: .breakable :: K⟩
  | .brk l => .next ⟨.comp (.brk l), env, K⟩
  | .cont l => .next ⟨.comp (.cont l), env, K⟩
  | .ret none => .next ⟨.comp (.ret (lit .undef)), env, K⟩
  | .ret (some e) => .next ⟨.expr e, env, .ret :: K⟩
  | .throw e => .next ⟨.expr e, env, .throw :: K⟩
  | .labeled l s => .next ⟨.stmt (l :: labels) s, env, .labeled l :: K⟩
  | .tryCatch body x handler => .next ⟨.block body, env, .tryCatch env x handler :: K⟩
  | .tryFinally body final => .next ⟨.block body, env, .tryFinally env final :: K⟩
  | .switch e cases => .next ⟨.expr e, env, .switchValue cases :: .breakable :: K⟩

def step (s : J V) : Req V (J V) :=
  let env := s.env
  match s.ctl with
  | .expr e => expr env s.stack e
  | .args op args => operands env s.stack op [] args
  | .steps vs rest g => steps env s.stack vs g rest
  | .val v => match s.stack with
    | [] => .stuck
    | f :: K => value strict env K v f
  | .thr v => match s.stack with
    | [] => .thr v
    | f :: K => thrown env K v f
  | .raise k message => .op (.raise k message) [] ⟨.val (lit .undef), env, s.stack⟩
  | .unbound u x => useRef env s.stack none x u
  | .stmt labels st => stmt env s.stack labels st
  | .block body => .alloc env (liftCells (lexicalCells body)) ⟨.val (lit .undef), env, .enterBlock body :: s.stack⟩
  | .list [] => .next ⟨.comp .normal, env, s.stack⟩
  | .list (st :: rest) => .next ⟨.stmt [] st, env, .list rest :: s.stack⟩
  | .comp c => match s.stack with
    | [] => match c with
      | .ret v => .ret v
      | _ => .ret (lit .undef)
    | f :: K => completion env K c f
  | .while labels e body => .next ⟨.expr e, env, .whileTest labels e body :: s.stack⟩
  | .doWhile labels e body => .next ⟨.block body, env, .doBody labels e body :: s.stack⟩
  | .for labels lets e u body => match e with
    | some e' => .next ⟨.expr e', env, .forTest labels lets e u body :: s.stack⟩
    | none => .next ⟨.val (lit (.bool true)), env, .forTest labels lets e u body :: s.stack⟩
  | .cases w rest all => match rest with
    | [] => .next ⟨.list (bodies (fromDefault all)), env, s.stack⟩
    | (none, _) :: rest => .next ⟨.cases w rest all, env, s.stack⟩
    | (some e, body) :: rest => .next ⟨.expr e, env, .caseTest w ((some e, body) :: rest) all :: s.stack⟩
  | .begin body cells => .alloc env cells ⟨.val (lit .undef), env, .enterCall body :: s.stack⟩

def machine : Machine V (J V) where
  step := step strict
  deliver s v := { s with ctl := .val v }
  raise s v := { s with ctl := .thr v }

end J

inductive Next (W S : Type) where
  | on (s : S) (w : State W)
  | ends (r : Res Value) (w : State W)
  | hangs                                    -- a step that does not end, or a request that makes no sense

def blankCell {V : Type} (cells : List (Key × Cell V)) (k : Key) : List (Key × Cell V) :=
  match cells with
  | [] => []
  | (k', c) :: rest => if k' = k then (k', { c with value := none }) :: rest else (k', c) :: blankCell rest k

def State.blank {W : Type} (s : State W) (a : Nat) (k : Key) : State W :=
  { s with records := s.records.modify a fun r => { r with cells := blankCell r.cells k } }

/-- One step of a machine on values, in a state of the program's records and the world -/
def Machine.run1 {S W : Type} (m : Machine Value S) (h : Host (State W)) (s : S) (w : State W) : Next W S :=
  match m.step s with
  | .next s => .on s w
  | .op o args s => match perform h o args w with
    | none => .hangs
    | some (.ok v, w) => .on (m.deliver s v) w
    | some (.thr v, w) => .on (m.raise s v) w
  | .test c yes no => .on (if c.holds then yes else no) w
  | .alloc parent cells s =>
    .on (m.deliver s (.record w.records.size)) { w with records := w.records.push ⟨parent, cells⟩ }
  | .copy a s => match a with
    | .record i => match w.records[i]? with
      | some r => .on (m.deliver s (.record w.records.size)) { w with records := w.records.push ⟨r.parent, r.cells⟩ }
      | none => .on (m.deliver s a) w
    | _ => .on (m.deliver s a) w
  | .find a k s absent => match resolveIn w.records k w.records.size a with
    | some i => .on (m.deliver s (.record i)) w
    | none => .on absent w
  | .parent a s => match a with
    | .record i => match w.records[i]? with
      | some r => .on (m.deliver s r.parent) w
      | none => .hangs
    | _ => .hangs
  | .get a k s empty => match a with
    | .record i => match w.cell i k with
      | some ⟨some v, _⟩ => .on (m.deliver s v) w
      | _ => .on empty w
    | _ => .hangs
  | .set a k v s empty constant => match a with
    | .record i => match w.cell i k with
      | some ⟨some _, c⟩ => if c then .on constant w else .on s (w.put i k v)
      | _ => .on empty w
    | _ => .hangs
  | .init a k v s => match a with
    | .record i => .on s (w.put i k v)
    | _ => .on s w
  | .blank a k s => match a with
    | .record i => .on s (w.blank i k)
    | _ => .hangs
  | .ret v => .ends (.ok v) w
  | .thr v => .ends (.thr v) w
  | .stuck => .hangs

/-- What the machine ends with, if it does within `n` steps -/
def Machine.run {S W : Type} (m : Machine Value S) (h : Host (State W)) : Nat → S → State W → Option (Res Value × State W)
  | 0, _, _ => none
  | n + 1, s, w => match m.run1 h s w with
    | .on s w => m.run h n s w
    | .ends r w => some (r, w)
    | .hangs => none

/-- A call of `f`, about to begin -/
def J.start {V : Type} (f : Fn) (scope : V) (cells : List (Key × Cell V)) : J V := ⟨.begin f.body cells, scope, []⟩

end
end Js


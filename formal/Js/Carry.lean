/-
A machine does the same whatever its values are: carried over by a function that
leaves the language's values alone, a state's step is the step carried over. So
what a machine does with terms is what it does with the values they stand for.
-/
import Js.Il
namespace Js

variable {V V' V'' : Type}

def Cell.map (g : V → V') (c : Cell V) : Cell V' := ⟨c.value.map g, c.constant⟩
def mapCells (g : V → V') (cells : List (Key × Cell V)) : List (Key × Cell V') := cells.map fun p => (p.1, p.2.map g)

def Req.map {S S' : Type} (g : V → V') (k : S → S') : Req V S → Req V' S'
  | .next s => .next (k s)
  | .op o args s => .op o (args.map g) (k s)
  | .test c yes no => .test (c.map g) (k yes) (k no)
  | .alloc p cells s => .alloc (g p) (mapCells g cells) (k s)
  | .copy a s => .copy (g a) (k s)
  | .find a x s e => .find (g a) x (k s) (k e)
  | .parent a s => .parent (g a) (k s)
  | .get a x s e => .get (g a) x (k s) (k e)
  | .set a x v s e c => .set (g a) x (g v) (k s) (k e) (k c)
  | .init a x v s => .init (g a) x (g v) (k s)
  | .blank a x s => .blank (g a) x (k s)
  | .ret v => .ret (g v)
  | .thr v => .thr (g v)
  | .stuck => .stuck

theorem mapCells_mapCells (g : V → V') (g' : V' → V'') (cells : List (Key × Cell V)) :
    mapCells g' (mapCells g cells) = mapCells (g' ∘ g) cells := by
  simp only [mapCells, List.map_map]
  congr 1; funext p
  simp only [Function.comp, Cell.map, Option.map_map]

theorem Cond.map_map (g : V → V') (g' : V' → V'') (c : Cond V) : (c.map g).map g' = c.map (g' ∘ g) := by cases c <;> rfl

def CompV.map (g : V → V') : CompV V → CompV V'
  | .normal => .normal
  | .brk l => .brk l
  | .cont l => .cont l
  | .ret v => .ret (g v)

def Frame.map (g : V → V') : Frame V → Frame V'
  | .args op done rest => .args op (done.map g) rest
  | .logic k b => .logic k b
  | .cond a b => .cond a b
  | .seq b => .seq b
  | .ref u x => .ref u x
  | .put r x v => .put (r.map g) x (v.map g)
  | .putDone v => .putDone (g v)
  | .opRight op r x e => .opRight op (r.map g) x e
  | .opDo op r x old => .opDo op (r.map g) x (g old)
  | .logicPut k r x e => .logicPut k (r.map g) x e
  | .updNumeric u p r x => .updNumeric u p (r.map g) x
  | .updStep u p r x => .updStep u p (r.map g) x
  | .updPut p r x old => .updPut p (r.map g) x (g old)
  | .steps vs rest i => .steps (vs.map g) rest i
  | .initName x => .initName x
  | .initAt x v => .initAt x (g v)
  | .enterExpr e => .enterExpr e
  | .caught env x h => .caught (g env) x h
  | .exprDone => .exprDone
  | .decl x => .decl x
  | .ite a b => .ite a b
  | .ret => .ret
  | .throw => .throw
  | .whileTest l e b => .whileTest l e b
  | .doTest l e b => .doTest l e b
  | .forTest l t e u b => .forTest l t e u b
  | .forUpdate l t e u b => .forUpdate l t e u b
  | .switchValue cs => .switchValue cs
  | .caseTest v h a => .caseTest (g v) h a
  | .enterCall b => .enterCall b
  | .enterBlock b => .enterBlock b
  | .enterCatch h => .enterCatch h
  | .enterFor l i e u b => .enterFor l i e u b
  | .enterPass l t e u b => .enterPass l t e u b
  | .enterNext l t e u b => .enterNext l t e u b
  | .enterSwitch v cs => .enterSwitch (g v) cs
  | .leave env => .leave (g env)
  | .list r => .list r
  | .breakable => .breakable
  | .labeled l => .labeled l
  | .whileBody l e b => .whileBody l e b
  | .doBody l e b => .doBody l e b
  | .forInit l t e u b => .forInit l t e u b
  | .forBody l t e u b => .forBody l t e u b
  | .tryCatch env x h => .tryCatch (g env) x h
  | .tryFinally env f => .tryFinally (g env) f
  | .finallyComp c => .finallyComp (c.map g)
  | .finallyThrow v => .finallyThrow (g v)

def Ctl.map (g : V → V') : Ctl V → Ctl V'
  | .expr e => .expr e
  | .args op es => .args op es
  | .steps vs rest i => .steps (vs.map g) rest i
  | .val v => .val (g v)
  | .thr v => .thr (g v)
  | .raise k m => .raise k m
  | .unbound u x => .unbound u x
  | .stmt l s => .stmt l s
  | .block b => .block b
  | .list b => .list b
  | .comp c => .comp (c.map g)
  | .while l e b => .while l e b
  | .doWhile l e b => .doWhile l e b
  | .for l t e u b => .for l t e u b
  | .cases v r a => .cases (g v) r a
  | .begin b cells => .begin b (mapCells g cells)

def J.map (g : V → V') (s : J V) : J V' := ⟨s.ctl.map g, g s.env, s.stack.map (Frame.map g)⟩

theorem CompV.map_map (g : V → V') (g' : V' → V'') (c : CompV V) : (c.map g).map g' = c.map (g' ∘ g) := by cases c <;> rfl
theorem Frame.map_map (g : V → V') (g' : V' → V'') (f : Frame V) : (f.map g).map g' = f.map (g' ∘ g) := by
  cases f <;> simp [Frame.map, CompV.map_map]
theorem Ctl.map_map (g : V → V') (g' : V' → V'') (c : Ctl V) : (c.map g).map g' = c.map (g' ∘ g) := by
  cases c <;> simp [Ctl.map, CompV.map_map, mapCells_mapCells]
theorem J.map_map (g : V → V') (g' : V' → V'') (s : J V) : (s.map g).map g' = s.map (g' ∘ g) := by
  simp only [J.map, Ctl.map_map, List.map_map, Function.comp]
  congr 2; funext f; exact Frame.map_map g g' f

section
variable [Lit V] [Lit V'] {g : V → V'} (hg : ∀ v, g (lit v) = lit v)
include hg

theorem mapCells_lift (cells : List (Key × Cell Value)) : mapCells g (liftCells cells) = liftCells cells := by
  simp only [mapCells, liftCells, List.map_map]
  congr 1; funext p
  obtain ⟨k, ⟨v, c⟩⟩ := p
  cases v <;> simp [Cell.map, hg]

theorem pick_map (vs : List V) (i : Nat) : pick (vs.map g) i = g (pick vs i) := by
  simp only [pick, List.getD_eq_getElem?_getD, List.getElem?_map]
  cases vs[i]? <;> simp [hg]

namespace J

theorem step_map (strict : Bool) (s : J V) : step strict (s.map g) = (step strict s).map g (J.map g) := by
  have lits : ∀ v, g (lit v) = lit v := hg
  have cells := mapCells_lift hg
  have operandsM : ∀ env K op done es, operands (g env) (K.map (Frame.map g)) op (done.map g) es = (operands env K op done es).map g (J.map g) := by
    intro env K op done es
    cases es <;> simp [operands, Req.map, J.map, Ctl.map, Frame.map, lits]
  have operands0 : ∀ env K op es, operands (g env) (K.map (Frame.map g)) op [] es = (operands env K op [] es).map g (J.map g) :=
    fun env K op es => operandsM env K op [] es
  have readM : ∀ env K r x, read (g env) (K.map (Frame.map g)) (r.map g) x = (read env K r x).map g (J.map g) := by
    intro env K r x
    cases r <;> simp [read, Req.map, J.map, Ctl.map, lits]
  have useM : ∀ env K r x u, useRef (g env) (K.map (Frame.map g)) (r.map g) x u = (useRef env K r x u).map g (J.map g) := by
    intro env K r x u
    cases u
    case typeOf =>
      cases r with
      | none => simp [useRef, Req.map, J.map, Ctl.map, Frame.map, lits]
      | some a => exact readM env (.args (.un .typeOf) [] [] :: K) (some a) x
    case read => exact readM env K r x
    case assign e => simp [useRef, Req.map, J.map, Ctl.map, Frame.map]
    case op o e => exact readM env (.opRight o r x e :: K) r x
    case logic k e => exact readM env (.logicPut k r x e :: K) r x
    case update up p => exact readM env (.updNumeric up p r x :: K) r x
  have putM : ∀ env K r x v u, put strict (g env) (K.map (Frame.map g)) (r.map g) x (g v) (g u) = (put strict env K r x v u).map g (J.map g) := by
    intro env K r x v u
    cases r <;> simp [put, Req.map, J.map, Ctl.map, Frame.map, lits]
  have resolveM : ∀ env K x u, resolve (g env) (K.map (Frame.map g)) x u = (resolve env K x u).map g (J.map g) := by
    intro env K x u
    simp [resolve, Req.map, J.map, Ctl.map, Frame.map, lits]
  have testM : ∀ k v yes no, testLogic k (g v) (J.map g yes) (J.map g no) = (testLogic k v yes no).map g (J.map g) := by
    intro k v yes no
    cases k <;> rfl
  have passM : ∀ env K lets f, pass (g env) (K.map (Frame.map g)) lets (f.map g) = (pass env K lets f).map g (J.map g) := by
    intro env K lets f
    cases lets <;> simp [pass, Req.map, J.map, Ctl.map, lits]
  have contM : ∀ l (c : CompV V), loopContinues l (c.map g) = loopContinues l c := by
    intro l c
    cases c with
    | cont l => cases l <;> rfl
    | _ => rfl
  obtain ⟨ctl, env, K⟩ := s
  cases ctl with
  | expr e =>
    cases e <;> first
      | exact resolveM _ _ _ _
      | simp [step, expr, J.map, Ctl.map, Frame.map, Req.map, lits, cells]
  | args op args => exact operands0 _ _ _ _
  | steps vs rest i =>
    have at_ : ∀ j, pick (vs.map g) j = g (pick vs j) := fun j => pick_map hg vs j
    have all : pick (vs.map g) = g ∘ pick vs := funext at_
    match rest with
    | [] => simp [step, steps, J.map, Ctl.map, Req.map, at_]
    | .eval e :: rest => simp [step, steps, J.map, Ctl.map, Frame.map, Req.map]
    | .op o args :: rest => simp [step, steps, J.map, Ctl.map, Frame.map, Req.map, lits, all]
    | .only q want j :: rest =>
      cases want <;> simp [step, steps, J.map, Ctl.map, Req.map, at_, all, Cond.map_map]
  | val v =>
    cases K with
    | nil => rfl
    | cons f K =>
      cases f <;> simp only [step, J.map, Ctl.map, List.map_cons, Frame.map, value]
      case args op done rest => exact operandsM env K op (v :: done) rest
      case logic k b => exact testM k v ⟨.expr b, env, K⟩ ⟨.val v, env, K⟩
      case ref u x => exact useM env K (some v) x u
      case put r x u => cases u <;> exact putM env K r x v _
      case logicPut k r x e => exact testM k v ⟨.expr e, env, .put r x none :: K⟩ ⟨.val v, env, K⟩
      case updPut p r x old =>
        have := putM env K r x v (if p then v else old)
        cases p <;> exact this
      case enterNext l t e u b => cases u <;> simp [Req.map, J.map, Ctl.map, Frame.map]
      all_goals simp [Req.map, J.map, Ctl.map, Frame.map, CompV.map, Cond.map, lits, cells]
  | thr v =>
    cases K with
    | nil => rfl
    | cons f K =>
      cases f <;> simp only [step, J.map, Ctl.map, List.map_cons, Frame.map, thrown]
      case tryCatch env' x h => cases x <;> simp [Req.map, J.map, Ctl.map, Frame.map, lits, mapCells, Cell.map]
      case caught env' x h => simp [Req.map, J.map, Ctl.map, Frame.map, lits, mapCells, Cell.map]
      all_goals simp [Req.map, J.map, Ctl.map, Frame.map]
  | raise k m => simp [step, J.map, Ctl.map, Req.map, lits]
  | unbound u x => exact useM env K none x u
  | stmt l s =>
    cases s
    case «let» x e => cases e <;> simp [step, stmt, J.map, Ctl.map, Frame.map, Req.map, lits]
    case var x e => cases e <;> simp [step, stmt, J.map, Ctl.map, Frame.map, Req.map, CompV.map]
    case ret e => cases e <;> simp [step, stmt, J.map, Ctl.map, Frame.map, Req.map, CompV.map, lits]
    all_goals simp [step, stmt, J.map, Ctl.map, Frame.map, Req.map, CompV.map, lits, cells]
  | block b => simp [step, J.map, Ctl.map, Frame.map, Req.map, lits, cells]
  | list b => cases b <;> simp [step, J.map, Ctl.map, Frame.map, Req.map, CompV.map]
  | comp c =>
    cases K with
    | nil => cases c <;> simp [step, J.map, Ctl.map, Req.map, CompV.map, lits]
    | cons f K =>
      cases f <;> simp only [step, J.map, Ctl.map, List.map_cons, Frame.map, completion, contM]
      case list r => cases c <;> simp [Req.map, J.map, Ctl.map, CompV.map]
      case breakable =>
        cases c with
        | brk l => cases l <;> simp [Req.map, J.map, Ctl.map, CompV.map, afterBreak]
        | _ => simp [Req.map, J.map, Ctl.map, CompV.map, afterBreak]
      case labeled l =>
        cases c with
        | brk l' =>
          cases l' with
          | none => simp [Req.map, J.map, Ctl.map, CompV.map, leavesLabel]
          | some l' => by_cases q : l' = l <;> simp [Req.map, J.map, Ctl.map, CompV.map, leavesLabel, q]
        | _ => simp [Req.map, J.map, Ctl.map, CompV.map, leavesLabel]
      case forInit l t e u b => exact passM env K t (.enterPass l t e u b)
      case forBody l t e u b =>
        split
        · exact passM env K t (.enterNext l t e u b)
        · simp [Req.map, J.map, Ctl.map]
      case whileBody l e b => split <;> simp [Req.map, J.map, Ctl.map]
      case doBody l e b => split <;> simp [Req.map, J.map, Ctl.map, Frame.map]
      case finallyComp c' => cases c <;> simp [Req.map, J.map, Ctl.map, CompV.map]
      case finallyThrow v => cases c <;> simp [Req.map, J.map, Ctl.map, CompV.map]
      all_goals simp [Req.map, J.map, Ctl.map, Frame.map]
  | «for» l t e u b => cases e <;> simp [step, J.map, Ctl.map, Frame.map, Req.map, lits]
  | cases w r a =>
    match r with
    | [] => simp [step, J.map, Ctl.map, Req.map]
    | (none, _) :: _ => simp [step, J.map, Ctl.map, Req.map]
    | (some _, _) :: _ => simp [step, J.map, Ctl.map, Frame.map, Req.map]
  | _ => simp [step, J.map, Ctl.map, Frame.map, Req.map, lits]

omit hg [Lit V] [Lit V'] in
theorem deliver_map (s : J V) (v : V) : J.map g { s with ctl := .val v } = { J.map g s with ctl := .val (g v) } := rfl

end J
end

namespace Il

def Use.map (g : V → V') : Use V → Use V'
  | .get d n => .get d n
  | .set v => .set (g v)
  | .blank => .blank
  | .here d => .here d

def Ctl.map (g : V → V') : Ctl V → Ctl V'
  | .run i => .run i
  | .value v d i => .value (g v) d i
  | .walk e k s u i => .walk (g e) k s (u.map g) i
  | .raise k m => .raise k m
  | .thrown v => .thrown (g v)
  | .stuck => .stuck

def I.map (g : V → V') (s : I V) : I V' := ⟨s.ctl.map g, s.block, s.vals.map g, g s.exc⟩

theorem Use.map_map (g : V → V') (g' : V' → V'') (u : Use V) : (u.map g).map g' = u.map (g' ∘ g) := by cases u <;> rfl
theorem I.map_map (g : V → V') (g' : V' → V'') (s : I V) : (s.map g).map g' = s.map (g' ∘ g) := by
  obtain ⟨c, b, vs, e⟩ := s
  cases c <;> simp [I.map, Ctl.map, Use.map_map]

theorem setAll_map {g : V → V'} (ps : List Nat) : ∀ (vals : Array V) (vs : List V), setAll (vals.map g) ps (vs.map g) = (setAll vals ps vs).map g := by
  induction ps with
  | nil => intro vals vs; simp only [setAll]
  | cons p ps ih =>
    intro vals vs
    cases vs with
    | nil => rfl
    | cons v vs => simp only [List.map_cons, setAll, ← ih, Array.map_setIfInBounds]

variable [Lit V] [Lit V'] {g : V → V'} (hg : ∀ v, g (lit v) = lit v)
include hg

theorem val_map (vals : Array V) (a : Nat) : val (vals.map g) a = g (val vals a) := by
  simp only [val, Array.getElem?_map, ← hg]
  cases vals[a]? <;> rfl

theorem enter_map (f : Func) (s : I V) (t : Target) : enter f (s.map g) t = (enter f s t).map g := by
  have : t.args.map (val (s.vals.map g)) = (t.args.map (val s.vals)).map g := by
    simp only [List.map_map]
    congr 1; funext a; exact val_map hg _ _
  simp only [enter, I.map, Ctl.map, this, setAll_map]

theorem step_map (f : Func) (s : I V) : step f (s.map g) = (step f s).map g (I.map g) := by
  have vals := val_map hg s.vals
  have enters := enter_map hg f s
  obtain ⟨c, b, vs, e⟩ := s
  cases c with
  | run i =>
    simp only [step, I.map, Ctl.map]
    cases f.blocks[b]? with
    | none => rfl
    | some bl =>
      simp only
      cases bl.body[i]? with
      | some x =>
        have args : ∀ l : List Nat, l.map (val (vs.map g)) = (l.map (val vs)).map g := by
          intro l; simp only [List.map_map]; congr 1; funext a; exact vals a
        cases x <;> simp [ins, Req.map, I.map, Ctl.map, Use.map, hg, vals, mapCells, Cell.map]
      | none =>
        cases bl.last with
        | br c yes no => cases c <;> simp only [last, Req.map, Cond.map] <;> rw [← enters, ← enters] <;> simp [I.map, Ctl.map, val_map hg]
        | jump t => simp only [last, Req.map]; rw [← enters]; rfl
        | _ => simp [last, Req.map, I.map, Ctl.map, val_map hg]
  | value v d i => simp [step, I.map, Ctl.map, Req.map, Array.map_setIfInBounds]
  | walk env k slot u i =>
    cases k with
    | succ k => simp [step, I.map, Ctl.map, Req.map, hg]
    | zero =>
      cases u with
      | get d n => cases n <;> simp [step, I.map, Ctl.map, Use.map, Req.map, hg]
      | _ => simp [step, I.map, Ctl.map, Use.map, Req.map]
  | raise k m => simp [step, I.map, Ctl.map, Req.map]
  | thrown v =>
    simp only [step, I.map, Ctl.map]
    cases f.blocks[b]? with
    | none => rfl
    | some bl => simp only; cases bl.handler <;> simp [Req.map, I.map, Ctl.map]
  | stuck => rfl

omit hg in
theorem deliver_map (f : Func) (s : I V) (v : V) :
    ((machine f).deliver s v).map g = (machine f).deliver (s.map g) (g v) := by
  obtain ⟨c, b, vs, e⟩ := s
  cases c <;> rfl

end Il
end Js

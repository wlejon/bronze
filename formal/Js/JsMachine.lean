/-
The machine of the source (Machine.lean) does what the evaluator (Eval.lean)
says: `machine_eval`. It ends as the evaluator does, in the same state of the
records and the world, and if the evaluator does not end neither does it.
-/
import Js.Runs
namespace Js
namespace J

variable {W : Type}

def valAt (env : Value) (K : List (Frame Value)) (v : Value) (s : J Value) : Prop := s = ⟨.val v, env, K⟩
def thrAt (K : List (Frame Value)) (v : Value) (s : J Value) : Prop := ∃ env, s = ⟨.thr v, env, K⟩

def _root_.Js.Comp.up : Comp → CompV Value
  | .normal => .normal
  | .brk l => .brk l
  | .cont l => .cont l
  | .ret v => .ret v

def compAt (env : Value) (K : List (Frame Value)) (c : Comp) (s : J Value) : Prop := s = ⟨.comp c.up, env, K⟩
def compIn (K : List (Frame Value)) (c : Comp) (s : J Value) : Prop := ∃ env, s = ⟨.comp c.up, env, K⟩

section
variable (c : Ctx W)

/-- `Gives` of this machine, where a throw is to leave the frames `K` -/
abbrev Does {α : Type} (n : Nat) (s : J Value) (w : State W) (r : Option (Res α × State W)) (K : List (Frame Value))
    (post : α → J Value → Prop) : Prop :=
  Gives (machine c.strict) c.host n s w r (thrAt K) post
end

variable {c : Ctx W} {n : Nat} {env : Value} {K : List (Frame Value)} {w : State W}

theorem run1_next {s s' : J Value} (e : step c.strict s = .next s') : (machine c.strict).run1 c.host s w = .on s' w := by
  simp only [Machine.run1, machine, e]

theorem run1_test {s yes no : J Value} {t : Cond Value} (e : step c.strict s = .test t yes no) :
    (machine c.strict).run1 c.host s w = .on (if t.holds then yes else no) w := by
  simp only [Machine.run1, machine, e]

theorem fall_nil : ∀ v s (w : State W), thrAt K v s → ∃ s', thrAt K v s' ∧ ∃ k, Goes (machine c.strict) c.host k s w s' w :=
  fun _ s _ p => ⟨s, p, 0, .refl⟩

theorem fall_cons {f : Frame Value} {K' : List (Frame Value)} (p : ∀ env v, thrown env K' v f = .next ⟨.thr v, env, K'⟩)
    (rest : ∀ v s (w : State W), thrAt K' v s → ∃ s', thrAt K v s' ∧ ∃ k, Goes (machine c.strict) c.host k s w s' w) :
    ∀ v s (w : State W), thrAt (f :: K') v s → ∃ s', thrAt K v s' ∧ ∃ k, Goes (machine c.strict) c.host k s w s' w := by
  rintro v _ w ⟨env, rfl⟩
  obtain ⟨s', q, k, g⟩ := rest v ⟨.thr v, env, K'⟩ w ⟨env, rfl⟩
  exact ⟨s', q, k + 1, .step (run1_next (by simp only [step, p])) g⟩

macro "falls" : tactic => `(tactic| (repeat (first | exact fall_nil | refine fall_cons (fun _ _ => rfl) ?_)))

variable {α β : Type} {s s' : J Value} {post : α → J Value → Prop}

theorem Does.next {r : Option (Res α × State W)} (e : step c.strict s = .next s') (g : Does c n s' w r K post) :
    Does c (n + 1) s w r K post := g.on (run1_next e)
theorem Does.next' {r : Option (Res α × State W)} (e : step c.strict s = .next s') (g : Does c n s' w r K post) :
    Does c n s w r K post := (g.on (run1_next e)).less

theorem Does.test {t : Cond Value} {yes no : J Value} {a b : M (State W) α} (e : step c.strict s = .test t yes no)
    (y : Does c n yes w (a w) K post) (z : Does c n no w (b w) K post) :
    Does c n s w ((if t.holds then a else b) w) K post := by
  refine Gives.less (k := 1) (Gives.on (run1_test e) ?_)
  cases t.holds
  · exact z
  · exact y

theorem Does.bind {K' : List (Frame Value)} {a : M (State W) β} {b : β → M (State W) α} {mid : β → J Value → Prop}
    (g : Does c n s w (a w) K' mid)
    (f : ∀ v s (w : State W), thrAt K' v s → ∃ s', thrAt K v s' ∧ ∃ k, Goes (machine c.strict) c.host k s w s' w)
    (rest : ∀ x s w, mid x s → Does c n s w (b x w) K post) : Does c n s w ((a >>= b) w) K post :=
  Gives.bind g f rest

theorem Does.pure {a : α} (p : post a s) : Does c n s w ((Pure.pure a : M (State W) α) w) K post := Gives.ok p

/-- An operation whose value goes to the frames `K` -/
theorem Does.op {o : Op} {args : List Value} {x : Ctl Value} (e : step c.strict s = .op o args ⟨x, env, K⟩) :
    Does c n s w (perform c.host o args w) K (valAt env K) :=
  Gives.perform (m := machine c.strict) e (fun _ => rfl) (fun _ => ⟨env, rfl⟩)

theorem Does.raise {k : ErrorKind} {msg : String} {post : α → J Value → Prop} :
    Does c n ⟨.raise k msg, env, K⟩ w (fail c.host k msg w) K post :=
  ⟨_, ⟨env, rfl⟩, 1, .step (by simp only [Machine.run1, machine, step, perform, fail]) .refl⟩

theorem okVal {v : Value} : Does c n ⟨.val v, env, K⟩ w (some (.ok v, w)) K (valAt env K) :=
  Gives.ok (post := valAt env K) rfl

/-- Of a resolved name, its record as a value -/
def refV (ref : Option Nat) : Option Value := ref.map .record

theorem run1_find {x : String} {s₁ s₂ : J Value} (e : step c.strict s = .find env (.name x) s₁ s₂) :
    (machine c.strict).run1 c.host s w =
      .on (match w.resolve env x with | some a => { s₁ with ctl := .val (.record a) } | none => s₂) w := by
  simp only [Machine.run1, machine, e, State.resolve]
  cases resolveIn w.records (.name x) w.records.size env <;> rfl

/-- A name is resolved, and then its reference is used. -/
theorem resolves {x : String} {u : RefUse} {b : Option Nat → M (State W) α} (e : step c.strict s = resolve env K x u)
    (rest : ∀ ref s, step c.strict s = useRef env K (refV ref) x u → Does c n s w (b ref w) K post) :
    Does c (n + 1) s w ((Js.resolve env x >>= b) w) K post := by
  show Does c (n + 1) s w (b (w.resolve env x) w) K post
  refine Gives.on (run1_find e) ?_
  cases w.resolve env x with
  | none => exact rest none _ rfl
  | some a => exact rest (some a) _ rfl

theorem reads {ref : Option Nat} {x : String} (e : step c.strict s = read env K (refV ref) x) :
    Does c n s w (getValue c ref x w) K (valAt env K) := by
  cases ref with
  | none => exact Does.op e
  | some a =>
    simp only [refV, Option.map, read] at e
    simp only [getValue]
    cases q : w.cell a (.name x) with
    | none =>
      refine Gives.less (k := 1) (Gives.on (s₁ := ⟨.raise .reference (uninitializedMessage x), env, K⟩) (w₁ := w) ?_ Does.raise)
      simp only [Machine.run1, machine, e, q]
    | some cell =>
      obtain ⟨v, k⟩ := cell
      cases v with
      | none =>
        refine Gives.less (k := 1) (Gives.on (s₁ := ⟨.raise .reference (uninitializedMessage x), env, K⟩) (w₁ := w) ?_ Does.raise)
        simp only [Machine.run1, machine, e, q]
      | some v =>
        refine Gives.less (k := 1) (Gives.on (s₁ := ⟨.val v, env, K⟩) (w₁ := w) ?_ okVal)
        simp only [Machine.run1, machine, e, q]

theorem puts {ref : Option Nat} {x : String} {v g : Value} (e : step c.strict s = put c.strict env K (refV ref) x v g) :
    Does c n s w ((putValue c ref x v >>= fun _ => (Pure.pure g : M (State W) Value)) w) K (valAt env K) := by
  cases ref with
  | none =>
    have p := Does.op (n := n) (w := w) (c := c) e
    show Does c n s w (M.bind (putValue c none x v) (fun _ => Pure.pure g) w) K (valAt env K)
    simp only [M.bind, putValue]
    cases q : perform c.host (.host (.setGlobal x c.strict)) [v] w with
    | none => rw [q] at p; exact p
    | some r =>
      obtain ⟨r, w'⟩ := r
      rw [q] at p
      cases r with
      | ok u =>
        obtain ⟨_, rfl, k, p⟩ := p
        exact Gives.after p (Does.next' (by rfl) okVal)
      | thr u =>
        obtain ⟨_, ⟨env', rfl⟩, k, p⟩ := p
        exact Gives.after p (Does.next' (by rfl) (Gives.thr ⟨_, rfl⟩))
  | some a =>
    simp only [refV, Option.map, put] at e
    show Does c n s w (M.bind (putValue c (some a) x v) (fun _ => Pure.pure g) w) K (valAt env K)
    simp only [M.bind, putValue]
    have bad : ∀ {k msg}, (machine c.strict).run1 c.host s w = .on ⟨.raise k msg, env, K⟩ w →
        Does c n s w (match (fail c.host k msg w : Option (Res Unit × State W)) with
          | none => none | some (.ok a, w) => (Pure.pure g : M (State W) Value) w | some (.thr v, w) => some (.thr v, w)) K (valAt env K) :=
      fun e => Gives.less (k := 1) (Gives.on e Does.raise)
    cases q : w.cell a (.name x) with
    | none => exact bad (by simp only [Machine.run1, machine, e, q])
    | some cell =>
      obtain ⟨old, k⟩ := cell
      cases old with
      | none => exact bad (by simp only [Machine.run1, machine, e, q])
      | some old =>
        cases k with
        | true => exact bad (by simp only [Machine.run1, machine, e, q]; rfl)
        | false =>
          refine Gives.less (k := 1) (Gives.on (s₁ := ⟨.val g, env, K⟩) (w₁ := w.put a (.name x) v) ?_ okVal)
          simp only [Machine.run1, machine, e, q]; rfl

theorem goesOn_holds (k : LogicOp) (v : Value) (yes no : J Value) (a b : M (State W) α)
    (e : step c.strict s = testLogic k v yes no) (y : Does c n yes w (a w) K post) (z : Does c n no w (b w) K post) :
    Does c n s w ((if goesOn k v then a else b) w) K post := by
  cases k with
  | and => exact Does.test e y z
  | nullish => exact Does.test e y z
  | or =>
    have q := Does.test (a := b) (b := a) e z y
    have r : ∀ t : Bool, (if (!t) = true then a else b) = (if t = true then b else a) := by
      intro t; cases t <;> rfl
    show Does c n s w ((if (!toBoolean v) = true then a else b) w) K post
    rw [r]; exact q

/-- What the evaluator does with fuel `n`, the machine does. -/
structure SameExpr (c : Ctx W) (n : Nat) : Prop where
  expr : ∀ e env K w, Does c n ⟨.expr e, env, K⟩ w (evalExpr c env n e w) K (valAt env K)
  args : ∀ es op done env K s w, step c.strict s = operands env K op done es →
    Does c n s w ((evalArgs c env n es >>= fun vs => perform c.host op (done.reverse ++ vs)) w) K (valAt env K)
  steps : ∀ ss vs g env K w, Does c n ⟨.steps vs ss g, env, K⟩ w (evalSteps c env n vs ss g w) K (valAt env K)

theorem liftCells_value (cells : List (Key × Cell Value)) : (liftCells cells : List (Key × Cell Value)) = cells := by
  unfold liftCells
  rw [show (fun (x : Key × Cell Value) => match x with | (k, c) => (k, (⟨c.value.map lit, c.constant⟩ : Cell Value))) = id from ?_]
  · simp
  · funext ⟨k, ⟨v, b⟩⟩
    cases v <;> rfl

/-- A part whose end is taken on to another state, at no other cost -/
theorem Does.via {K' : List (Frame Value)} {r : Option (Res α × State W)} {mid : α → J Value → Prop}
    (g : Does c n s w r K' mid)
    (f : ∀ v s (w : State W), thrAt K' v s → ∃ s', thrAt K v s' ∧ ∃ k, Goes (machine c.strict) c.host k s w s' w)
    (rest : ∀ x s (w : State W), mid x s → ∃ s', post x s' ∧ ∃ k, Goes (machine c.strict) c.host k s w s' w) :
    Does c n s w r K post := by
  have g := Gives.falls g f
  unfold Does Gives at *
  split at g
  · obtain ⟨s', q, k, g⟩ := g
    obtain ⟨s₂, q, l, g₂⟩ := rest _ _ _ q
    exact ⟨s₂, q, _, g.trans g₂⟩
  · exact g
  · exact g

theorem Does.alloc {cells : List (Key × Cell Value)} {parent : Value} {x : Ctl Value} {b : Value → M (State W) α} {K' : List (Frame Value)}
    (e : step c.strict s = .alloc parent (liftCells cells) ⟨x, env, K'⟩)
    (rest : ∀ a w, Does c n ⟨.val a, env, K'⟩ w (b a w) K post) :
    Does c (n + 1) s w ((newRecord parent cells >>= b) w) K post := by
  refine Gives.on ?_ (rest (.record w.records.size) { w with records := w.records.push ⟨parent, cells⟩ })
  simp only [Machine.run1, machine, e, liftCells_value]

/-- An expression in a record that was just made, and out of it again -/
theorem inScope (ih : SameExpr c n) (e : Expr) {inner : Value} {w : State W} :
    Does c n ⟨.val inner, env, .enterExpr e :: K⟩ w (evalExpr c inner n e w) K (valAt env K) := by
  refine Does.next' (by rfl) (Does.via (ih.expr e inner (.leave env :: K) w) (by falls) ?_)
  rintro v _ w rfl
  exact ⟨_, rfl, 1, .step (run1_next (by rfl)) .refl⟩

theorem sameExpr (c : Ctx W) : ∀ n, SameExpr c n
  | 0 => ⟨fun _ _ _ _ => rfl, fun _ _ _ _ _ _ _ _ => rfl, fun _ _ _ _ _ _ => rfl⟩
  | n + 1 => by
    have ih := sameExpr c n
    constructor
    · intro e env K w
      cases e with
      | lit v => exact Does.next (by rfl) okVal
      | ident x => exact resolves (u := .read) (by rfl) fun ref s e => reads e
      | typeofName x =>
        refine resolves (by rfl) fun ref s e => ?_
        cases ref with
        | none =>
          refine Does.bind (Does.op e) (by falls) ?_
          rintro v _ w rfl
          exact Does.op (by rfl)
        | some a =>
          refine Does.bind (reads e) (by falls) ?_
          rintro v _ w rfl
          exact Does.op (by rfl)
      | func i => exact Does.op (by rfl)
      | opr op args =>
        exact Does.next (by rfl) (ih.args args op [] env K ⟨.args op args, env, K⟩ w rfl)
      | logic k a b =>
        refine Does.next (by rfl) (Does.bind (ih.expr a env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact goesOn_holds k v _ _ _ _ (by rfl) (ih.expr b env K w) okVal
      | cond e a b =>
        refine Does.next (by rfl) (Does.bind (ih.expr e env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact Does.test (t := .truthy v) (by rfl) (ih.expr a env K w) (ih.expr b env K w)
      | seq a b =>
        refine Does.next (by rfl) (Does.bind (ih.expr a env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact Does.next' (by rfl) (ih.expr b env K w)
      | assign x e =>
        refine resolves (by rfl) fun ref s q => ?_
        refine Does.next' q (Does.bind (ih.expr e env _ _) (by falls) ?_)
        rintro v _ w rfl
        exact puts (by rfl)
      | assignOp op x e =>
        refine resolves (by rfl) fun ref s q => ?_
        refine Does.bind (reads q) (by falls) ?_
        rintro l _ w rfl
        refine Does.next' (by rfl) (Does.bind (ih.expr e env _ _) (by falls) ?_)
        rintro r _ w rfl
        refine Does.bind (Does.op (by rfl)) (by falls) ?_
        rintro v _ w rfl
        exact puts (by rfl)
      | assignLogic k x e =>
        refine resolves (by rfl) fun ref s q => ?_
        refine Does.bind (reads q) (by falls) ?_
        rintro l _ w rfl
        refine goesOn_holds k l _ _ _ _ (by rfl) ?_ okVal
        refine Does.bind (ih.expr e env _ _) (by falls) ?_
        rintro v _ w rfl
        exact puts (by rfl)
      | update up isPrefix x =>
        refine resolves (by rfl) fun ref s q => ?_
        refine Does.bind (reads q) (by falls) ?_
        rintro l _ w rfl
        refine Does.bind (Does.op (by rfl)) (by falls) ?_
        rintro old _ w rfl
        refine Does.bind (Does.op (by rfl)) (by falls) ?_
        rintro v _ w rfl
        exact puts (by rfl)
      | steps ss g => exact Does.next (by rfl) (ih.steps ss [] g env K w)
      | scope names e => exact Does.alloc (by rfl) fun inner w => inScope ih e
      | init x e =>
        refine Does.next (by rfl) (Does.bind (ih.expr e env _ w) (by falls) ?_)
        rintro v _ w rfl
        refine Gives.less (k := 1) (Gives.on (run1_find (by rfl)) ?_)
        show Does c n _ w (M.bind (Js.resolve env x) _ w) K _
        simp only [M.bind, Js.resolve]
        cases w.resolve env x with
        | none => exact okVal
        | some a =>
          refine Gives.less (k := 1) (Gives.on (s₁ := ⟨.val v, env, K⟩) (w₁ := w.put a (.name x) v) ?_ okVal)
          simp only [Machine.run1, machine, step, value]
      | throw e =>
        refine Does.next (by rfl) (Does.bind (ih.expr e env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact Does.next' (by rfl) (Gives.thr ⟨_, rfl⟩)
      | caught e x handler =>
        refine Does.next (by rfl) ?_
        have g := ih.expr e env (.caught env x handler :: K) w
        simp only [evalExpr]
        unfold Does Gives at *
        split at g
        · next v w' q =>
          obtain ⟨_, rfl, k, g⟩ := g
          simp only [q]
          exact ⟨_, rfl, _, g.trans (.step (run1_next (by rfl)) .refl)⟩
        · next v w' q =>
          obtain ⟨_, ⟨env', rfl⟩, k, g⟩ := g
          simp only [q]
          exact Gives.after g (Gives.less (k := 1) (Does.alloc (cells := [(.name x, ⟨some v, false⟩)]) (x := .val .undef) (by simp only [step, thrown, liftCells_value]; rfl) fun inner w => inScope ih handler))
        · next q => simp only [q]; exact g
    · intro es op done env K s w e
      cases es with
      | nil =>
        show Does c (n + 1) s w (perform c.host op (done.reverse ++ []) w) K _
        rw [List.append_nil]
        exact Does.op e
      | cons a rest =>
        have q : ((evalArgs c env (n + 1) (a :: rest) >>= fun vs => perform c.host op (done.reverse ++ vs)) w) =
            ((evalExpr c env n a >>= fun v => evalArgs c env n rest >>= fun vs => perform c.host op ((v :: done).reverse ++ vs)) w) := by
          simp only [evalArgs, bind, M.bind, Pure.pure, M.pure]
          cases evalExpr c env n a w with
          | none => rfl
          | some r =>
            obtain ⟨r, w'⟩ := r
            cases r with
            | thr v => rfl
            | ok v =>
              simp only
              cases evalArgs c env n rest w' with
              | none => rfl
              | some r =>
                obtain ⟨r, w''⟩ := r
                cases r <;> simp
        rw [q]
        refine Does.next e (Does.bind (ih.expr a env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact ih.args rest op (v :: done) env K _ w (by rfl)
    · intro ss vs g env K w
      match ss with
      | [] => exact Does.next (by rfl) okVal
      | .eval e :: rest =>
        refine Does.next (by rfl) (Does.bind (ih.expr e env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact Does.next' (by rfl) (ih.steps rest _ g env K w)
      | .op o args :: rest =>
        refine Does.bind (Does.op (by rfl)) (by falls) ?_
        rintro v _ w rfl
        exact Does.next (by rfl) (ih.steps rest _ g env K w)
      | .only q want g' :: rest =>
        refine Gives.on (run1_test (by rfl)) ?_
        simp only [evalSteps]
        cases (q.map (pick vs)).holds <;> cases want <;> first | exact ih.steps rest vs g env K w | exact okVal

theorem afterBreak_up (r : Comp) : J.afterBreak r.up = (Js.afterBreak r).up := by
  cases r with
  | brk l => cases l <;> rfl
  | _ => rfl

theorem loopContinues_up (labels : List String) (r : Comp) : J.loopContinues labels r.up = Js.loopContinues labels r := by
  cases r with
  | cont l => cases l <;> rfl
  | _ => rfl

theorem leavesLabel_up (l : String) (r : Comp) : J.leavesLabel l r.up = (if r = .brk (some l) then Comp.normal else r).up := by
  cases r with
  | brk l' =>
    cases l' with
    | none => simp [J.leavesLabel, Comp.up]
    | some l' => by_cases q : l' = l <;> simp [J.leavesLabel, Comp.up, q]
  | _ => simp [J.leavesLabel, Comp.up]

theorem Does.pass {lets : Bool} {f : Frame Value} {b : Value → M (State W) α} (e : step c.strict s = pass env K lets f)
    {K₂ : List (Frame Value)} (rest : ∀ a w, Does c n ⟨.val a, env, f :: K⟩ w (b a w) K₂ post) :
    Does c n s w ((copyRecord lets env >>= b) w) K₂ post := by
  cases lets with
  | false => exact Does.next' e (rest env w)
  | true =>
    simp only [J.pass, ite_true] at e
    show Does c n s w (M.bind (copyRecord true env) b w) K₂ post
    have same : (machine c.strict).run1 c.host s w = .on ⟨.val env, env, f :: K⟩ w →
        Does c n s w (b env w) K₂ post := fun q => Gives.less (k := 1) (Gives.on q (rest env w))
    cases env with
    | record i =>
      simp only [M.bind, copyRecord]
      cases q : w.records[i]? with
      | none => exact same (by simp only [Machine.run1, machine, e, q])
      | some r =>
        refine Gives.less (k := 1) (Gives.on ?_ (rest (.record w.records.size) { w with records := w.records.push ⟨r.parent, r.cells⟩ }))
        simp only [Machine.run1, machine, e, q]
    | _ => exact same (by simp only [Machine.run1, machine, e])

/-- What the evaluator does of statements with fuel `n`, the machine does. -/
structure SameStmt (c : Ctx W) (n : Nat) : Prop where
  stmt : ∀ labels st env K w, Does c n ⟨.stmt labels st, env, K⟩ w (evalStmt c env n labels st w) K (compAt env K)
  block : ∀ body env K w, Does c n ⟨.block body, env, K⟩ w (evalBlock c env n body w) K (compAt env K)
  list : ∀ body env K w, Does c n ⟨.list body, env, K⟩ w (evalList c env n body w) K (compAt env K)
  loop : ∀ labels e body env K w,
    Does c n ⟨.while labels e body, env, K⟩ w (evalWhile c env n labels e body w) K (compAt env K)
  doLoop : ∀ labels e body env K w,
    Does c n ⟨.doWhile labels e body, env, K⟩ w (evalDo c env n labels e body w) K (compAt env K)
  forLoop : ∀ labels lets e u body env K w,
    Does c n ⟨.for labels lets e u body, env, K⟩ w (evalFor c env n labels lets e u body w) K (compIn K)
  cases : ∀ (v : Value) rest all env K w (g : Option (List (Option Expr × List Stmt)) → M (State W) Comp),
    (∀ found w, Does c n ⟨.list (bodies (found.getD (fromDefault all))), env, K⟩ w (g found w) K (compAt env K)) →
    Does c n ⟨.cases v rest all, env, K⟩ w ((evalCases c env n v rest >>= g) w) K (compAt env K)

theorem okComp {r : Comp} : Does c n ⟨.comp r.up, env, K⟩ w (some (.ok r, w)) K (compAt env K) :=
  Gives.ok (post := compAt env K) rfl
theorem okCompIn {r : Comp} : Does c n ⟨.comp r.up, env, K⟩ w (some (.ok r, w)) K (compIn K) :=
  Gives.ok (post := compIn K) ⟨env, rfl⟩

/-- A loop's or a `switch`'s completion, out of the scope `env'` of its own -/
theorem breaks {env' : Value} {r : Comp} :
    Does c n ⟨.comp r.up, env', .leave env :: .breakable :: K⟩ w (some (.ok (Js.afterBreak r), w)) K (compAt env K) := by
  refine Does.next' (by rfl) (Does.next' (by rfl) ?_)
  rw [afterBreak_up]; exact okComp

theorem sameStmt (c : Ctx W) : ∀ n, SameStmt c n
  | 0 => ⟨fun _ _ _ _ _ => rfl, fun _ _ _ _ => rfl, fun _ _ _ _ => rfl, fun _ _ _ _ _ _ => rfl, fun _ _ _ _ _ _ => rfl,
      fun _ _ _ _ _ _ _ _ => rfl, fun _ _ _ _ _ _ _ _ => rfl⟩
  | n + 1 => by
    have ih := sameStmt c n
    have ex := (sameExpr c n).expr
    constructor
    · intro labels st env K w
      cases st with
      | expr e =>
        refine Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact Does.next' (by rfl) okComp
      | «let» x e =>
        have rest : ∀ v s (w : State W), valAt env (.decl x :: K) v s →
            Does c n s w ((initBinding env x v >>= fun _ => (Pure.pure Comp.normal : M (State W) Comp)) w) K (compAt env K) := by
          rintro v _ w rfl
          refine Gives.less (k := 1) (Gives.on (s₁ := ⟨.comp .normal, env, K⟩) (w₁ := match env with
            | .record a => w.put a (.name x) v
            | _ => w) ?_ ?_)
          · simp only [Machine.run1, machine, step, value]; cases env <;> rfl
          · cases env <;> exact okComp
        cases e with
        | none => exact Does.next (by rfl) (rest .undef _ w rfl)
        | some e => exact Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) rest)
      | const x e =>
        refine Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) ?_)
        rintro v _ w rfl
        refine Gives.less (k := 1) (Gives.on (s₁ := ⟨.comp .normal, env, K⟩) (w₁ := match env with
          | .record a => w.put a (.name x) v
          | _ => w) ?_ ?_)
        · simp only [Machine.run1, machine, step, value]; cases env <;> rfl
        · cases env <;> exact okComp
      | declare x constant => exact Does.next (by rfl) okComp
      | var x e =>
        cases e with
        | none => exact Does.next (by rfl) okComp
        | some e =>
          have g := (sameExpr c (n + 1)).expr (.assign x e) env (.exprDone :: K) w
          have q : evalStmt c env (n + 1) labels (.var x (some e)) w =
              (evalExpr c env (n + 1) (.assign x e) >>= fun _ => (Pure.pure Comp.normal : M (State W) Comp)) w := by
            simp only [evalStmt, evalExpr, bind, M.bind, Pure.pure, M.pure]
            cases Js.resolve env x w with
            | none => rfl
            | some r =>
              obtain ⟨r, w⟩ := r
              cases r with
              | thr v => rfl
              | ok ref =>
                simp only
                cases evalExpr c env n e w with
                | none => rfl
                | some r =>
                  obtain ⟨r, w⟩ := r
                  cases r with
                  | thr v => rfl
                  | ok v =>
                    simp only
                    cases putValue c ref x v w with
                    | none => rfl
                    | some r => obtain ⟨r, w⟩ := r; cases r <;> rfl
          rw [q]
          refine Does.next' (by rfl) (Does.bind g (by falls) ?_)
          rintro v _ w rfl
          exact Does.next' (by rfl) okComp
      | block body => exact Does.next (by rfl) (ih.block body env K w)
      | ite e a b =>
        refine Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact Does.test (t := .truthy v) (by rfl) (ih.block a env K w) (ih.block b env K w)
      | «while» e body =>
        refine Does.next (by rfl) (Does.bind (ih.loop labels e body env _ w) (by falls) ?_)
        rintro r _ w rfl
        exact Does.next' (by rfl) (by rw [afterBreak_up]; exact okComp)
      | doWhile body e =>
        refine Does.next (by rfl) (Does.bind (ih.doLoop labels e body env _ w) (by falls) ?_)
        rintro r _ w rfl
        exact Does.next' (by rfl) (by rw [afterBreak_up]; exact okComp)
      | «for» init e u body =>
        refine Does.alloc (by rfl) fun inner w => ?_
        refine Does.next' (by rfl) (Does.bind (ih.list init inner _ w) (by falls) ?_)
        rintro r _ w rfl
        refine Does.pass (by rfl) fun first w => ?_
        refine Does.next' (by rfl) (Does.bind (ih.forLoop labels _ e u body first _ w) (by falls) ?_)
        rintro r _ w ⟨env', rfl⟩
        exact breaks
      | brk l => exact Does.next (by rfl) (okComp (r := .brk l))
      | cont l => exact Does.next (by rfl) (okComp (r := .cont l))
      | ret e =>
        cases e with
        | none => exact Does.next (by rfl) (okComp (r := .ret .undef))
        | some e =>
          refine Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) ?_)
          rintro v _ w rfl
          exact Does.next' (by rfl) (okComp (r := .ret v))
      | throw e =>
        refine Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact Does.next' (by rfl) (Gives.thr ⟨env, rfl⟩)
      | labeled l st =>
        refine Does.next (by rfl) (Does.bind (ih.stmt (l :: labels) st env _ w) (by falls) ?_)
        rintro r _ w rfl
        exact Does.next' (by rfl) (by rw [leavesLabel_up]; exact okComp)
      | tryCatch body x handler =>
        refine Does.next (by rfl) ?_
        have g := ih.block body env (.tryCatch env x handler :: K) w
        simp only [evalStmt]
        cases q : evalBlock c env n body w with
        | none => rw [q] at g; exact g
        | some r =>
          obtain ⟨r, w'⟩ := r
          rw [q] at g
          cases r with
          | ok r =>
            obtain ⟨_, rfl, k, g⟩ := g
            exact Gives.after g (Does.next' (by rfl) okComp)
          | thr v =>
            obtain ⟨_, ⟨env', rfl⟩, k, g⟩ := g
            refine Gives.after g ?_
            cases x with
            | none => exact Does.next' (by rfl) (ih.block handler env K w')
            | some x =>
              refine Gives.less (k := 1) (Does.alloc (cells := [(.name x, ⟨some v, false⟩)]) (by rfl) fun inner w => ?_)
              refine Does.next' (by rfl) (Does.via (ih.block handler inner _ w) (by falls) ?_)
              rintro r _ w rfl
              exact ⟨_, rfl, 1, .step (run1_next (by rfl)) .refl⟩
      | tryFinally body final =>
        refine Does.next (by rfl) ?_
        have g := ih.block body env (.tryFinally env final :: K) w
        simp only [evalStmt]
        cases q : evalBlock c env n body w with
        | none => rw [q] at g; exact g
        | some r =>
          obtain ⟨r, w'⟩ := r
          rw [q] at g
          cases r with
          | ok r =>
            obtain ⟨_, rfl, k, g⟩ := g
            refine Gives.after g (Does.next' (by rfl) ?_)
            have g := ih.block final env (.finallyComp r.up :: K) w'
            simp only
            cases q : evalBlock c env n final w' with
            | none => rw [q] at g; exact g
            | some f =>
              obtain ⟨f, w''⟩ := f
              rw [q] at g
              cases f with
              | thr v =>
                obtain ⟨_, ⟨env', rfl⟩, k, g⟩ := g
                exact Gives.after g (Does.next' (by rfl) (Gives.thr ⟨_, rfl⟩))
              | ok f =>
                obtain ⟨_, rfl, k, g⟩ := g
                refine Gives.after g ?_
                cases f <;> exact Does.next' (by rfl) okComp
          | thr v =>
            obtain ⟨_, ⟨env', rfl⟩, k, g⟩ := g
            refine Gives.after g (Does.next' (by rfl) ?_)
            have g := ih.block final env (.finallyThrow v :: K) w'
            simp only
            cases q : evalBlock c env n final w' with
            | none => rw [q] at g; exact g
            | some f =>
              obtain ⟨f, w''⟩ := f
              rw [q] at g
              cases f with
              | thr v =>
                obtain ⟨_, ⟨env', rfl⟩, k, g⟩ := g
                exact Gives.after g (Does.next' (by rfl) (Gives.thr ⟨_, rfl⟩))
              | ok f =>
                obtain ⟨_, rfl, k, g⟩ := g
                refine Gives.after g ?_
                cases f with
                | normal => exact Does.next' (by rfl) (Gives.thr ⟨_, rfl⟩)
                | _ => exact Does.next' (by rfl) okComp
      | switch e cases =>
        refine Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) ?_)
        rintro v _ w rfl
        refine Gives.less (k := 1) (Does.alloc (by rfl) fun inner w => ?_)
        refine Does.next' (by rfl) ?_
        have g := ih.cases v cases cases inner (.leave env :: .breakable :: K) w
          (fun found => evalList c inner n (bodies (found.getD (fromDefault cases))))
          (fun found w => ih.list _ inner _ w)
        have q : ∀ (a : M (State W) (Option (List (Option Expr × List Stmt)))) (b : _ → M (State W) Comp),
            (a >>= fun found => b found >>= fun r => (Pure.pure (Js.afterBreak r) : M (State W) Comp)) w =
              ((a >>= b) >>= fun r => (Pure.pure (Js.afterBreak r) : M (State W) Comp)) w := by
          intro a b
          simp only [bind, M.bind]
          cases a w with
          | none => rfl
          | some r => obtain ⟨r, w⟩ := r; cases r <;> rfl
        refine (q _ _) ▸ Does.bind g (by falls) ?_
        rintro r _ w rfl
        exact breaks
    · intro body env K w
      refine Does.alloc (by rfl) fun inner w => ?_
      refine Does.next' (by rfl) (Does.via (ih.list body inner _ w) (by falls) ?_)
      rintro r _ w rfl
      exact ⟨_, rfl, 1, .step (run1_next (by rfl)) .refl⟩
    · intro body env K w
      cases body with
      | nil => exact Does.next (by rfl) okComp
      | cons st rest =>
        refine Does.next (by rfl) (Does.bind (ih.stmt [] st env _ w) (by falls) ?_)
        rintro r _ w rfl
        cases r with
        | normal => exact Does.next' (by rfl) (ih.list rest env K w)
        | _ => exact Does.next' (by rfl) okComp
    · intro labels e body env K w
      refine Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) ?_)
      rintro v _ w rfl
      refine Does.test (t := .truthy v) (by rfl) ?_ okComp
      refine Does.bind (ih.block body env _ w) (by falls) ?_
      rintro r _ w rfl
      cases q : Js.loopContinues labels r with
      | true => exact Does.next' (by simp only [step, completion, loopContinues_up, q]; rfl) (ih.loop labels e body env K w)
      | false => exact Does.next' (by simp only [step, completion, loopContinues_up, q]; rfl) okComp
    · intro labels e body env K w
      refine Does.next (by rfl) (Does.bind (ih.block body env _ w) (by falls) ?_)
      rintro r _ w rfl
      cases q : Js.loopContinues labels r with
      | false => exact Does.next' (by simp only [step, completion, loopContinues_up, q]; rfl) okComp
      | true =>
        refine Does.next' (by simp only [step, completion, loopContinues_up, q]; rfl) (Does.bind (ex e env _ w) (by falls) ?_)
        rintro v _ w rfl
        exact Does.test (t := .truthy v) (by rfl) (ih.doLoop labels e body env K w) okComp
    · intro labels lets e u body env K w
      have rest : ∀ v s (w : State W), valAt env (.forTest labels lets e u body :: K) v s →
          Does c n s w ((if toBoolean v then (do
            let r ← evalBlock c env n body
            if Js.loopContinues labels r then do
              let next ← copyRecord lets env
              let _ ← match u with
                | some u => evalExpr c next n u
                | none => Pure.pure .undef
              evalFor c next n labels lets e u body
            else Pure.pure r) else Pure.pure .normal : M (State W) Comp) w) K (compIn K) := by
        rintro v _ w rfl
        refine Does.test (t := .truthy v) (by rfl) ?_ okCompIn
        refine Does.bind (ih.block body env _ w) (by falls) ?_
        rintro r _ w rfl
        cases q : Js.loopContinues labels r with
        | false => exact Does.next' (by simp only [step, completion, loopContinues_up, q]; rfl) okCompIn
        | true =>
          refine Does.pass (f := .enterNext labels lets e u body) (K := K)
            (by simp only [step, completion, loopContinues_up, q]; rfl) fun next w => ?_
          cases u with
          | none => exact Does.next' (by rfl) (ih.forLoop labels lets e none body next K w)
          | some u =>
            refine Does.next' (by rfl) (Does.bind (ex u next _ w) (by falls) ?_)
            rintro v _ w rfl
            exact Does.next' (by rfl) (ih.forLoop labels lets e (some u) body next K w)
      cases e with
      | none => exact Does.next (by rfl) (rest (.bool true) _ w rfl)
      | some e => exact Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) rest)
    · intro v rest all env K w g hg
      have hg' : ∀ found w, Does c n ⟨.list (bodies (found.getD (fromDefault all))), env, K⟩ w (g found w) K (compAt env K) :=
        fun found w => (hg found w).less
      cases rest with
      | nil => exact Does.next (by rfl) (hg' none w)
      | cons cl rest =>
        obtain ⟨e, body⟩ := cl
        cases e with
        | none => exact Does.next (by rfl) (ih.cases v rest all env K w g hg')
        | some e =>
          have q : (evalCases c env (n + 1) v ((some e, body) :: rest) >>= g) w =
              (evalExpr c env n e >>= fun t => if (Cond.same v t).holds then g (some ((some e, body) :: rest))
                else evalCases c env n v rest >>= g) w := by
            simp only [evalCases, bind, M.bind, Cond.holds]
            cases evalExpr c env n e w with
            | none => rfl
            | some r =>
              obtain ⟨r, w⟩ := r
              cases r with
              | thr v => rfl
              | ok t =>
                have k : ∀ b : Bool, M.bind (if b = true then Pure.pure (some ((some e, body) :: rest)) else evalCases c env n v rest) g w =
                    (if b = true then g (some ((some e, body) :: rest)) else M.bind (evalCases c env n v rest) g) w := by
                  intro b; cases b <;> rfl
                exact k _
          rw [q]
          refine Does.next (by rfl) (Does.bind (ex e env _ w) (by falls) ?_)
          rintro t _ w rfl
          exact Does.test (t := .same v t) (by rfl) (hg' (some ((some e, body) :: rest)) w) (ih.cases v rest all env K w g hg')

theorem machine_key (h : Host (State W)) (f : Fn) (scope this : Value) (args : List Value) (w : State W) (n : Nat) :
    match evalCall h f scope this args n w with
      | some r => ∃ k, (machine f.strict).run h k (.start f scope (entryCells f this args)) w = some r
      | none => (machine f.strict).run h n (.start f scope (entryCells f this args)) w = none := by
    let c : Ctx W := ⟨h, f.strict⟩
    have g : Gives (machine f.strict) h n (.start f scope (entryCells f this args)) w
        (evalBlock c (.record w.records.size) n f.body { w with records := w.records.push ⟨scope, entryCells f this args⟩ })
        (thrAt []) (compAt (.record w.records.size) []) := by
      refine Gives.less (k := 1) (Gives.on (s₁ := ⟨.val (.record w.records.size), scope, [.enterCall f.body]⟩)
        (w₁ := { w with records := w.records.push ⟨scope, entryCells f this args⟩ }) (by rfl) ?_)
      exact Does.next' (c := c) (by rfl) ((sameStmt c n).block f.body _ [] _)
    show match (M.bind (newRecord scope (entryCells f this args)) (fun env => evalBlock c env n f.body >>= fun r => match r with
      | .ret v => Pure.pure v
      | _ => Pure.pure .undef) w : Option (Res Value × State W)) with | some r => _ | none => _
    simp only [M.bind, newRecord, bind]
    cases q : evalBlock c (.record w.records.size) n f.body { w with records := w.records.push ⟨scope, entryCells f this args⟩ } with
    | none => rw [q] at g; exact g
    | some r =>
      obtain ⟨r, w'⟩ := r
      rw [q] at g
      cases r with
      | thr v =>
        obtain ⟨_, ⟨env, rfl⟩, k, g⟩ := g
        exact ⟨1 + k, by rw [g.run 1]; rfl⟩
      | ok r =>
        obtain ⟨_, rfl, k, g⟩ := g
        cases r <;> exact ⟨1 + k, by rw [g.run 1]; rfl⟩

/-- What the machine, begun on a call, ends with in so many steps the evaluator does in as many. -/
theorem machine_fuel (h : Host (State W)) (f : Fn) (scope this : Value) (args : List Value) (w : State W) (r : Res Value × State W) (n : Nat)
    (e : (machine f.strict).run h n (.start f scope (entryCells f this args)) w = some r) : evalCall h f scope this args n w = some r := by
  have g := machine_key h f scope this args w n
  cases q : evalCall h f scope this args n w with
  | none => rw [q] at g; simp only at g; rw [g] at e; cases e
  | some r' =>
    rw [q] at g
    obtain ⟨k, g⟩ := g
    have a := run_some (k := k) e
    have b := run_some (k := n) g
    rw [Nat.add_comm, b] at a
    exact a

/-- The machine, begun on a call, ends as the evaluator says, and does not end if that does not. -/
theorem machine_eval (h : Host (State W)) (f : Fn) (scope this : Value) (args : List Value) (w : State W) (r : Res Value × State W) :
    (∃ n, evalCall h f scope this args n w = some r) ↔
      ∃ n, (machine f.strict).run h n (.start f scope (entryCells f this args)) w = some r := by
  constructor
  · rintro ⟨n, e⟩
    have g := machine_key h f scope this args w n
    rw [e] at g
    exact g
  · exact fun ⟨n, e⟩ => ⟨n, machine_fuel h f scope this args w r n e⟩

end J
end Js

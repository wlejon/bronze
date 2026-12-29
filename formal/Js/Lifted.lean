/-
An operation with a host that leaves the program's records alone (`Host.lift`)
does what it does with the host itself, and leaves the records as they were.
-/
import Js.Side
namespace Js

variable {W α β : Type}

/-- `m'` is `m`, beside records it leaves alone. -/
def Lifts (m' : M (State W) α) (m : M W α) : Prop := ∀ recs w, m' ⟨recs, w⟩ = (m w).map fun (r, w) => (r, ⟨recs, w⟩)

theorem Lifts.pure (a : α) : Lifts (Pure.pure a : M (State W) α) (Pure.pure a) := fun _ _ => rfl
theorem Lifts.pure' (a : α) : Lifts (M.pure a : M (State W) α) (M.pure a) := fun _ _ => rfl

theorem Lifts.bind {m' : M (State W) α} {m : M W α} {f' : α → M (State W) β} {f : α → M W β} (a : Lifts m' m) (b : ∀ x, Lifts (f' x) (f x)) :
    Lifts (m' >>= f') (m >>= f) := by
  intro recs w
  simp only [Bind.bind, M.bind, a recs w]
  cases m w with
  | none => rfl
  | some r =>
    obtain ⟨r, w⟩ := r
    cases r with
    | ok x => exact b x recs w
    | thr v => rfl

variable (h : Host W)

theorem lifts_fail (k : ErrorKind) (msg : String) : Lifts (fail h.lift k msg : M (State W) α) (fail h k msg) := fun _ _ => rfl

theorem lifts_toPrimitive (v : Value) (hint : Hint) : Lifts (toPrimitive h.lift v hint) (toPrimitive h v hint) := by
  intro recs w; cases v <;> rfl

theorem lifts_primitiveToNumber (v : Value) : Lifts (primitiveToNumber h.lift v) (primitiveToNumber h v) := by
  intro recs w; cases v <;> rfl

theorem lifts_primitiveToString (v : Value) : Lifts (primitiveToString h.lift v) (primitiveToString h v) := by
  intro recs w; cases v <;> rfl

theorem lifts_toNumber (v : Value) : Lifts (toNumber h.lift v) (toNumber h v) :=
  (lifts_toPrimitive h v .number).bind fun p => lifts_primitiveToNumber h p

theorem lifts_toNumeric (v : Value) : Lifts (toNumeric h.lift v) (toNumeric h v) := by
  refine (lifts_toPrimitive h v .number).bind fun p => ?_
  split
  · exact .pure _
  · exact (lifts_primitiveToNumber h _).bind fun n => .pure _

theorem lifts_numericOperator (op : BinOp) (a b : Value) : Lifts (numericOperator h.lift op a b) (numericOperator h op a b) := by
  unfold numericOperator
  split
  · split <;> exact .pure _
  · split <;> first | exact .pure _ | exact lifts_fail h _ _ | (split <;> first | exact lifts_fail h _ _ | exact .pure _)
  · exact lifts_fail h _ _

theorem lifts_applyOperator (op : BinOp) (a b : Value) : Lifts (applyOperator h.lift op a b) (applyOperator h op a b) := by
  unfold applyOperator
  split
  · refine (lifts_toPrimitive h a .default).bind fun x => (lifts_toPrimitive h b .default).bind fun y => ?_
    split
    · exact (lifts_primitiveToString h x).bind fun _ => (lifts_primitiveToString h y).bind fun _ => .pure _
    · exact (lifts_toNumeric h x).bind fun _ => (lifts_toNumeric h y).bind fun _ => lifts_numericOperator h op _ _
  · exact (lifts_toNumeric h a).bind fun _ => (lifts_toNumeric h b).bind fun _ => lifts_numericOperator h op _ _

theorem lifts_lessPrimitive (a b : Value) : Lifts (lessPrimitive h.lift a b) (lessPrimitive h a b) := by
  unfold lessPrimitive
  split
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · refine (lifts_toNumeric h _).bind fun x => (lifts_toNumeric h _).bind fun y => ?_
    split <;> exact .pure _

theorem lifts_isLessThan (a b : Value) (l : Bool) : Lifts (isLessThan h.lift a b l) (isLessThan h a b l) := by
  unfold isLessThan
  split
  · exact (lifts_toPrimitive h a .number).bind fun _ => (lifts_toPrimitive h b .number).bind fun _ => lifts_lessPrimitive h _ _
  · exact (lifts_toPrimitive h b .number).bind fun _ => (lifts_toPrimitive h a .number).bind fun _ => lifts_lessPrimitive h _ _

theorem lifts_isLooselyEqual (a b : Value) : Lifts (isLooselyEqual h.lift a b) (isLooselyEqual h a b) := by
  have p : ∀ v, Lifts (h.lift.toPrimitive v .default) (h.toPrimitive v .default) := fun _ _ _ => rfl
  unfold isLooselyEqual
  split
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact (p a).bind fun _ => .pure _
  · exact (p b).bind fun _ => .pure _
  · exact .pure _

theorem lifts_binary (op : BinOp) (a b : Value) : Lifts (binary h.lift op a b) (binary h op a b) := by
  cases op
  case seq => exact .pure _
  case sne => exact .pure _
  case eq => exact (lifts_isLooselyEqual h a b).bind fun _ => .pure _
  case ne => exact (lifts_isLooselyEqual h a b).bind fun _ => .pure _
  case lt => exact (lifts_isLessThan h a b true).bind fun _ => .pure _
  case gt => exact (lifts_isLessThan h b a false).bind fun _ => .pure _
  case le => exact (lifts_isLessThan h b a false).bind fun _ => .pure _
  case ge => exact (lifts_isLessThan h a b true).bind fun _ => .pure _
  case «in» =>
    simp only [binary]
    split
    · have p : Lifts (h.lift.has b a) (h.has b a) := fun _ _ => rfl
      exact p.bind fun _ => .pure _
    · exact lifts_fail h _ _
  case instanceOf =>
    simp only [binary]
    split
    · have p : Lifts (h.lift.instanceOf a b) (h.instanceOf a b) := fun _ _ => rfl
      exact p.bind fun _ => .pure _
    · exact lifts_fail h _ _
  all_goals exact lifts_applyOperator h _ a b

theorem lifts_unary (op : UnOp) (v : Value) : Lifts (unary h.lift op v) (unary h op v) := by
  cases op
  case pos => exact (lifts_toNumber h v).bind fun _ => .pure _
  case neg => refine (lifts_toNumeric h v).bind fun x => ?_; split <;> exact .pure _
  case bnot => refine (lifts_toNumeric h v).bind fun x => ?_; split <;> exact .pure _
  all_goals exact .pure _

theorem lifts_perform (o : Op) (args : List Value) : Lifts (perform h.lift o args) (perform h o args) := by
  unfold perform
  split
  · exact lifts_binary h _ _ _
  · exact lifts_unary h _ _
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact .pure _
  · exact lifts_toNumeric h _
  · exact .pure _
  · exact ((lifts_toPrimitive h _ .string).bind fun _ => lifts_primitiveToString h _).bind fun _ => .pure _
  · exact .pure _
  · exact lifts_fail h _ _
  · split
    · exact fun _ _ => rfl
    · exact .pure _
  · split
    · exact fun _ _ => rfl
    · exact .pure _
  · exact Lifts.bind (m := h.perform _ _) (fun _ _ => rfl) fun _ => .pure _
  · exact .pure _

/-- Two of one operation in one world, each beside records of its own -/
theorem perform_twice (o : Op) (args : List Value) (w₁ w₂ : State W) (e : w₁.world = w₂.world) :
    (perform h.lift o args w₁ = none ∧ perform h.lift o args w₂ = none) ∨
    ∃ r w, perform h.lift o args w₁ = some (r, ⟨w₁.records, w⟩) ∧ perform h.lift o args w₂ = some (r, ⟨w₂.records, w⟩) := by
  have a := lifts_perform h o args w₁.records w₁.world
  have b := lifts_perform h o args w₂.records w₂.world
  rw [← e] at b
  cases q : perform h o args w₁.world with
  | none => rw [q] at a b; left; exact ⟨a, by obtain ⟨r, w⟩ := w₂; cases e; exact b⟩
  | some r =>
    obtain ⟨r, w⟩ := r
    rw [q] at a b
    right
    exact ⟨r, w, a, by obtain ⟨r, w⟩ := w₂; cases e; exact b⟩

end Js

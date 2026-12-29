/-
What a side asks the platform for, in one form where two operations ask for the
same (`asked`), and what the side is given of what the platform gives (`answer`).
-/
import Js.Sym
import Js.Simulate
namespace Js

/-- An operation as it is asked for, in one form where two say the same -/
structure Asked where
  op : Op
  args : List T
  negates : Bool := false      -- what the side is given is the opposite of what the operation gives
  deriving DecidableEq

def termKey : T → Option Str
  | .val v => keyText v
  | _ => none

/-- `!=` is the opposite of `==`, and `a[0]` is `a["0"]`. -/
def asked (o : Op) (args : List T) : Asked :=
  match o, args with
  | .bin .ne, [a, b] => ⟨.bin .eq, [a, b], true⟩
  | .host op, args => ⟨.host (op.named termKey args).1, (op.named termKey args).2, false⟩
  | o, args => ⟨o, args, false⟩

def Op.stores : Op → Bool
  | .host op => op.stores
  | _ => false

/-- What is delivered of what was asked for, if that gives `t` -/
def answer (q : Asked) (t : T) : T :=
  if q.op.stores then q.args.getLastD (.val .undef) else if q.negates then T.not t else t

def Op.isRaise : Op → Bool
  | .raise _ _ => true
  | _ => false

/-- The function an operation makes, if it makes one -/
def Op.makes : Op → Option Nat
  | .host (.closure c) => some c
  | _ => none

theorem Op.makes_ok {o : Op} {c : Nat} (e : o.makes = some c) : o = .host (.closure c) := by
  unfold Op.makes at e
  split at e
  · cases e; rfl
  · cases e

/-- An access by a key that is told is the one by its text, with whatever the terms stand for. -/
theorem named_eval (ρ : Valuation) (op : HostOp) (args : List T) :
    (op.named termKey args).1.named keyText ((op.named termKey args).2.map (T.eval ρ)) = op.named keyText (args.map (T.eval ρ)) := by
  have told : ∀ {k : T} {s : Str}, termKey k = some s → keyText (k.eval ρ) = some s := by
    intro k s e
    cases k <;> first | exact e | cases e
  cases op
  case getAt =>
    match args with
    | [a, k] =>
      cases q : termKey k with
      | none => simp only [HostOp.named, q]
      | some s => simp only [HostOp.named, q, List.map_cons, List.map_nil, told q]
    | [] | [_] | _ :: _ :: _ :: _ => rfl
  case setAt st =>
    match args with
    | [a, k, v] =>
      cases q : termKey k with
      | none => simp only [HostOp.named, q]
      | some s => simp only [HostOp.named, q, List.map_cons, List.map_nil, told q]
    | [] | [_] | [_, _] | _ :: _ :: _ :: _ :: _ => rfl
  all_goals rfl

theorem named_stores {V : Type} (key : V → Option Str) (d : V) (op : HostOp) (args : List V) :
    (op.named key args).1.stores = op.stores ∧ (op.stores = true → (op.named key args).2.getLastD d = args.getLastD d) := by
  unfold HostOp.named
  split
  · split <;> exact ⟨rfl, fun e => by cases e⟩
  · split <;> exact ⟨rfl, fun _ => rfl⟩
  · exact ⟨rfl, fun _ => rfl⟩

theorem stores_ok {o : Op} {args : List Value} {W : Type} {h : Host W} {w u : W} {v : Value} (s : o.stores = true)
    (e : perform h o args w = some (.ok v, u)) : v = args.getLastD .undef := by
  cases o <;> first | (cases s; done) | skip
  next op =>
  obtain ⟨a, b⟩ := named_stores keyText .undef op args
  simp only [perform, bind, M.bind, a, show op.stores = true from s, ite_true, b s, Pure.pure, M.pure] at e
  split at e <;> cases e
  rfl

/-- What the side is given, of a value -/
def Asked.given (q : Asked) (v : Value) : Value := if q.negates then quiet (.un .not) [v] else v

theorem asked_ok (o : Op) (args : List T) (ρ : Valuation) :
    IsAsked o (args.map (T.eval ρ)) (asked o args).op ((asked o args).args.map (T.eval ρ)) (asked o args).given := by
  intro W h w
  have same : ∀ x : Option (Res Value × W), x = x.map fun (r, w) => (r.through fun v => v, w) := by
    intro x
    match x with
    | none => rfl
    | some (.ok _, _) => rfl
    | some (.thr _, _) => rfl
  have either : asked o args = ⟨o, args, false⟩ ∨ (∃ a b, o = .bin .ne ∧ args = [a, b]) ∨ ∃ op, o = .host op := by
    unfold asked
    split
    · next a b => exact .inr (.inl ⟨a, b, rfl, rfl⟩)
    · exact .inr (.inr ⟨_, rfl⟩)
    · exact .inl rfl
  rcases either with e | ⟨a, b, rfl, rfl⟩ | ⟨op, rfl⟩
  · rw [e]; exact same _
  rotate_left
  · have e : perform h (.host op) (args.map (T.eval ρ)) = perform h (asked (.host op) args).op ((asked (.host op) args).args.map (T.eval ρ)) := by
      simp only [asked, perform, named_eval]
    rw [e]; exact same _
  · simp only [asked, List.map_cons, List.map_nil, perform, binary, bind, M.bind]
    cases isLooselyEqual h (a.eval ρ) (b.eval ρ) w with
    | none => rfl
    | some r => obtain ⟨r, w⟩ := r; cases r <;> rfl

/-- What is delivered stands for what the side is given. -/
theorem answer_ok {q : Asked} {t : T} {ρ : Valuation} (n : q.negates = true → q.op.stores = false)
    (e : May q.op (q.args.map (T.eval ρ)) (.ok (t.eval ρ))) : (answer q t).eval ρ = q.given (t.eval ρ) := by
  obtain ⟨W, h, w, u, e⟩ := e
  unfold answer Asked.given
  split
  · next s =>
    have : q.negates = false := by
      cases x : q.negates
      · rfl
      · rw [n x] at s; cases s
    rw [this, stores_ok s e]
    simp only [Bool.false_eq_true, ite_false, List.getLastD_eq_getLast?, List.getLast?_map]
    cases q.args.getLast? <;> rfl
  · split
    · exact T.eval_not ρ t
    · rfl

theorem asked_negates (o : Op) (args : List T) : (asked o args).negates = true → (asked o args).op.stores = false := by
  unfold asked
  split
  · exact fun _ => rfl
  · exact fun e => by cases e
  · exact fun e => by cases e

/-- Operands that are the same are so in the one form. -/
theorem asked_same {o : Op} {args : List T} {ρ ρ' : Valuation} (e : args.map (T.eval ρ') = args.map (T.eval ρ)) :
    (asked o args).args.map (T.eval ρ') = (asked o args).args.map (T.eval ρ) := by
  unfold asked
  split
  · exact e
  · next op args =>
    simp only [HostOp.named]
    split
    · split
      · simp only [List.map_cons, List.map_nil, List.cons.injEq] at e ⊢; exact ⟨e.1, trivial⟩
      · exact e
    · split
      · simp only [List.map_cons, List.map_nil, List.cons.injEq] at e ⊢; exact ⟨e.1, e.2.2.1, trivial⟩
      · exact e
    · exact e
  · exact e

theorem may_raise {k : ErrorKind} {m : String} {args : List Value} {v : Value} : ¬May (.raise k m) args (.ok v) := by
  rintro ⟨W, h, w, w', e⟩
  simp only [perform, fail] at e
  cases e

end Js

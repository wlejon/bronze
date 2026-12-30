/-
Whole programs: a program whose functions are read with some steps moved, and
the same program with each step where the code has it (`runs`). With what the
other two checkers say, from the source to that (`source_in_order`,
`called_in_order`).
-/
import Js.Follows
import Js.Literal
namespace Js.Moves
open Il

variable {W : Type} {P : Platform W} {S : Settled P}

/-- Each function of the program is accepted. With `real`, calls by a name are what they are. -/
def Follow (real : Bool) (ils₁ ils₂ : Nat → Option Il.Func) : Prop :=
  ∀ g a, ils₁ g = some a → ∃ b n hid knows, ils₂ g = some b ∧ follows real n hid knows a b = true

/-- A call of the `i`th function that was made, by what runs a function's code -/
def callBy (run : Platform.CodeOf W) : CallOf W := fun i this args s => match s.world.made[i]? with
  | none => none
  | some m => run m.code m.scope this args s

/-- With `direct`, a function's code may run that of another. -/
def hostOf (P : Platform W) (direct : Bool) (run : Platform.CodeOf W) (n : Nat) : Host (St W) :=
  if direct then P.realHost run (callBy run) n else P.host (callBy run) n

/-- What the code of a function does, with calls in it at most so many deep -/
def exec (P : Platform W) (direct : Bool) (code : Nat → Option (Platform.Coded (I Value))) : Nat → Platform.CodeOf W
  | 0 => fun _ _ _ _ _ => none
  | n + 1 => fun g scope this args s => match code g with
    | none => none
    | some c => c.machine.run (hostOf P direct (exec P direct code n) n) n (c.start scope this args) s

theorem callBy_code (code : Nat → Option (Platform.Coded (I Value))) (n : Nat) : callBy (P.codeOf code n) = P.realCall code n := by
  funext i this args s
  simp only [callBy, Platform.realCall]
  cases s.world.made[i]? <;> rfl

theorem exec_real (code : Nat → Option (Platform.Coded (I Value))) : ∀ n, exec P true code n = P.codeOf code n
  | 0 => rfl
  | n + 1 => by
    funext g scope this args s
    rw [Platform.codeOf_succ]
    simp only [exec, exec_real code n, hostOf, ite_true, callBy_code]
    cases code g <;> rfl

theorem exec_called (code : Nat → Option (Platform.Coded (I Value))) : ∀ n, callBy (exec P false code n) = P.callOf code n
  | 0 => by
    funext i this args s
    simp only [callBy, exec, Platform.callOf]
    split <;> rfl
  | n + 1 => by
    funext i this args s
    simp only [callBy, exec, Platform.callOf, hostOf, exec_called code n, Bool.false_eq_true, ite_false]
    cases s.world.made[i]? with
    | none => rfl
    | some m => dsimp only; cases code m.code <;> rfl

theorem all_append {π : Renaming} : ∀ {as as' bs bs' : List Value}, π.all as as' → π.all bs bs' → π.all (as ++ bs) (as' ++ bs')
  | [], [], _, _, _, h => h
  | _ :: _, _ :: _, _, _, h, k => ⟨h.1, all_append h.2 k⟩

theorem getD_more {more : List Value} (h : ∀ v ∈ more, v = .undef) : ∀ (as : List Value) (i : Nat), (as ++ more).getD i .undef = as.getD i .undef
  | [], i => by
    rw [List.nil_append, List.getD_eq_getElem?_getD, List.getD_nil]
    cases e : more[i]? with
    | none => rfl
    | some v => exact h v (List.mem_of_getElem? e)
  | _ :: _, 0 => rfl
  | _ :: as, i + 1 => getD_more h as i

/-- A parameter that is given nothing is `undefined`, so to give a function that at the end is to give it nothing. -/
theorem exec_more {direct : Bool} {ils : Nat → Option Il.Func} {more : List Value} (h : ∀ v ∈ more, v = .undef) (n g : Nat) (sc : List Value) (this : Value) (args : List Value) :
    exec P direct (compiledCode ils) n g sc this (args ++ more) = exec P direct (compiledCode ils) n g sc this args := by
  cases n with
  | zero => rfl
  | succ n =>
    funext s
    cases hf : ils g with
    | none => simp only [exec, compiledCode, hf, Option.map_none]
    | some f =>
      have : Il.start f (Il.passed f sc this (args ++ more)) = Il.start f (Il.passed f sc this args) := by
        have e : Il.passed f sc this (args ++ more) = Il.passed f sc this args ++ more := by
          unfold Il.passed; split <;> simp
        have q : ∀ i, (Il.passed f sc this args ++ more).getD i (lit .undef) = (Il.passed f sc this args).getD i (lit .undef) := getD_more h _
        simp only [Il.start, e, q]
      simp only [exec, compiledCode, hf, Option.map_some, this]

/-- The hosts of the two do what is asked of them, if calls in the functions do what they should. -/
theorem hosts {direct : Bool} {run₁ : Platform.CodeOf W} {run₂ : Nat → Platform.CodeOf W} (k : Nat)
    (ih : ∀ {L x a b g sc sc' this this' args args'}, Good S L x a b → x.ren.all sc sc' → x.ren.same this this' → x.ren.all args args' →
      Does S L x (run₁ g sc this args) a (fun n => run₂ n g sc' this' args') b)
    (more : ∀ n g sc this args more, (∀ v ∈ more, v = .undef) → run₂ n g sc this (args ++ more) = run₂ n g sc this args) :
    Hosts S direct (hostOf P direct run₁ k) (fun n => hostOf P direct (run₂ n) n) := by
  have calls : ∀ L, (between S L).Calls (callBy run₁) (fun n => callBy (run₂ n)) := by
    intro L y i i' this this' args args' hi st sa a b gy r a' e
    obtain ⟨c, sc, sc', e₁, e₂, ss⟩ := gy.fns i i' hi
    simp only [callBy, e₁] at e
    obtain ⟨z, r', b', N, p, q, g, m⟩ := ih gy ss st sa r a' e
    exact ⟨z, r', b', N, fun n hn => by simp only [callBy, e₂]; exact p n hn, q, g, m⟩
  have asks : ∀ {run : Platform.CodeOf W} {k : Nat} {o : HostOp} {args : List Value}, (∃ m, o = .get m) ∨ (∃ x, o = .global x) →
      perform (hostOf P direct run k) (.host o) args = P.run (callBy run) k (P.ask (.perform o args)) := by
    intro run k o args h
    rcases h with ⟨m, rfl⟩ | ⟨x, rfl⟩ <;> cases direct <;> exact then_pure _
  refine ⟨fun L => ?_, ?_, fun n => ?_, ?_, ?_, ?_, fun hd n g args rest len hr => ?_⟩
  · have h := (between S L).like_host (calls L) run₁ run₂ k
    cases direct with
    | true => exact h
    | false => exact {
        toPrimitive := h.toPrimitive, instanceOf := h.instanceOf, has := h.has, fail := h.fail
        perform := fun x op args args' n s => by
          have := h.perform x op args args' n s
          cases op <;> first | exact this | cases n }
  · cases direct <;> exact ⟨fun _ _ => rfl, fun _ _ => rfl⟩
  · cases direct <;> exact ⟨fun _ _ => rfl, fun _ _ => rfl⟩
  · intro o args v a h m
    rw [asks h]
    cases k with
    | zero => exact .inr rfl
    | succ k => exact .inl (by simp only [Platform.run, m]; rfl)
  · intro o args v b h m n hn
    rw [asks h]
    obtain ⟨n, rfl⟩ : ∃ z, n = z + 1 := ⟨n - 1, by omega⟩
    simp only [Platform.run, m]; rfl
  · intro L x a b g args args' gd sa
    have asked : Does S L x (P.run (callBy run₁) k (P.ask (.perform (.direct g) args))) a
        (fun n => P.run (callBy (run₂ n)) n (P.ask (.perform (.direct g) args'))) b := fun r a' e =>
      let ⟨y, r', b', N, p, q, g', m⟩ := (between S L).like_run (calls L) k x _ _ ((S.late L).ask (a := .perform (.direct g) args) (a' := .perform (.direct g) args') ⟨rfl, sa⟩) a b gd r a' e
      ⟨y, r', b', N, p, q, g', m⟩
    have plain : ∀ {h : Host (St W)} {args}, perform h (.host (.direct g)) args = h.perform (.direct g) args := fun {h args} => then_pure _
    simp only [plain]
    cases direct with
    | false => exact asked
    | true =>
      match args, args', sa with
      | [], [], _ => exact asked
      | [_], [_], _ => exact asked
      | [_, _], [_, _], _ => exact asked
      | _ :: _ :: this :: args, _ :: _ :: this' :: args', ⟨s₁, s₂, s₃, s₄⟩ => exact ih gd ⟨s₁, s₂, trivial⟩ s₃ s₄
  · subst hd
    match args, len with
    | e :: m :: this :: args, _ =>
      have plain : ∀ {h : Host (St W)} {args}, perform h (.host (.direct g)) args = h.perform (.direct g) args := fun {h args} => then_pure _
      simp only [plain]
      exact more n g [e, m] this args rest hr

/-- What the code of a function does, that of the other reading does, with enough steps, and to the same but for which object is which. -/
theorem runs {ils₁ ils₂ : Nat → Option Il.Func} (direct : Bool) (D : Follow direct ils₁ ils₂) (k : Nat) :
    ∀ {L x a b g sc sc' this this' args args'}, Good S L x a b → x.ren.all sc sc' → x.ren.same this this' → x.ren.all args args' →
      Does S L x (exec P direct (compiledCode ils₁) k g sc this args) a (fun n => exec P direct (compiledCode ils₂) n g sc' this' args') b := by
  induction k with
  | zero => intro _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ e; cases e
  | succ k ih =>
    intro L x a b g sc sc' this this' args args' gd ss st sa r a' e
    cases hf : ils₁ g with
    | none => simp only [exec, compiledCode, hf] at e; cases e
    | some f =>
      obtain ⟨f', n, hid, knows, hf', h⟩ := D g f hf
      simp only [exec, compiledCode, hf, Option.map_some] at e
      have ht : f.this = f'.this := by
        simp only [follows, Bool.and_eq_true, decide_eq_true_eq] at h
        exact h.1.1.1.1.1.1.1
      have passed : x.ren.all (Il.passed f sc this args) (Il.passed f' sc' this' args') := by
        unfold Il.passed
        rw [← ht]
        refine all_append ss ?_
        split
        · exact ⟨st, sa⟩
        · exact sa
      obtain ⟨y, r', b', N, p, q, g', m⟩ := follows_ok (hosts (direct := direct) (run₂ := fun n => exec P direct (compiledCode ils₂) n) k ih fun n g sc this args _ hv => exec_more hv n g sc this args) h k gd passed r a' e
      refine ⟨y, r', b', N + 1, fun n hn => ?_, q, g', m⟩
      obtain ⟨n, rfl⟩ : ∃ z, n = z + 1 := ⟨n - 1, by omega⟩
      simp only [exec, compiledCode, hf', Option.map_some]
      exact p n (by omega) n (by omega)

/-- Before anything is run there is one function, the program's top level, and no record, and nothing is made that only the second has. -/
theorem Good.begin {g : Nat} {π : Names} {w w' : W} (al : (S.late []).Alike π w w') (fn : ∀ i j, π.fn i j → i = 0 ∧ j = 0) (rc : ∀ i j, ¬π.ren.rec_ i j) :
    Good S [] π ⟨#[], ⟨#[⟨g, [.undef, .undef]⟩], w⟩⟩ ⟨#[], ⟨#[⟨g, [.undef, .undef]⟩], w'⟩⟩ where
  rest := al
  recs i j h := (rc i j h).elim
  fns i j h := by
    obtain ⟨rfl, rfl⟩ := fn i j h
    exact ⟨g, _, _, rfl, rfl, rfl, rfl, trivial⟩

/-- The same of a call of a function that was made -/
theorem calls {ils₁ ils₂ : Nat → Option Il.Func} (direct : Bool) (D : Follow direct ils₁ ils₂) {k : Nat} {x : Names} {a b : St W} (gd : Good S [] x a b) {i j : Nat} (hi : x.fn i j)
    {this this' : Value} {args args' : List Value} (st : x.ren.same this this') (sa : x.ren.all args args') {r : Res Value} {a' : St W}
    (e : callBy (exec P direct (compiledCode ils₁) k) i this args a = some (r, a')) :
    ∃ y r' b' N, (∀ n, N ≤ n → callBy (exec P direct (compiledCode ils₂) n) j this' args' b = some (r', b')) ∧ x.Le y ∧ likeRes y r r' ∧
      (S.late []).Alike y a'.world.rest b'.world.rest := by
  obtain ⟨c, sc, sc', e₁, e₂, ss⟩ := gd.fns i j hi
  simp only [callBy, e₁] at e
  obtain ⟨y, r', b', N, p, q, g, m⟩ := runs direct D k gd ss st sa r a' e
  exact ⟨y, r', b', N, fun n hn => by simp only [callBy, e₂]; exact p n hn, m.names, q, g.rest⟩

/-- A program that the second checker accepts: from its source to its compiled code, a call by a name as it is, and each step that `Moves.follows`
compares where the code has it. `ils₁` is the reading that the source is compared with, `ils₂` that without an object for a function called by its
name, and `ils₃` that with each step in its place. -/
theorem source_in_order {lay : Nat → Option Erase.Layout} {spec : Nat → Option Around} {fns : Nat → Option Fn} {ils₁ ils₂ ils₃ : Nat → Option Il.Func}
    (U : Uniform P fun g => ∃ m k, lay m = some k ∧ k.homes.any (·.fn = g) = true)
    (each : ∀ i s, spec i = some s → match fns i, ils₁ i with
      | some f, some il => (∃ tab policy fuel, accept spec f il s tab policy fuel = true) ∨ Agrees W spec f il s
      | none, none => True
      | _, _ => False)
    (second : Erase.Literal lay ils₁ ils₂) (third : Follow true ils₂ ils₃)
    {β : List Link} {a b c d : St W} {x : Erase.Known} {z : Names} (g : Js.Good spec β a b) (gd : Erase.Good lay U x b c) (gz : Good S [] z c d)
    {i j l : Nat} (hi : x.names.fn i j) (hj : z.fn j l) {this this' this'' : Value} {args args' args'' : List Value} (st : x.names.ren.same this this')
    (sa : x.names.ren.all args args') (st' : z.ren.same this' this'') (sa' : z.ren.all args' args'') {n : Nat} {r : Res Value} {a' : St W}
    (h : P.defined fns n i this args a = some (r, a')) :
    ∃ π σ r' r'' d' N, (∀ n, N ≤ n → P.realCall (compiledCode ils₃) n l this'' args'' d = some (r'', d')) ∧
      x.names.Le π ∧ likeRes π r r' ∧ z.Le σ ∧ likeRes σ r' r'' := by
  obtain ⟨π, r', c', N, p, le, q, _⟩ := Erase.source_literal U each second g gd hi st sa h
  have real : ∀ (ils : Nat → Option Il.Func) n, callBy (exec P true (compiledCode ils) n) = P.realCall (compiledCode ils) n := fun ils n => by rw [exec_real]; rfl
  have e := p N (Nat.le_refl N)
  rw [← real] at e
  obtain ⟨σ, r'', d', M, p', le', q', _⟩ := calls true third gz hj st' sa' e
  exact ⟨π, σ, r', r'', d', M, fun n hn => by rw [← real]; exact p' n hn, le, q, le', q'⟩

/-- Any program: from its source to its compiled code read with an object for each function that is called by its name, and with each step that
`Moves.follows` compares where the code has it. -/
theorem called_in_order {spec : Nat → Option Around} {fns : Nat → Option Fn} {ils₁ ils₂ : Nat → Option Il.Func}
    (each : ∀ i s, spec i = some s → match fns i, ils₁ i with
      | some f, some il => (∃ tab policy fuel, accept spec f il s tab policy fuel = true) ∨ Agrees W spec f il s
      | none, none => True
      | _, _ => False)
    (third : Follow false ils₁ ils₂) {β : List Link} {a b c : St W} {z : Names} (g : Js.Good spec β a b) (gz : Good S [] z b c)
    {i j : Nat} (hi : z.fn i j) {this this' : Value} {args args' : List Value} (st : z.ren.same this this') (sa : z.ren.all args args')
    {n : Nat} {r : Res Value} {a' : St W} (h : P.defined fns n i this args a = some (r, a')) :
    ∃ σ r' c' N, (∀ n, N ≤ n → P.callOf (compiledCode ils₂) n j this' args' c = some (r', c')) ∧ z.Le σ ∧ likeRes σ r r' := by
  obtain ⟨m, b', e, _⟩ := (program_same P each g i this args r a'.world.rest).1 ⟨n, a', h, rfl⟩
  rw [← exec_called] at e
  obtain ⟨σ, r', c', N, p, le, q, _⟩ := calls false third gz hi st sa e
  exact ⟨σ, r', c', N, fun n hn => by rw [← exec_called]; exact p n hn, le, q⟩

end Js.Moves

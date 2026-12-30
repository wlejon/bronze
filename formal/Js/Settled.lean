/-
What is asked of a platform for the steps that Moves.lean compares to come to
the same at either place (`Settled`): that something new which nothing has yet
is as if it were made when it is first given to anything, and that a method of
a built-in object, and the `prototype` of a class, are the same whenever they
are looked up, and are looked up without anything else happening.

And what holds between two programs of which the second has made things that
the first has not yet (`Good`).
-/
import Js.Changes
import Js.Moves
namespace Js.Moves
open Js.Erase (CellLike RecLike written_at written_apart push_got push_new got)

variable {W : Type}

/-- Something that is made at once -/
inductive Thing where
  | function (i c : Nat)                       -- the function that is made `i`th, of which the code is `c`
  | plain (x : String) (args : List Value)

/-- What makes it: the thing, and what the platform has then -/
def Thing.make (P : Platform W) : Thing → W → Value × W
  | .function i c, w => (.obj (P.function i c w).1 true, (P.function i c w).2)
  | .plain x args, w => P.plain x args w

def Thing.isNew : Thing → Bool
  | .function .. => true
  | .plain x _ => makesNew x

/-- The two are made the same way. -/
def Thing.Like (π : Names) : Thing → Thing → Prop
  | .function _ c, .function _ c' => c = c'
  | .plain x args, .plain x' args' => x = x' ∧ π.ren.all args args'
  | _, _ => False

/-- `j` and `j'` are the numbers of the two, if they are functions. -/
def Thing.Numbers : Thing → Thing → Nat → Nat → Prop
  | .function i _, .function i' _, j, j' => j = i ∧ j' = i'
  | _, _, _, _ => False

/-- The method `m` of `v` is `f`, now and for good, and is looked up at once. -/
def Fixed (P : Platform W) (w : W) (v : Value) (m : Str) (f : Value) : Prop :=
  ∀ w', P.Later w w' → P.move (P.ask (.perform (.get m) [v])) w' = .done (.ok f) w'

theorem Fixed.later {P : Platform W} {w w' : W} {v : Value} {m : Str} {f : Value} (h : Fixed P w v m f) (l : P.Later w w') : Fixed P w' v m f :=
  fun u k => h u (l.trans k)

structure Settled (P : Platform W) where
  /-- When two of what the platform has are the same but for which object is which, and for the things of the list, which only the second has and
  nothing refers to. Whatever the list, the platform does alike what is alike. -/
  late : List (Thing × Value) → Uniform P fun _ => False
  /-- Only the second makes something new. -/
  early : ∀ {L₁ L₂ π w w'} (t : Thing), t.isNew = true → (late (L₁ ++ L₂)).Alike π w w' →
    (late (L₁ ++ (t, (t.make P w').1) :: L₂)).Alike π w (t.make P w').2
  /-- The first makes what the second has made. -/
  made : ∀ {L π w w'} {t t' : Thing} {v'}, t.isNew = true → t.Like π t' → (late ((t', v') :: L)).Alike π w w' → (∀ i c, t = .function i c → ∀ j, ¬π.fn i j) →
    ∃ π', π.Le π' ∧ (∀ j j', π'.fn j j' ↔ π.fn j j' ∨ t.Numbers t' j j') ∧ (∀ a b, π'.ren.rec_ a b ↔ π.ren.rec_ a b) ∧
      π'.ren.same (t.make P w).1 v' ∧ (late L).Alike π' (t.make P w).2 w'
  /-- The first never makes it, and nobody can tell. -/
  drop : ∀ {L e π w w'}, (late (e :: L)).Alike π w w' → (late L).Alike π w w'
  /-- The built-in objects are there, and their methods are as they were made. -/
  builtIn : ∀ x ∈ builtIns, ∀ w, ∃ v, P.move (P.ask (.perform (.global x) [])) w = .done (.ok v) w ∧ ∀ m, ∃ f, Fixed P w v m f
  /-- So is the `prototype` of a class. -/
  class_ : ∀ x ∈ classes, ∀ o args w, ∃ p, P.plain prototypeOfClass [(P.plain x (.obj o true :: args) w).1] (P.plain x (.obj o true :: args) w).2 =
    (p, (P.plain x (.obj o true :: args) w).2) ∧ Fixed P (P.plain x (.obj o true :: args) w).2 (P.plain x (.obj o true :: args) w).1 prototypeKey p

variable {P : Platform W} (S : Settled P)

/-- What holds between the two programs, of which the second has made the things of `L` -/
structure Good (L : List (Thing × Value)) (x : Names) (a b : St W) : Prop where
  rest : (S.late L).Alike x a.world.rest b.world.rest
  recs : ∀ i j, x.ren.rec_ i j → ∃ r r', a.records[i]? = some r ∧ b.records[j]? = some r' ∧ RecLike x.ren r r'
  fns : ∀ i j, x.fn i j → ∃ c sc sc', a.world.made[i]? = some ⟨c, sc⟩ ∧ b.world.made[j]? = some ⟨c, sc'⟩ ∧ x.ren.all sc sc'

/-- The two went on. -/
structure Step (P : Platform W) (x : Names) (b : St W) (y : Names) (b' : St W) : Prop where
  names : x.Le y
  made : ∀ (i : Nat) (m : Made), b.world.made[i]? = some m → b'.world.made[i]? = some m
  later : P.Later b.world.rest b'.world.rest

theorem Step.refl {x : Names} {b : St W} : Step P x b x b := ⟨.refl _, fun _ _ => id, .refl⟩
theorem Step.trans {x y z : Names} {b c d : St W} (s : Step P x b y c) (t : Step P y c z d) : Step P x b z d :=
  ⟨s.1.trans t.1, fun i m h => t.2 i m (s.2 i m h), s.3.trans t.3⟩

theorem Good.now {S : Settled P} {L : List (Thing × Value)} {x : Names} {a b : St W} {π : Names} {w w' : W} (g : Good S L x a b) (le : x.Le π) (keeps : x.Keeps π)
    (al : (S.late L).Alike π w w') : Good S L π (a.now w) (b.now w') := by
  refine ⟨al, fun i j h => ?_, fun i j h => ?_⟩
  · obtain ⟨r, r', e, e', k⟩ := g.recs i j ((keeps.2 i j).1 h)
    exact ⟨r, r', e, e', k.grows le.1⟩
  · obtain ⟨c, sc, sc', e, e', s⟩ := g.fns i j ((keeps.1 i j).1 h)
    exact ⟨c, sc, sc', e, e', le.1.all s⟩

/-- The two, for all that is proved of the platform's own steps (Alike.lean) -/
def between (L : List (Thing × Value)) : Between (S.late L) Names where
  names := id
  good := Good S L
  step x _ b y _ b' := Step P x b y b'
  refl _ := .refl
  trans := .trans
  grows := Step.names
  rest := Good.rest
  now g le keeps al _ later := ⟨_, rfl, g.now le keeps al, le, fun _ _ => id, later⟩

variable {S} {L : List (Thing × Value)} {x : Names} {a b : St W}

/-- The things of the list are forgotten. -/
theorem Good.drops : ∀ {es : List (Thing × Value)}, Good S (es ++ L) x a b → Good S L x a b
  | [], g => g
  | _ :: _, g => Good.drops ⟨S.drop g.rest, g.recs, g.fns⟩

/-- Both make a record. -/
theorem Good.alloc (g : Good S L x a b) {p p' : Value} {cells cells' : List (Key × Cell Value)}
    (hp : x.ren.same p p') (hc : ∀ k, CellLike x.ren (cellOf cells k) (cellOf cells' k)) :
    ∃ y, Step P x b y { b with records := b.records.push ⟨p', cells'⟩ } ∧ y.ren.rec_ a.records.size b.records.size ∧
      Good S L y { a with records := a.records.push ⟨p, cells⟩ } { b with records := b.records.push ⟨p', cells'⟩ } := by
  have n₁ : ∀ j, ¬x.ren.rec_ a.records.size j := fun j h => by obtain ⟨_, _, e, _⟩ := g.recs _ _ h; exact Nat.lt_irrefl _ (got e)
  have n₂ : ∀ i, ¬x.ren.rec_ i b.records.size := fun i h => by obtain ⟨_, _, _, e, _⟩ := g.recs _ _ h; exact Nat.lt_irrefl _ (got e)
  let π := Erase.Names.record x a.records.size b.records.size n₁ n₂
  have ln : x.Le π := Erase.Names.record_le
  refine ⟨π, ⟨ln, fun _ _ => id, .refl⟩, .inr ⟨rfl, rfl⟩, (S.late L).records ln (fun _ _ => .rfl) (fun _ _ => .rfl) g.rest, ?_, ?_⟩
  · intro i j h
    rcases h with h | ⟨rfl, rfl⟩
    · obtain ⟨r, r', e, e', k⟩ := g.recs i j h
      exact ⟨r, r', push_got e, push_got e', k.grows ln.1⟩
    · exact ⟨_, _, push_new _ _, push_new _ _, ln.1.same hp, fun k => (hc k).grows ln.1⟩
  · intro i j h
    obtain ⟨c, sc, sc', e, e', s⟩ := g.fns i j h
    exact ⟨c, sc, sc', e, e', ln.1.all s⟩

/-- Both write a binding, of records that are each other's. -/
theorem Good.write (g : Good S L x a b) {i j : Nat} (h : x.ren.rec_ i j) (k : Key) {o o' : Option Value}
    (v : match o, o' with | some v, some v' => x.ren.same v v' | none, none => True | _, _ => False) :
    Good S L x { a with records := written a.records i k o } { b with records := written b.records j k o' } := by
  refine ⟨g.rest, fun i' j' h' => ?_, g.fns⟩
  obtain ⟨r, r', e, e', l⟩ := g.recs i' j' h'
  by_cases c : i = i'
  · subst c
    have := (x.ren.one_rec h h').1 rfl
    subst this
    exact ⟨_, _, written_at e k o, written_at e' k o', Erase.like_write l k v⟩
  · have c' : j ≠ j' := fun e => c ((x.ren.one_rec h h').2 e)
    exact ⟨r, r', by rw [← e]; exact written_apart c k o, by rw [← e']; exact written_apart c' k o', l⟩

theorem Good.next₁ (g : Good S L x a b) (j : Nat) : ¬x.fn a.world.made.size j := fun h => by
  obtain ⟨_, _, _, e, _⟩ := g.fns _ _ h
  exact Nat.lt_irrefl _ (got e)

theorem Good.next₂ (g : Good S L x a b) (i : Nat) : ¬x.fn i b.world.made.size := fun h => by
  obtain ⟨_, _, _, _, e, _⟩ := g.fns _ _ h
  exact Nat.lt_irrefl _ (got e)

/-- Both make a function, in scopes that are each other's. -/
theorem Good.function (g : Good S L x a b) (c : Nat) {sc sc' : List Value} (s : x.ren.all sc sc') :
    ∃ y o o' a' b', P.makes c sc a = some (.ok (.obj o true), a') ∧ P.makes c sc' b = some (.ok (.obj o' true), b') ∧ y.ren.obj o o' ∧ Good S L y a' b' ∧
      Step P x b y b' := by
  obtain ⟨π, le, fn, rec_, ob, al⟩ := (S.late L).function c g.rest g.next₁ g.next₂
  refine ⟨π, _, _, _, _, rfl, rfl, ob, ⟨al, fun i j h => ?_, fun i j h => ?_⟩, le, fun _ _ => push_got, .function _ _ .refl⟩
  · obtain ⟨r, r', e, e', k⟩ := g.recs i j ((rec_ i j).1 h)
    exact ⟨r, r', e, e', k.grows le.1⟩
  · rcases (fn i j).1 h with h | ⟨rfl, rfl⟩
    · obtain ⟨d, q, q', e, e', s⟩ := g.fns i j h
      exact ⟨d, q, q', push_got e, push_got e', le.1.all s⟩
    · exact ⟨c, sc, sc', push_new _ _, push_new _ _, le.1.all s⟩

/-- What the machine does to make `t` in the scope `args`, for whoever makes it next -/
def makes (P : Platform W) (o : Op) (args : List Value) : M (St W) Value := match o with
  | .host (.closure c) => P.makes c args
  | .host (.plain x) => P.does x args
  | _ => fun _ => none

/-- `t` is what `o` makes of `args`: it was made in what `b` came from. -/
def Is (b : St W) : Thing → Op → List Value → Prop
  | .function i c, .host (.closure c'), args => c = c' ∧ b.world.made[i]? = some ⟨c, args⟩
  | .plain x args, .host (.plain x'), args' => x = x' ∧ args = args' ∧ makesNew x = true
  | _, _, _ => False

theorem Is.later {y : Names} {b' : St W} (s : Step P x b y b') : ∀ {t : Thing} {o : Op} {args : List Value}, Is b t o args → Is b' t o args
  | .function _ _, .host (.closure _), _, h => ⟨h.1, s.made _ _ h.2⟩
  | .plain _ _, .host (.plain _), _, h => h

/-- Only the second makes it. -/
theorem Good.early {L₁ : List (Thing × Value)} (g : Good S (L₁ ++ L) x a b) {o : Op} (n : Moves.isNew o = true) (args : List Value) :
    ∃ t v b', makes P o args b = some (.ok v, b') ∧ Is b' t o args ∧ Good S (L₁ ++ (t, v) :: L) x a b' ∧ Step P x b x b' := by
  match o, n with
  | .host (.closure c), _ =>
    refine ⟨.function b.world.made.size c, _, _, rfl, ⟨rfl, push_new _ _⟩, ⟨S.early (.function b.world.made.size c) rfl g.rest, g.recs, fun i j h => ?_⟩,
      .refl _, fun _ _ => push_got, .function _ _ .refl⟩
    obtain ⟨d, q, q', e, e', s⟩ := g.fns i j h
    exact ⟨d, q, q', e, push_got e', s⟩
  | .host (.plain y), n =>
    exact ⟨.plain y args, _, _, rfl, ⟨rfl, rfl, n⟩, ⟨S.early (.plain y args) n g.rest, g.recs, g.fns⟩, .refl _, fun _ _ => id, .plain _ _ .refl⟩

/-- The first makes what the second has. -/
theorem Good.late {t : Thing} {v' : Value} (g : Good S ((t, v') :: L) x a b) {o : Op} {args args' : List Value} (is : Is b t o args') (s : x.ren.all args args') :
    ∃ y v a', makes P o args a = some (.ok v, a') ∧ y.ren.same v v' ∧ Good S L y a' b ∧ Step P x b y b ∧ (∀ c, o = .host (.closure c) → ∃ q, v = .obj q true) := by
  have recs : ∀ {y : Names}, x.Le y → (∀ i j, y.ren.rec_ i j ↔ x.ren.rec_ i j) → ∀ i j, y.ren.rec_ i j →
      ∃ r r', a.records[i]? = some r ∧ b.records[j]? = some r' ∧ RecLike y.ren r r' := fun le rec_ i j h => by
    obtain ⟨r, r', e, e', k⟩ := g.recs i j ((rec_ i j).1 h)
    exact ⟨r, r', e, e', k.grows le.1⟩
  match t, o, is with
  | .function i' c, .host (.closure _), ⟨rfl, m⟩ =>
    obtain ⟨π, le, fn, rec_, sv, al⟩ := S.made (t := .function a.world.made.size c) (t' := .function i' c) rfl rfl g.rest (fun i d e => by cases e; exact g.next₁)
    refine ⟨π, _, _, rfl, sv, ⟨al, recs le rec_, fun i j h => ?_⟩, ⟨le, fun _ _ => id, .refl⟩, fun _ _ => ⟨_, rfl⟩⟩
    rcases (fn i j).1 h with h | ⟨rfl, rfl⟩
    · obtain ⟨d, q, q', e, e', s⟩ := g.fns i j h
      exact ⟨d, q, q', push_got e, e', le.1.all s⟩
    · exact ⟨c, args, args', push_new _ _, m, le.1.all s⟩
  | .plain y as, .host (.plain _), ⟨e₁, e₂, n⟩ =>
    subst e₁ e₂
    obtain ⟨π, le, fn, rec_, sv, al⟩ := S.made (t := .plain y args) (t' := .plain y as) n ⟨rfl, s⟩ g.rest (fun i d e => by cases e)
    refine ⟨π, _, _, rfl, sv, ⟨al, recs le rec_, fun i j h => ?_⟩, ⟨le, fun _ _ => id, .refl⟩, fun _ e => by cases e⟩
    obtain ⟨d, q, q', e, e', s⟩ := g.fns i j (((fn i j).1 h).resolve_right id)
    exact ⟨d, q, q', e, e', le.1.all s⟩

/-- The first looks up what is always the same, and the second need not: it knows what it would find. -/
theorem Good.fixed (g : Good S L x a b) {v v' f f' : Value} {m : Str} (s : x.ren.same v v') (h : Fixed P a.world.rest v m f) (h' : Fixed P b.world.rest v' m f') :
    ∃ y, y.ren.same f f' ∧ Good S L y a b ∧ Step P x b y b := by
  obtain ⟨π, le, keeps, al⟩ := (S.late L).move g.rest ((S.late L).ask (a := .perform (.get m) [v]) (a' := .perform (.get m) [v']) ⟨rfl, s, trivial⟩)
  rw [h _ .refl, h' _ .refl] at al
  exact ⟨π, al.1, g.now le keeps al.2, le, fun _ _ => id, .refl⟩

/-- Both get a built-in object. -/
theorem Good.builtIn (g : Good S L x a b) {n : String} (h : n ∈ builtIns) (m : Str) : ∃ y v v' f f',
    P.move (P.ask (.perform (.global n) [])) a.world.rest = .done (.ok v) a.world.rest ∧ P.move (P.ask (.perform (.global n) [])) b.world.rest = .done (.ok v') b.world.rest ∧
      Fixed P a.world.rest v m f ∧ Fixed P b.world.rest v' m f' ∧ y.ren.same v v' ∧ y.ren.same f f' ∧ Good S L y a b ∧ Step P x b y b := by
  obtain ⟨v, e, k⟩ := S.builtIn n h a.world.rest
  obtain ⟨v', e', k'⟩ := S.builtIn n h b.world.rest
  obtain ⟨f, k⟩ := k m
  obtain ⟨f', k'⟩ := k' m
  obtain ⟨π, le, keeps, al⟩ := (S.late L).move g.rest ((S.late L).ask (a := .perform (.global n) []) (a' := .perform (.global n) []) ⟨rfl, trivial⟩)
  rw [e, e'] at al
  have s : Step P x b π b := ⟨le, fun _ _ => id, .refl⟩
  obtain ⟨y, l, g', t⟩ := (g.now le keeps al.2 : Good S L π a b).fixed al.1 k k'
  exact ⟨y, v, v', f, f', e, e', k, k', t.names.1.same al.1, l, g', s.trans t⟩

/-- Both make a class of a function, and the first looks up its `prototype`. -/
theorem Good.class_ (g : Good S L x a b) {n : String} (h : n ∈ classes) {o o' : Nat} {args args' : List Value} (s : x.ren.all (.obj o true :: args) (.obj o' true :: args')) :
    ∃ y v v' p p' a' b', P.does n (.obj o true :: args) a = some (.ok v, a') ∧ P.does n (.obj o' true :: args') b = some (.ok v', b') ∧
      P.does prototypeOfClass [v] a' = some (.ok p, a') ∧ Fixed P b'.world.rest v' prototypeKey p' ∧ y.ren.same v v' ∧ y.ren.same p p' ∧ Good S L y a' b' ∧
      Step P x b y b' := by
  obtain ⟨p, e, k⟩ := S.class_ n h o args a.world.rest
  obtain ⟨p', _, k'⟩ := S.class_ n h o' args' b.world.rest
  obtain ⟨π, le, keeps, sv, al⟩ := (S.late L).plain n g.rest s
  have s : Step P x b π (b.now (P.plain n (.obj o' true :: args') b.world.rest).2) := ⟨le, fun _ _ => id, .plain _ _ .refl⟩
  obtain ⟨y, l, g', t⟩ := (g.now le keeps al).fixed sv k k'
  refine ⟨y, _, _, p, p', _, _, rfl, rfl, ?_, k', t.names.1.same sv, l, g', s.trans t⟩
  show some _ = _
  simp only [State.now, e]

end Js.Moves

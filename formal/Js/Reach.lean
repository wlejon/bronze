/-
What a function that is made reaches: the bindings it captures are shared from
then on (`published_ok`). And of a binding around the function of which it was
not known whether it has a value, that it does, or does not (`revealed_ok`).
-/
import Js.Held
namespace Js

variable {W : Type} {spec : Nat → Option Around} {β₀ : List Link} {z₁ z₂ : Array Rec}

/-! ## Sharing one more -/

/-- What holds while the bindings a new function reaches are shared, one after the other -/
structure Sharing (spec : Nat → Option Around) (β₀ : List Link) (z₁ z₂ : Array Rec) (ρ : Valuation) (c : Conf) (w₁ w₂ : St W) (β : List Link)
    (sh : List Entry) : Prop where
  good : Good spec β w₁ w₂
  frame : Frame' β₀ z₁ z₂ β w₁.records w₂.records
  old₁ : ∀ l, Mine ρ c.a.store l → l.1 < z₁.size → ∃ k ∈ β₀, k.left = l
  old₂ : ∀ l, Mine ρ c.b.store l → l.1 < z₂.size → ∃ k ∈ β₀, k.right = some l
  shared₁ : ∀ k ∈ β, Mine ρ c.a.store k.left → ∃ e ∈ sh, e.Is ρ k
  shared₂ : ∀ k ∈ β, ∀ q, k.right = some q → Mine ρ c.b.store q → ∃ e ∈ sh, e.Is ρ k
  listed : ∀ e ∈ sh, c.agrees e = true ∧ e.Low c.K.size ∧ ∃ k ∈ β, e.Is ρ k ∧ (e.outer = false → z₁.size ≤ k.left.1) ∧ (e.outer = true → k ∈ β₀)
  unsure : ∀ e ∈ c.unsure, ∃ k ∈ β₀, e.Is ρ k ∧ ¬Mine ρ c.a.store k.left ∧ ∀ q, k.right = some q → ¬Mine ρ c.b.store q

/-- No shared binding is this one of the compiled code's. -/
def Conf.free (c : Conf) (sh : List Entry) : Option (Nat × Key) → Bool
  | none => true
  | some q => q.1 < c.K.size && sh.all fun p => p.right ≠ some q

/-- The shared bindings with this one, unless it is among them already -/
def Conf.adds (c : Conf) (sh : List Entry) (e : Entry) : Option (List Entry) :=
  match (sh ++ c.unsure).find? fun q => q.left == e.left with
  | some q => if q.right = e.right && q.flags = e.flags then some sh else none
  | none =>
    if c.agrees e && !e.outer && e.left.1 < c.K.size && c.free sh e.right then some (e :: sh) else none

theorem adds_ok {ρ : Valuation} {c : Conf} {w₁ w₂ : St W} {β : List Link} {sh sh' : List Entry} (h : Sharing spec β₀ z₁ z₂ ρ c w₁ w₂ β sh)
    (a : StoreOk ρ c.a.store w₁.records) (b : StoreOk ρ c.b.store w₂.records) {e : Entry} {x : Nat} (ex : ρ e.left.1 = .record x)
    (ey : ∀ q, e.right = some q → ∃ y, ρ q.1 = .record y) (s : c.adds sh e = some sh') :
    ∃ β', Sharing spec β₀ z₁ z₂ ρ c w₁ w₂ β' sh' ∧ (∀ k ∈ β, k ∈ β') ∧ ∃ k ∈ β', e.Is ρ k := by
  unfold Conf.adds at s
  split at s
  · next q fq =>
    split at s
    · next same =>
      cases s
      simp only [Bool.and_eq_true, decide_eq_true_eq] at same
      have el := List.find?_some fq
      simp only [beq_iff_eq] at el
      refine ⟨β, h, fun _ m => m, ?_⟩
      have is_ : ∀ k, q.Is ρ k → e.Is ρ k := by
        intro k i
        obtain ⟨i₁, i₂, i₃, i₄⟩ := i
        exact ⟨by rw [← el]; exact i₁, by rw [← el]; exact i₂, by rw [← same.2]; exact i₃, by rw [← same.1]; exact i₄⟩
      rcases List.mem_append.1 (List.mem_of_find?_eq_some fq) with m | m
      · obtain ⟨_, _, k, mk, i, _⟩ := h.listed q m; exact ⟨k, mk, is_ k i⟩
      · obtain ⟨k, mk, i, _⟩ := h.unsure q m; exact ⟨k, h.frame.sub k mk, is_ k i⟩
    · cases s
  · next none_ =>
    split at s
    · next ok =>
      cases s
      simp only [Bool.and_eq_true, Bool.not_eq_true', decide_eq_true_eq] at ok
      obtain ⟨⟨⟨ag, inner⟩, low⟩, free⟩ := ok
      have fresh : ∀ q ∈ sh, q.left ≠ e.left := by
        intro q m el
        have := List.find?_eq_none.1 none_ q (List.mem_append.2 (.inl m))
        simp only [beq_iff_eq] at this; exact this el
      obtain ⟨p, ep⟩ := agrees_known ag
      have mine := valueOf_mine ep ex
      -- no binding shared so far is this one
      have new₁ : ∀ k ∈ β, k.left ≠ (x, e.left.2) := by
        intro k mk el
        obtain ⟨q, mq, i⟩ := h.shared₁ k mk (by rw [el]; exact mine)
        obtain ⟨u, eu⟩ := agrees_known (h.listed q mq).1
        obtain ⟨r, mr, ir, kr⟩ := valueOf_rec ep
        have := known_apart a mr (k := e.left.2) (by rw [kr]; rfl) eu (by rw [i.2.1, el]) (by rw [ir, ex, i.1, el])
        exact fresh q mq (Prod.ext (this.symm.trans ir) (by rw [i.2.1, el]))
      have late₁ : z₁.size ≤ x := by
        rcases Nat.lt_or_ge x z₁.size with l | l
        · obtain ⟨k, mk, el⟩ := h.old₁ _ mine l
          exact absurd el (new₁ k (h.frame.sub k mk))
        · exact l
      -- the link
      have there : ∃ k : Link, e.Is ρ k ∧ k.left = (x, e.left.2) ∧ (∀ q, k.right = some q → z₂.size ≤ q.1 ∧ ∀ k' ∈ β, k'.right ≠ some q) := by
        cases er : e.right with
        | none =>
          refine ⟨⟨(x, e.left.2), none, e.flags⟩, ⟨ex, rfl, rfl, by rw [er]; trivial⟩, rfl, fun q h => by cases h⟩
        | some q =>
          obtain ⟨y, ey⟩ := ey q er
          rw [er] at free
          simp only [Conf.free, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true, ne_eq] at free
          obtain ⟨v, ev⟩ := agrees_right ag er
          have mine₂ := valueOf_mine ev ey
          have new₂ : ∀ k ∈ β, k.right ≠ some (y, q.2) := by
            intro k mk el
            obtain ⟨p, mp, i⟩ := h.shared₂ k mk _ el mine₂
            obtain ⟨p', ep', hp, kp⟩ := i.right el
            obtain ⟨u, eu⟩ := agrees_right (h.listed p mp).1 ep'
            obtain ⟨r, mr, ir, kr⟩ := valueOf_rec ev
            have := known_apart b mr (k := q.2) (by rw [kr]; rfl) eu kp (by rw [ir, ey, hp])
            exact free.2 p mp (ep'.trans (congrArg some (Prod.ext (this.symm.trans ir) kp)))
          refine ⟨⟨(x, e.left.2), some (y, q.2), e.flags⟩, ⟨ex, rfl, rfl, by rw [er]; exact ⟨ey, rfl⟩⟩, rfl, fun q' h' => ?_⟩
          cases h'
          refine ⟨?_, new₂⟩
          rcases Nat.lt_or_ge y z₂.size with l | l
          · obtain ⟨k, mk, el⟩ := h.old₂ _ mine₂ l
            exact absurd el (new₂ k (h.frame.sub k mk))
          · exact l
      obtain ⟨k, ik, lk, rk⟩ := there
      have sub : ∀ l ∈ β, l ∈ k :: β := fun l m => List.mem_cons_of_mem _ m
      refine ⟨k :: β, ⟨⟨h.good.rest, h.good.size, fun i u v eu ev => ?_, ?_, ?_⟩, ⟨fun l m => sub l (h.frame.sub l m), ?_, h.frame.grown₁, h.frame.grown₂,
        h.frame.alone₁, h.frame.alone₂, h.frame.kept⟩, h.old₁, h.old₂, ?_, ?_, ?_, h.unsure⟩, sub, k, List.mem_cons_self .., ik⟩
      · obtain ⟨ec, t, et, cap⟩ := h.good.made i u v eu ev
        exact ⟨ec, t, et, cap.grown sub (.refl _) (.refl _)⟩
      · intro l ml l' ml' same
        have m₁ := List.mem_cons.1 ml
        have m₂ := List.mem_cons.1 ml'
        clear ml ml'
        rcases m₁ with rfl | ml <;> rcases m₂ with rfl | ml'
        · rfl
        · rcases same with same | ⟨q, h₁, h₂⟩
          · exact absurd (same.symm.trans lk) (new₁ l' ml')
          · exact absurd h₂ ((rk q h₁).2 l' ml')
        · rcases same with same | ⟨q, h₁, h₂⟩
          · exact absurd (same.trans lk) (new₁ l ml)
          · exact absurd h₁ ((rk q h₂).2 l ml)
        · exact h.good.apart l ml l' ml' same
      · intro l ml
        rcases List.mem_cons.1 ml with rfl | ml
        · exact (agrees_ok ag a b ik).1
        · exact h.good.holds l ml
      · intro l ml
        rcases List.mem_cons.1 ml with rfl | ml
        · exact .inr ⟨by rw [lk]; exact late₁, fun q h => (rk q h).1⟩
        · exact h.frame.new l ml
      · intro l ml m
        rcases List.mem_cons.1 ml with rfl | ml
        · exact ⟨e, List.mem_cons_self .., ik⟩
        · obtain ⟨q, mq, i⟩ := h.shared₁ l ml m; exact ⟨q, List.mem_cons_of_mem _ mq, i⟩
      · intro l ml q er m
        rcases List.mem_cons.1 ml with rfl | ml
        · exact ⟨e, List.mem_cons_self .., ik⟩
        · obtain ⟨q, mq, i⟩ := h.shared₂ l ml q er m; exact ⟨q, List.mem_cons_of_mem _ mq, i⟩
      · intro q mq
        rcases List.mem_cons.1 mq with rfl | mq
        · refine ⟨ag, ⟨low, fun p ep => ?_⟩, k, List.mem_cons_self .., ik, fun _ => by rw [lk]; exact late₁, fun o => by rw [inner] at o; cases o⟩
          rw [ep] at free
          simp only [Conf.free, Bool.and_eq_true, decide_eq_true_eq] at free
          exact free.1
        · obtain ⟨x, y, k', mk', z⟩ := h.listed q mq
          exact ⟨x, y, k', sub k' mk', z⟩
    · cases s

/-! ## A function that is made -/

def climb (store : List SRec) : Nat → T → Option Nat
  | 0, t => (look store t).map (·.id)
  | n + 1, t => match look store t with
    | some r => match r.parent with
      | some p => climb store n p
      | none => none
    | none => none

theorem climb_ok {store : List SRec} {ρ : Valuation} {recs : Array Rec} (ok : StoreOk ρ store recs) : ∀ {n : Nat} {t : T} {i : Nat},
    climb store n t = some i → ∃ b, Up recs n (t.eval ρ) b ∧ ρ i = .record b := by
  intro n
  induction n with
  | zero =>
    intro t i e
    simp only [climb] at e
    obtain ⟨r, q, rfl⟩ := Option.map_eq_some_iff.1 e
    obtain ⟨a, x, _, ea, o⟩ := look_rec ok q
    exact ⟨a, by rw [ea]; exact .here o.is, o.id⟩
  | succ n ih =>
    intro t i e
    simp only [climb] at e
    split at e
    · next r q =>
      split at e
      · next p ep =>
        obtain ⟨a, x, _, ea, o⟩ := look_rec ok q
        obtain ⟨xp, below⟩ := o.parent p ep
        obtain ⟨b, u, eb⟩ := ih e
        exact ⟨b, by rw [ea]; exact .out o.is (by rw [xp]; exact below) (by rw [xp]; exact u), eb⟩
      · cases e
    · cases e

/-- The binding a name of a new function's is, where `v` is the source's scope and `e` and `m` the compiled code's -/
def Conf.reach (c : Conf) (v e m : T) (o : Outer) : Option Entry :=
  match walk c.a.store (.name o.name) (c.a.store.length + 1) v with
  | some (some i) => match o.place with
    | none => some ⟨(i, .name o.name), none, o.flags, false, none⟩
    | some p => (climb c.b.store p.up (if p.ofModule then m else e)).map fun j => ⟨(i, .name o.name), some (j, .slot p.slot), o.flags, false, none⟩
  | _ => none

/-- All the bindings shared once a function that reaches what `s` says is made -/
def Conf.shares (c : Conf) (v e m : T) : List Outer → List Entry → Option (List Entry)
  | [], sh => some sh
  | o :: rest, sh => match c.reach v e m o with
    | some en => match c.adds sh en with
      | some sh => c.shares v e m rest sh
      | none => none
    | none => none

theorem shares_ok {ρ : Valuation} {c : Conf} {w₁ w₂ : St W} (a : StoreOk ρ c.a.store w₁.records) (b : StoreOk ρ c.b.store w₂.records) {v e m : T} :
    ∀ {os : List Outer} {β : List Link} {sh sh' : List Entry}, Sharing spec β₀ z₁ z₂ ρ c w₁ w₂ β sh → c.shares v e m os sh = some sh' →
      ∃ β', Sharing spec β₀ z₁ z₂ ρ c w₁ w₂ β' sh' ∧ (∀ k ∈ β, k ∈ β') ∧ ∀ o ∈ os,
        ∃ x, Finds w₁.records (.name o.name) (v.eval ρ) (some x) ∧ ∃ l ∈ β', l.left = (x, .name o.name) ∧ l.flags = o.flags ∧
          match o.place with
          | none => l.right = none
          | some p => ∃ y, Up w₂.records p.up (if p.ofModule then m.eval ρ else e.eval ρ) y ∧ l.right = some (y, .slot p.slot) := by
  intro os
  induction os with
  | nil => intro β sh sh' h s; cases s; exact ⟨β, h, fun _ m => m, fun _ m => nomatch m⟩
  | cons o rest ih =>
    intro β sh sh' h s
    simp only [Conf.shares] at s
    split at s
    · next en er =>
      split at s
      · next sh₁ ad =>
        unfold Conf.reach at er
        split at er
        · next i wi =>
          obtain ⟨u, fu, lu⟩ := walk_ok a wi
          cases u with
          | none => exact lu.elim
          | some x =>
            have lx : ρ i = .record x := lu
            split at er
            · next np =>
              cases er
              obtain ⟨β₁, h₁, sub, k, mk, ik⟩ := adds_ok h a b (x := x) lx (fun q e => by cases e) ad
              obtain ⟨β₂, h₂, sub₂, all⟩ := ih h₁ s
              refine ⟨β₂, h₂, fun k m => sub₂ k (sub k m), fun o' mo => ?_⟩
              rcases List.mem_cons.1 mo with rfl | mo
              · refine ⟨x, fu, k, sub₂ k mk, Prod.ext ?_ ik.2.1.symm, ik.2.2.1.symm, ?_⟩
                · have := ik.1; simp only [lx] at this; injection this with this; exact this.symm
                · rw [np]
                  have r := ik.2.2.2
                  cases z : k.right with
                  | none => rfl
                  | some q => rw [z] at r; exact r.elim
              · exact all o' mo
            · next p ep =>
              obtain ⟨j, cj, rfl⟩ := Option.map_eq_some_iff.1 er
              obtain ⟨y, uy, ly⟩ := climb_ok b cj
              obtain ⟨β₁, h₁, sub, k, mk, ik⟩ := adds_ok h a b (x := x) lx (fun q e => by cases e; exact ⟨y, ly⟩) ad
              obtain ⟨β₂, h₂, sub₂, all⟩ := ih h₁ s
              refine ⟨β₂, h₂, fun k m => sub₂ k (sub k m), fun o' mo => ?_⟩
              rcases List.mem_cons.1 mo with rfl | mo
              · refine ⟨x, fu, k, sub₂ k mk, Prod.ext ?_ ik.2.1.symm, ik.2.2.1.symm, ?_⟩
                · have := ik.1; simp only [lx] at this; injection this with this; exact this.symm
                · rw [ep]
                  obtain ⟨q, eq, hq, kq⟩ := ik.right' rfl
                  simp only [ly] at hq
                  injection hq with hq
                  refine ⟨y, ?_, eq.trans (congrArg some (Prod.ext hq.symm kq.symm))⟩
                  split <;> (next t => simp only [t, Bool.false_eq_true, ite_true, ite_false] at uy; exact uy)
              · exact all o' mo
        · cases er
      · cases s
    · cases s

/-- Whether the scopes a new function has are what is said of it, besides the bindings it reaches -/
def Conf.fitsAround (c : Conf) (s : Around) (v e m : T) : Bool :=
  (if s.inside then (look c.a.store v).isSome else v = .val .undef) &&
  (s.absent.all fun x => walk c.a.store (.name x) (c.a.store.length + 1) v = some none) &&
  (match s.depth with
    | some d => (climb c.b.store d e).isSome
    | none => true) &&
  (match s.ofModule with
    | some d => (climb c.b.store d m).isSome
    | none => true)

/-- All the bindings shared once the functions that were made are out in the world -/
def Conf.publishes (c : Conf) (spec : Nat → Option Around) : List Pending → List Entry → Option (List Entry)
  | [], sh => some sh
  | p :: rest, sh => match spec p.code with
    | some s => if c.fitsAround s p.v p.e p.m then match c.shares p.v p.e p.m s.outers sh with
        | some sh => c.publishes spec rest sh
        | none => none
      else none
    | none => none

/-- The shared bindings with each of these. Both sides have to know them: no function has to reach them yet. -/
def Conf.addsAll (c : Conf) : List Entry → List Entry → Option (List Entry)
  | [], sh => some sh
  | e :: rest, sh => if c.agrees e then (c.adds sh e).bind (c.addsAll rest) else none

theorem addsAll_ok {ρ : Valuation} {c : Conf} {w₁ w₂ : St W} (a : StoreOk ρ c.a.store w₁.records) (b : StoreOk ρ c.b.store w₂.records) :
    ∀ {more : List Entry} {β : List Link} {sh sh' : List Entry}, Sharing spec β₀ z₁ z₂ ρ c w₁ w₂ β sh → c.addsAll more sh = some sh' →
      ∃ β', Sharing spec β₀ z₁ z₂ ρ c w₁ w₂ β' sh' := by
  have there : ∀ {store : List SRec} {recs : Array Rec} {p : Nat × Key} {v : Cell T}, StoreOk ρ store recs → valueOf store p = some v →
      ∃ x, ρ p.1 = .record x := by
    intro store recs p v ok e
    obtain ⟨r, m, ei, _⟩ := valueOf_rec e
    obtain ⟨x, _, o⟩ := ok.each r m
    exact ⟨x, by rw [← ei]; exact o.id⟩
  intro more
  induction more with
  | nil => intro β sh sh' h s; cases s; exact ⟨β, h⟩
  | cons e rest ih =>
    intro β sh sh' h s
    simp only [Conf.addsAll] at s
    split at s
    · next ag =>
      obtain ⟨sh₁, ad, s⟩ := Option.bind_eq_some_iff.1 s
      obtain ⟨p, ep⟩ := agrees_known ag
      obtain ⟨x, ex⟩ := there a ep
      obtain ⟨β₁, h₁, _⟩ := adds_ok h a b ex (fun q eq => by obtain ⟨v, ev⟩ := agrees_right ag eq; exact there b ev) ad
      exact ih h₁ s
    · cases s

/-- The pair once they are, and `more` is shared besides -/
def Conf.published (c : Conf) (spec : Nat → Option Around) (more : List Entry := []) : Option Conf :=
  if c.synced then ((c.addsAll more c.shared).bind (c.publishes spec c.pending)).map fun sh =>
    { c with shared := sh.map (fun e => { e with was := (valueOf c.a.store e.left).bind (·.value) }), pending := [] }
  else none

def St.withMade (w : St W) (code : Nat) (scope : List Value) : St W := { w with world := { w.world with made := w.world.made.push ⟨code, scope⟩ } }

theorem publish_one {ρ : Valuation} {c : Conf} {w₁ w₂ : St W} (a₀ : StoreOk ρ c.a.store w₁.records) (b : StoreOk ρ c.b.store w₂.records)
    {code : Nat} {s : Around} (sp : spec code = some s) {v e m : T} (fit : c.fitsAround s v e m = true) {β : List Link} {sh sh' : List Entry}
    (start : Sharing spec β₀ z₁ z₂ ρ c w₁ w₂ β sh) (es : c.shares v e m s.outers sh = some sh') :
    ∃ β', Sharing spec β₀ z₁ z₂ ρ c (St.withMade w₁ code [v.eval ρ]) (St.withMade w₂ code [e.eval ρ, m.eval ρ]) β' sh' := by
  let x₁ := St.withMade w₁ code [v.eval ρ]
  let x₂ := St.withMade w₂ code [e.eval ρ, m.eval ρ]
  obtain ⟨β', sh', sub, reach⟩ := shares_ok a₀ b start es
  simp only [Conf.fitsAround, Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq] at fit
  obtain ⟨⟨⟨fi, fa⟩, fd⟩, fm⟩ := fit
  have cap : Captures s β' w₁.records w₂.records [v.eval ρ] [e.eval ρ, m.eval ρ] := by
    refine ⟨v.eval ρ, rfl, fun t => ?_, fun t => ?_, fun x mx => ?_, e.eval ρ, m.eval ρ, rfl, fun d ed => ?_, fun d ed => ?_, reach⟩
    · rw [ite_eq_left t] at fi
      obtain ⟨r, q⟩ := Option.isSome_iff_exists.1 fi
      obtain ⟨j, y, _, ej, o⟩ := look_rec a₀ q
      exact ⟨j, y, ej, o.is⟩
    · rw [t] at fi
      simp only [Bool.false_eq_true, ite_false, decide_eq_true_eq] at fi
      rw [fi]; rfl
    · obtain ⟨u, fu, lu⟩ := walk_ok a₀ (fa x mx)
      cases u with
      | none => exact fu
      | some _ => exact lu.elim
    · rw [ed] at fd
      obtain ⟨j, q⟩ := Option.isSome_iff_exists.1 fd
      obtain ⟨y, uy, _⟩ := climb_ok b q; exact ⟨y, uy⟩
    · rw [ed] at fm
      obtain ⟨j, q⟩ := Option.isSome_iff_exists.1 fm
      obtain ⟨y, uy, _⟩ := climb_ok b q; exact ⟨y, uy⟩
  have g := sh'.good
  have g' : Good spec β' x₁ x₂ := by
    refine ⟨g.rest, by simp [x₁, x₂, St.withMade, g.size], fun j x y ex ey => ?_, g.apart, g.holds⟩
    simp only [x₁, x₂, St.withMade] at ex ey
    rcases Nat.lt_trichotomy j w₁.world.made.size with l | l | l
    · rw [Array.getElem?_push_lt l, ← Array.getElem?_eq_getElem l] at ex
      rw [Array.getElem?_push_lt (by rw [← g.size]; exact l), ← Array.getElem?_eq_getElem (by rw [← g.size]; exact l)] at ey
      exact g.made j x y ex ey
    · subst l
      have ey' : (w₂.world.made.push ⟨code, [e.eval ρ, m.eval ρ]⟩)[w₂.world.made.size]? = some y := by rw [← g.size]; exact ey
      simp at ex ey'
      subst ex; subst ey'
      exact ⟨rfl, s, sp, cap⟩
    · rw [Array.getElem?_eq_none (by simp; omega)] at ex; cases ex
  exact ⟨β', g', sh'.frame, sh'.old₁, sh'.old₂, sh'.shared₁, sh'.shared₂, sh'.listed, sh'.unsure⟩

theorem publishes_ok {ρ : Valuation} {c : Conf} : ∀ {ps : List Pending} {w₁ w₂ x₁ x₂ : St W} {β : List Link} {sh sh' : List Entry},
    StoreOk ρ c.a.store w₁.records → StoreOk ρ c.b.store w₂.records → Sharing spec β₀ z₁ z₂ ρ c w₁ w₂ β sh → c.publishes spec ps sh = some sh' →
    x₁.records = w₁.records → x₂.records = w₂.records → x₁.world.made = w₁.world.made ++ (ps.map (·.left ρ)).toArray →
    x₂.world.made = w₂.world.made ++ (ps.map (·.right ρ)).toArray → x₁.world.rest = w₁.world.rest → x₂.world.rest = w₂.world.rest →
    ∃ β', Sharing spec β₀ z₁ z₂ ρ c x₁ x₂ β' sh'
  | [], w₁, w₂, x₁, x₂, β, sh, sh', _, _, start, e, e₁, e₂, m₁, m₂, r₁, r₂ => by
    cases e
    have q₁ : x₁ = w₁ := by
      rcases x₁ with ⟨_, _, _⟩; rcases w₁ with ⟨_, _, _⟩; simp at e₁ m₁ r₁; simp [e₁, m₁, r₁]
    have q₂ : x₂ = w₂ := by
      rcases x₂ with ⟨_, _, _⟩; rcases w₂ with ⟨_, _, _⟩; simp at e₂ m₂ r₂; simp [e₂, m₂, r₂]
    subst q₁; subst q₂
    exact ⟨β, start⟩
  | p :: rest, w₁, w₂, x₁, x₂, β, sh, sh', a, b, start, e, e₁, e₂, m₁, m₂, r₁, r₂ => by
    simp only [Conf.publishes] at e
    split at e
    · next s sp =>
      split at e
      · next fit =>
        split at e
        · next sh₁ es =>
          obtain ⟨β₁, start⟩ := publish_one a b sp fit start es
          exact publishes_ok (w₁ := w₁.withMade p.code [p.v.eval ρ]) (w₂ := w₂.withMade p.code [p.e.eval ρ, p.m.eval ρ]) a b start e e₁ e₂ (by rw [m₁]; simp [St.withMade, Pending.left]) (by rw [m₂]; simp [St.withMade, Pending.right]) r₁ r₂
        · cases e
      · cases e
    · cases e

theorem published_ok (hz : ∀ k ∈ β₀, k.left.1 < z₁.size) {ρ : Valuation} {c c' : Conf} {more : List Entry} {w₁ w₂ : St W} {β : List Link} {u₁ u₂ : St W} {own₁ own₂ : Loc → Prop}
    (held : Held spec β₀ z₁ z₂ ρ c w₁ w₂ β u₁ u₂ own₁ own₂) (ids : IdsOk c)
    (a : ∀ ρ', Agree c.K.size ρ ρ' → StoreOk ρ' c.a.store w₁.records) (b : StoreOk ρ c.b.store w₂.records) (p : c.published spec more = some c') :
    (c'.K = c.K ∧ c'.facts = c.facts ∧ c'.a = c.a ∧ c'.b = c.b) ∧ IdsOk c' ∧
      ∃ β u₁ u₂ own₁ own₂, ∀ ρ', Agree c'.K.size ρ ρ' → Held spec β₀ z₁ z₂ ρ' c' w₁ w₂ β u₁ u₂ own₁ own₂ := by
  unfold Conf.published at p
  split at p
  · next syn =>
    obtain ⟨sh, es, rfl⟩ := Option.map_eq_some_iff.1 p
    obtain ⟨sh₀, em, es⟩ := Option.bind_eq_some_iff.1 es
    have a₀ := a ρ (.refl _ _)
    -- the state there would be had none of them been made
    let y₁ : St W := ⟨w₁.records, ⟨u₁.world.made, w₁.world.rest⟩⟩
    let y₂ : St W := ⟨w₂.records, ⟨u₂.world.made, w₂.world.rest⟩⟩
    obtain ⟨g, f⟩ := based_ok hz held a₀ b syn (x₁ := y₁) (x₂ := y₂) rfl rfl rfl rfl held.rest
    have syn' := syn
    simp only [Conf.synced, List.all_eq_true] at syn'
    have start : Sharing spec β₀ z₁ z₂ ρ c y₁ y₂ β c.shared := by
      refine ⟨g, f, fun l m => held.old₁ l (held.mine₁ l m), fun l m => held.old₂ l (held.mine₂ l m), fun k mk m => held.shared₁ k mk (held.mine₁ _ m),
        fun k mk q h m => held.shared₂ k mk q h (held.mine₂ _ m), fun e me => ?_, fun e me => ?_⟩
      · obtain ⟨k, mk, i, no, yes⟩ := held.listed e me
        exact ⟨syn' e me, ids.shared e me, k, mk, i, no, fun o => (yes o).1⟩
      · obtain ⟨k, mk, i, n₁, n₂⟩ := held.unsure e me
        exact ⟨k, mk, i, fun x => n₁ (held.mine₁ _ x), fun q h x => n₂ q h (held.mine₂ _ x)⟩
    obtain ⟨_, start⟩ := addsAll_ok (w₁ := y₁) (w₂ := y₂) a₀ b start em
    obtain ⟨β', sh'⟩ := publishes_ok (w₁ := y₁) (w₂ := y₂) (x₁ := w₁) (x₂ := w₂) a₀ b start es rfl rfl held.world₁ held.world₂ rfl rfl
    have grow : c.K.size ≤ c.K.size := Nat.le_refl _
    have ag : Agree c.K.size ρ ρ := .refl _ _
    have ids' : IdsOk { c with shared := sh.map (fun e => { e with was := (valueOf c.a.store e.left).bind (·.value) }), pending := [] } := by
      refine ⟨ids.a, ids.b, fun q mq => ?_, ids.unsure⟩
      obtain ⟨q, mq₀, rfl⟩ := List.mem_map.1 mq
      obtain ⟨_, low, _⟩ := sh'.listed q mq₀
      exact ⟨low.1, low.2⟩
    refine ⟨⟨rfl, rfl, rfl, rfl⟩, ids', held_new rfl sh'.good sh'.frame ids' (fun l ml => ?_) (fun l ml => ?_) (fun q mq => ?_) fun q mq => ?_⟩
    · have ml := ml.agree ids.a ag
      refine ⟨sh'.old₁ l ml, fun k mk el => ?_⟩
      obtain ⟨q, mq, i⟩ := sh'.shared₁ k mk (by rw [el]; exact ml)
      exact ⟨_, List.mem_map.2 ⟨q, mq, rfl⟩, i.agree (sh'.listed q mq).2.1 ag⟩
    · have ml := ml.agree ids.b ag
      refine ⟨sh'.old₂ l ml, fun k mk el => ?_⟩
      obtain ⟨q, mq, i⟩ := sh'.shared₂ k mk l el ml
      exact ⟨_, List.mem_map.2 ⟨q, mq, rfl⟩, i.agree (sh'.listed q mq).2.1 ag⟩
    · obtain ⟨q, mq₀, rfl⟩ := List.mem_map.1 mq
      obtain ⟨agr, low, k, mk, i, no, yes⟩ := sh'.listed q mq₀
      refine ⟨k, mk, i.agree low ag, no, fun o => ⟨yes o, ?_⟩⟩
      obtain ⟨y, ey⟩ := agrees_known agr
      obtain ⟨u, eu, _⟩ := sh'.good.holds k mk
      refine ⟨u, eu, fun ρ' x => ?_⟩
      have x := ag.trans grow x
      have := valueOf_ok (a ρ' x) ey (i.agree low x).1
      rw [i.2.1, show (k.left.1, k.left.2) = k.left from rfl, eu] at this
      cases this
      show _ = ((valueOf c.a.store q.left).bind (·.value)).map _
      rw [ey]; rfl
    · obtain ⟨k, mk, i, n₁, n₂⟩ := sh'.unsure q mq
      exact ⟨k, mk, i.agree (ids.unsure q mq) ag, fun x => n₁ (x.agree ids.a ag), fun p h x => n₂ p h (x.agree ids.b ag)⟩
  · cases p

/-! ## Whether a binding has a value -/

/-- Whether a binding may be told of a record: it is one around the function, and no other that may be the same has the binding, `others`
being bindings that are not this one -/
def canTell (store : List SRec) (others : List (Nat × Key)) (p : Nat × Key) : Bool :=
  (store.any fun r => r.id = p.1 && !r.whole) && store.all fun r =>
    (r.whole && r.id ≠ p.1) || (cellOf r.cells p.2).isNone || (r.id, p.2) ∈ others

def tell (store : List SRec) (p : Nat × Key) (v : Cell T) : List SRec :=
  store.map fun r => if r.id = p.1 then { r with cells := (p.2, v) :: r.cells } else r

theorem tell_ok {store : List SRec} {ρ : Valuation} {recs : Array Rec} (ok : StoreOk ρ store recs) {p : Nat × Key} {others : List (Nat × Key)}
    (h : canTell store others p = true) {v : Cell T} {a : Nat} (ea : ρ p.1 = .record a) (oth : ∀ q ∈ others, q.2 = p.2 → ρ q.1 ≠ .record a) (ev : cellAt recs (a, p.2) = some (v.map (T.eval ρ))) : StoreOk ρ (tell store p v) recs := by
  simp only [canTell, Bool.and_eq_true, List.any_eq_true, List.all_eq_true, decide_eq_true_eq, Bool.not_eq_true', Bool.or_eq_true, Option.isNone_iff_eq_none, ne_eq] at h
  obtain ⟨⟨r₀, m₀, i₀, w₀⟩, none_⟩ := h
  -- what may be the same record is not known in whole
  have part : ∀ r ∈ store, ρ r.id = .record a → r.whole = false := by
    intro r mr er
    rcases Classical.em (r.id = r₀.id) with e | ne
    · cases w : r.whole with
      | false => rfl
      | true =>
        obtain ⟨_, x, o⟩ := ok.each r mr
        have oi := o.id; rw [er] at oi; cases oi
        cases k : cellOf r.cells p.2 with
        | some c =>
          rcases none_ r mr with (n | n) | n
          · exact absurd (e.trans i₀) n.2
          · rw [k] at n; cases n
          · exact absurd er (oth _ n rfl)
        | none =>
          have := o.whole w p.2 k
          simp only [cellAt, o.is, Option.bind_some, this] at ev
          cases ev
    · exact (ok.apart r mr r₀ m₀ ne (by rw [er, i₀, ea])).1
  have lacks : ∀ r ∈ store, ρ r.id = .record a → cellOf r.cells p.2 = none := by
    intro r mr er
    rcases none_ r mr with (w | n) | n
    · have w := w.1; rw [part r mr er] at w; cases w
    · exact n
    · exact absurd er (oth _ n rfl)
  constructor
  · intro r' mr'
    obtain ⟨r, mr, rfl⟩ := List.mem_map.1 mr'
    obtain ⟨b, x, o⟩ := ok.each r mr
    split
    · next e =>
      have eb := o.id; rw [e, ea] at eb; cases eb
      refine ⟨a, x, by simpa only [e] using ea, o.is, fun k c ec => ?_, fun w => ?_, o.parent, o.finds⟩
      · simp only [cellOf] at ec
        split at ec
        · next q => cases ec; subst q; simpa only [cellAt, o.is, Option.bind_some] using ev
        · exact o.cells k c ec
      · simp only at w; rw [part r mr (by rw [e]; exact ea)] at w; cases w
    · exact ⟨b, x, o⟩
  · intro r' mr' s' ms' ne e
    obtain ⟨r, mr, rfl⟩ := List.mem_map.1 mr'
    obtain ⟨s, ms, rfl⟩ := List.mem_map.1 ms'
    have ids : ∀ r : SRec, (if r.id = p.1 then { r with cells := (p.2, v) :: r.cells } else r).id = r.id := by intro r; split <;> rfl
    have whole : ∀ r : SRec, (if r.id = p.1 then { r with cells := (p.2, v) :: r.cells } else r).whole = r.whole := by intro r; split <;> rfl
    rw [ids, ids] at ne e
    rw [whole, whole]
    obtain ⟨w, w', d⟩ := ok.apart r mr s ms ne e
    refine ⟨w, w', fun k kn => ?_⟩
    by_cases er : r.id = p.1
    · have es : ¬ s.id = p.1 := fun h => ne (er.trans h.symm)
      simp only [er, es, ite_true, ite_false, cellOf] at kn ⊢
      split at kn
      · next q => subst q; exact lacks s ms (by rw [← e, er]; exact ea)
      · exact d k kn
    · simp only [er, ite_false] at kn
      by_cases es : s.id = p.1
      · simp only [es, ite_true, cellOf]
        split
        · next q => subst q; rw [lacks r mr (by rw [e, es]; exact ea)] at kn; cases kn
        · exact d k kn
      · simp only [es, ite_false]; exact d k kn

theorem tell_mine {store : List SRec} {ρ : Valuation} {p : Nat × Key} {v : Cell T} {l : Loc} (m : Mine ρ (tell store p v) l) :
    Mine ρ store l ∨ (ρ p.1 = .record l.1 ∧ p.2 = l.2) := by
  obtain ⟨r', mr', e, k⟩ := m
  obtain ⟨r, mr, rfl⟩ := List.mem_map.1 mr'
  split at e
  · next q =>
    simp only [q, ite_true, cellOf] at k
    split at k
    · next s => exact .inr ⟨by rw [← q]; exact e, s⟩
    · exact .inl ⟨r, mr, e, k⟩
  · next q => simp only [q, ite_false] at k; exact .inl ⟨r, mr, e, k⟩

/-- The pair where the binding `e`, the rest of those not known being `rest`, has the value `v`, or none -/
def Conf.told (c : Conf) (K : T.Kinds) (e : Entry) (rest : List Entry) (v : Option T) : Conf :=
  { K, facts := c.facts
    a := ⟨c.a.state, tell c.a.store e.left ⟨v, e.flags.constant⟩⟩
    b := ⟨c.b.state, match e.right with
      | some q => tell c.b.store q ⟨v, false⟩
      | none => c.b.store⟩
    shared := { e with was := v } :: c.shared, unsure := rest, pending := c.pending }

/-- Where compiled code has shared bindings that are not this one -/
def Conf.others (c : Conf) (e : Entry) : List (Nat × Key) := c.shared.filterMap fun x => if x.left.2 = e.left.2 then none else x.right

/-- What there is to see of either case: the value, a new symbol unless it is known, and that there is none, unless that cannot be -/
def Conf.revealed (c : Conf) : Option (Conf × Option Conf) := match c.unsure with
  | [] => none
  | e :: rest =>
    if e.outer && canTell c.a.store [] e.left && e.right.all (canTell c.b.store (c.others e)) && rest.all fun q => q.left.2 ≠ e.left.2 then
      let v : T := match e.flags.number with
        | some n => .val (.num n)
        | none => .sym c.K.size
      some (c.told (c.K.push anyTag) e rest (some v), if e.flags.init then none else some (c.told c.K e rest none))
    else none

theorem told_ok {ρ ρ₁ : Valuation} {c : Conf} {w₁ w₂ : St W} {β : List Link} {u₁ u₂ : St W} {own₁ own₂ : Loc → Prop}
    (held : ∀ ρ', Agree c.K.size ρ ρ' → Held spec β₀ z₁ z₂ ρ' c w₁ w₂ β u₁ u₂ own₁ own₂) (ids : IdsOk c)
    (a : ∀ ρ', Agree c.K.size ρ ρ' → StoreOk ρ' c.a.store w₁.records) (b : ∀ ρ', Agree c.K.size ρ ρ' → StoreOk ρ' c.b.store w₂.records)
    {e : Entry} {rest : List Entry} (un : c.unsure = e :: rest) (outer : e.outer = true) (ta : canTell c.a.store [] e.left = true)
    (tb : ∀ q, e.right = some q → canTell c.b.store (c.others e) q = true) (others : ∀ q ∈ rest, q.left.2 ≠ e.left.2) {K : T.Kinds} (grow : c.K.size ≤ K.size)
    (ag : Agree c.K.size ρ ρ₁) {v : Option T}
    (is_ : ∀ k ∈ β₀, e.Is ρ k → ∀ u, cellAt u₁.records k.left = some u → ∀ ρ', Agree K.size ρ₁ ρ' → u.value = v.map (T.eval ρ')) :
    let c' := c.told K e rest v
    (∀ ρ', Agree K.size ρ₁ ρ' → StoreOk ρ' c'.a.store w₁.records) ∧ (∀ ρ', Agree K.size ρ₁ ρ' → StoreOk ρ' c'.b.store w₂.records) ∧ IdsOk c' ∧
      ∃ β u₁ u₂ own₁ own₂, ∀ ρ', Agree K.size ρ₁ ρ' → Held spec β₀ z₁ z₂ ρ' c' w₁ w₂ β u₁ u₂ own₁ own₂ := by
  intro c'
  have h₀ := held ρ (.refl _ _)
  have me : e ∈ c.unsure := by rw [un]; exact List.mem_cons_self ..
  obtain ⟨k, mk₀, ik, n₁, n₂⟩ := h₀.unsure e me
  have mk := h₀.frame.sub k mk₀
  obtain ⟨u, eu, cu, ru, _⟩ := h₀.good.holds k mk
  have back : ∀ ρ', Agree K.size ρ₁ ρ' → Agree c.K.size ρ ρ' := fun ρ' x => ag.trans grow x
  have low := ids.unsure e me
  have still₁ : cellAt w₁.records k.left = some u := by rw [h₀.touch₁.same _ (cellAt_lt eu) n₁]; exact eu
  have still₂ : ∀ q, k.right = some q → cellAt w₂.records q = some ⟨u.value, false⟩ := fun q eq => by
    rw [h₀.touch₂.same _ (cellAt_lt (ru q eq)) (n₂ q eq)]; exact ru q eq
  have value := is_ k mk₀ ik u eu
  have below : ∀ {store : List SRec} {p : Nat × Key} {x : Cell T}, Below c.K.size store → Below K.size (tell store p x) := by
    intro store p x h r m
    obtain ⟨q, mq, rfl⟩ := List.mem_map.1 m
    split <;> exact Nat.lt_of_lt_of_le (h q mq) grow
  refine ⟨fun ρ' x => ?_, fun ρ' x => ?_, ⟨below ids.a, ?_, fun q mq => ?_, fun q mq => ?_⟩, β, u₁, u₂, fun l => own₁ l ∨ l = k.left,
    fun l => own₂ l ∨ k.right = some l, fun ρ' x => ?_⟩
  · have i' := ik.agree low (back ρ' x)
    refine tell_ok (a ρ' (back ρ' x)) ta i'.1 (fun _ m => nomatch m) ?_
    rw [i'.2.1, show (k.left.1, k.left.2) = k.left from rfl, still₁]
    simp only [Cell.map, ← value ρ' x, ik.2.2.1, ← cu]
  · have i' := ik.agree low (back ρ' x)
    show StoreOk ρ' (match e.right with
      | some q => tell c.b.store q ⟨v, false⟩
      | none => c.b.store) w₂.records
    split
    · next q eq =>
      obtain ⟨l, el, hl, kl⟩ := i'.right' eq
      have oth : ∀ q' ∈ c.others e, q'.2 = q.2 → ρ' q'.1 ≠ .record l.1 := by
        intro q' m' ek er
        obtain ⟨y, my, ey⟩ := List.mem_filterMap.1 m'
        split at ey
        · cases ey
        · next ne =>
          obtain ⟨k', mk', iy, _⟩ := (held ρ' (back ρ' x)).listed y my
          obtain ⟨l', el', hl', kl'⟩ := iy.right' ey
          rw [hl'] at er; injection er with er
          have : l' = l := Prod.ext er (by rw [← kl', ← kl, ek])
          subst this
          have := h₀.good.apart k' mk' k mk (.inr ⟨l', el', el⟩)
          subst this
          exact ne (iy.2.1.trans ik.2.1.symm)
      refine tell_ok (b ρ' (back ρ' x)) (tb q eq) hl oth ?_
      rw [kl, show (l.1, l.2) = l from rfl, still₂ l el, value ρ' x]; rfl
    · exact b ρ' (back ρ' x)
  · show Below K.size (match e.right with
      | some q => tell c.b.store q ⟨v, false⟩
      | none => c.b.store)
    split
    · exact below ids.b
    · exact fun r m => Nat.lt_of_lt_of_le (ids.b r m) grow
  · rcases List.mem_cons.1 mq with rfl | mq
    · exact ⟨Nat.lt_of_lt_of_le low.1 grow, fun p h => Nat.lt_of_lt_of_le (low.2 p h) grow⟩
    · exact ⟨Nat.lt_of_lt_of_le (ids.shared q mq).1 grow, fun p h => Nat.lt_of_lt_of_le ((ids.shared q mq).2 p h) grow⟩
  · have mq : q ∈ c.unsure := by rw [un]; exact List.mem_cons_of_mem _ mq
    exact ⟨Nat.lt_of_lt_of_le (ids.unsure q mq).1 grow, fun p h => Nat.lt_of_lt_of_le ((ids.unsure q mq).2 p h) grow⟩
  · have h := held ρ' (back ρ' x)
    have i' := ik.agree low (back ρ' x)
    have itself : Entry.Is ρ' { e with was := v } k := i'
    refine ⟨h.good, h.frame, h.world₁, h.world₂, h.rest, h.touch₁.imp fun _ => .inl, h.touch₂.imp fun _ => .inl, fun l m => ?_, fun l m => ?_,
      fun l m => .inl (h.late₁ l m), fun l m => .inl (h.late₂ l m), fun l o lt => ?_, fun l o lt => ?_, fun k' mk' o => ?_, fun k' mk' q eq o => ?_,
      fun q mq => ?_, fun q mq => ?_⟩
    · rcases tell_mine m with m | ⟨m, s⟩
      · exact .inl (h.mine₁ l m)
      · refine .inr (Prod.ext ?_ (s.symm.trans i'.2.1))
        have := i'.1; rw [m] at this; injection this
    · have m : Mine ρ' (match e.right with
        | some q => tell c.b.store q ⟨v, false⟩
        | none => c.b.store) l := m
      split at m
      · next q eq =>
        rcases tell_mine m with m | ⟨m, s⟩
        · exact .inl (h.mine₂ l m)
        · obtain ⟨p, ep, hp, kp⟩ := i'.right' eq
          rw [m] at hp; injection hp with hp
          exact .inr (ep.trans (congrArg some (Prod.ext hp.symm (kp.symm.trans s))))
      · exact .inl (h.mine₂ l m)
    · rcases o with o | rfl
      · exact h.old₁ l o lt
      · exact ⟨k, mk₀, rfl⟩
    · rcases o with o | o
      · exact h.old₂ l o lt
      · exact ⟨k, mk₀, o⟩
    · rcases o with o | o
      · obtain ⟨q, mq, i⟩ := h.shared₁ k' mk' o; exact ⟨q, List.mem_cons_of_mem _ mq, i⟩
      · have : k' = k := h.good.apart k' mk' k mk (.inl o)
        subst this
        exact ⟨_, List.mem_cons_self .., itself⟩
    · rcases o with o | o
      · obtain ⟨q, mq, i⟩ := h.shared₂ k' mk' q eq o; exact ⟨q, List.mem_cons_of_mem _ mq, i⟩
      · have : k' = k := h.good.apart k' mk' k mk (.inr ⟨q, eq, o⟩)
        subst this
        exact ⟨_, List.mem_cons_self .., itself⟩
    · rcases List.mem_cons.1 mq with rfl | mq
      · exact ⟨k, mk, itself, fun o => Bool.noConfusion (outer.symm.trans o), fun _ => ⟨mk₀, u, eu, value ρ' x⟩⟩
      · exact h.listed q mq
    · have mq' : q ∈ c.unsure := by rw [un]; exact List.mem_cons_of_mem _ mq
      obtain ⟨k', mk', i, m₁, m₂⟩ := h.unsure q mq'
      have ne : k'.left ≠ k.left := fun e' => others q mq (by rw [i.2.1, i'.2.1, e'])
      refine ⟨k', mk', i, fun o => ?_, fun p ep o => ?_⟩
      · rcases o with o | o
        · exact m₁ o
        · exact ne o
      · rcases o with o | o
        · exact m₂ p ep o
        · exact ne (congrArg Link.left (h.good.apart k' (h.frame.sub k' mk') k mk (.inr ⟨p, ep, o⟩)))

end Js

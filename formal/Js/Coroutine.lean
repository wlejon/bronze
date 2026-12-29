/-
Promises (ECMA-262 27.2), generators (27.5), async generators (27.6), async
functions (27.7) and async iteration (27.1.6).

The body of a generator or an async function is run by the machine `J`, up to an
operation that stops it: `yield`, `await`, or the end of a generator's
parameters. A return that a generator is resumed with is a throw of a value no
code of the program's sees (`returning`), which every `catch` of the body throws
on (Source.lean `ofGenerator`).
-/
import Js.Builtins
import Js.Source
namespace Js

/-- What `m` gives or throws -/
def attempt {α : Type} (m : H α) : H (Except Value α) := fun s => match m s with
  | some (.ok a, s) => some (.ok (.ok a), s)
  | some (.thr e, s) => some (.ok (.error e), s)
  | none => none

def throwValue {α : Type} (v : Value) : H α := fun s => some (.thr v, s)
def errorOf (k : ErrorKind) (message : String) : H Value := fun s =>
  let (e, s) := newError k message s
  some (.ok e, s)

/-- 7.4.14 CreateIteratorResultObject -/
def iterResult (v : Value) (done : Bool) : H Value :=
  let o : Obj := { kind := .ordinary, proto := .obj Id.object false }
  allocate ((o.put (key "value") ⟨.data v true, true, true⟩).put (key "done") ⟨.data (.bool done) true, true, true⟩)

/-- A built-in function without a name that has values of its own -/
def nativeWith (name : String) (args : List Value) (length : Nat := 1) : H Value :=
  allocate (Realm.described { kind := .partly name args, proto := .obj Id.function true } "" length)

def later (j : Job) : H Unit := change fun w => { w with jobs := w.jobs.push j }

section
variable (c : Calls)

/-! ## Promises -/

def newPromise (proto : Value := .obj Id.promise false) : H Value := allocate { kind := .promise .pending [], proto }

/-- 27.2.1.4, 27.2.1.7 -/
def settle (p v : Value) (rejected : Bool) : H Unit := do
  let .promise .pending reactions := (← objectAt (idOf p)).kind | return ()
  changeObject (idOf p) fun o => { o with kind := .promise (if rejected then .rejected v else .fulfilled v) [] }
  for r in reactions do later (.react r rejected v)

/-- 27.2.1.3.2, from step 7 on -/
def resolveWith (p v : Value) : H Unit := do
  if v == p then settle p (← errorOf .type "Chaining cycle detected for promise") true
  else if !v.isObj then settle p v false
  else match ← attempt (getV c v (key "then")) with
    | .error e => settle p e true
    | .ok f => if f.isCallable then later (.adopt p v f) else settle p v false

/-- 27.2.1.3 CreateResolvingFunctions; the object that both have tells whether either was called. -/
def resolvingFunctions (p : Value) : H (Value × Value) := do
  let called ← allocate { kind := .prim (.bool false), proto := .null }
  return (← nativeWith "%promise resolve" [p, called], ← nativeWith "%promise reject" [p, called])

/-- 27.2.1.5 NewPromiseCapability -/
def newCapability (of : Value) : H Capability := do
  if of == (← fromWorld (·.promise)) then
    let p ← newPromise
    let (resolve, reject) ← resolvingFunctions p
    return ⟨p, resolve, reject⟩
  if !(← isConstructor of) then raise .type "What should make a promise is not a constructor"
  let holder ← newObject
  let p ← c.construct of [← nativeWith "%promise capability" [holder] 2] of
  let own (k : String) : H Value := do
    match ← getOwn (idOf holder) (key k) with
    | some ⟨.data v _, _, _⟩ => if v.isCallable then return v
    | _ => pure ()
    raise .type "A promise's resolve or reject function is not callable"
  return ⟨p, ← own "resolve", ← own "reject"⟩

def isPromise (v : Value) : H Bool := do
  return v.isObj && (← objectAt (idOf v)).kind matches .promise ..

/-- 27.2.4.7.1 PromiseResolve -/
def promiseResolve (of x : Value) : H Value := do
  if ← isPromise x then if (← getV c x (key "constructor")) == of then return x
  let cap ← newCapability c of
  let _ ← c.call cap.resolve .undef [x]
  return cap.promise

/-- 27.2.5.4.1 PerformPromiseThen -/
def performThen (p : Value) (r : Reaction) : H Unit := do
  match (← objectAt (idOf p)).kind with
  | .promise .pending rs => changeObject (idOf p) fun o => { o with kind := .promise .pending (rs ++ [r]) }
  | .promise (.fulfilled v) _ => later (.react r false v)
  | .promise (.rejected v) _ => later (.react r true v)
  | _ => return ()

/-- 7.3.22 SpeciesConstructor -/
def speciesOf (o otherwise : Value) : H Value := do
  let f ← getV c o (key "constructor")
  if f == .undef then return otherwise
  if !f.isObj then raise .type "The constructor property is not an object"
  let s ← getV c f (.sym Sym.species)
  if isNullish s then return otherwise
  if !(← isConstructor s) then raise .type "The species is not a constructor"
  return s

/-- 27.2.1.1.1 IfAbruptRejectPromise -/
def orReject (cap : Capability) (m : H Value) : H Value := do
  match ← attempt m with
  | .ok v => return v
  | .error e =>
    let _ ← c.call cap.reject .undef [e]
    return cap.promise

/-- What two calls of a built-in function have in common to tell the second by: whether it is the first -/
def first (flag : Value) : H Bool := do
  let .prim (.bool called) := (← objectAt (idOf flag)).kind | return false
  changeObject (idOf flag) fun o => { o with kind := .prim (.bool true) }
  return !called

/-- 27.2.4.1.2 PerformPromiseAll -/
def promiseAll (of iterable : Value) (cap : Capability) : H Value := do
  let resolve ← getV c of (key "resolve")
  if !resolve.isCallable then raise .type "The resolve method of the constructor is not a function"
  let it ← iteratorOf c iterable
  let next ← getV c it (key "next")
  let values ← newArray []
  let left ← allocate { kind := .prim (nat 1), proto := .null }
  let mut i := 0
  for _ in List.range 100000 do
    let r ← iteratorNext c it next
    if toBoolean (← getV c r (key "done")) then break
    let v ← getV c r (key "value")
    createDataOrThrow c values (indexKey i) .undef
    let n := i
    let all : H Unit := do
      let p ← c.call resolve of [v]
      let called ← allocate { kind := .prim (.bool false), proto := .null }
      let f ← nativeWith "%promise all element" [called, values, nat n, left, cap.resolve]
      changeObject (idOf left) fun o => match o.kind with
        | .prim (.num k) => { o with kind := .prim (nat (k.truncated.toNat + 1)) }
        | _ => o
      let _ ← c.call (← getV c p (key "then")) p [f, cap.reject]
    if let .error e ← attempt all then
      quietly (iteratorClose c it)
      throwValue e
    i := i + 1
  let _ ← lastOf left values cap.resolve
  return cap.promise
where
  lastOf (left values resolve : Value) : H Value := do
    let .prim (.num k) := (← objectAt (idOf left)).kind | return .undef
    changeObject (idOf left) fun o => { o with kind := .prim (nat (k.truncated.toNat - 1)) }
    if k.truncated.toNat = 1 then c.call resolve .undef [values] else return .undef

/-! ## The operations of a body that can stop -/

/-- 7.4.4 GetIterator of kind async, 27.1.6.1 CreateAsyncFromSyncIterator -/
def asyncIteratorOf (v : Value) : H Value := do
  let method ← getMethod c v (.sym Sym.asyncIterator)
  if method == .undef then
    let it ← iteratorOf c v
    let next ← getV c it (key "next")
    return ← allocate { kind := .fromSync it next, proto := .obj Id.asyncFromSync false }
  let it ← c.call method v []
  if !it.isObj then raise .type "Result of the Symbol.asyncIterator method is not an object"
  return it

def returned (v : Value) : H (Option Value) := do
  if !v.isObj then return none
  match (← objectAt (idOf v)).kind with
  | .returning v => return some v
  | _ => return none

def performWaiting (name : String) (args : List Value) : H Value := do
  match name, args with
  | "async iterator", [v] => asyncIteratorOf c v
  | "method", [v, .str k] => getMethod c v (.str k)
  | "check iterator result", [r] =>
    if !r.isObj then raise .type "Iterator result is not an object"
    return r
  | "return of", [v] => allocate { kind := .returning v, proto := .null }
  | "is a return", [v] => return .bool (← returned v).isSome
  | "value of return", [v] => return (← returned v).getD .undef
  | "close after a throw", [it, v] =>
    if (← returned v).isSome then iteratorClose c it else quietly (iteratorClose c it)
    return .undef
  | name, args => performHost c (.other name) args

def hostOf : Host (State World) := { conversions c with perform := fun op args => match op with
  | .other name => performWaiting c name args
  | op => performHost c op args }

inductive Stop where
  | begins
  | yields (v : Value) (whole : Bool)      -- `whole` is an iterator's result, given on as it is
  | awaits (v : Value)
  | ends (r : Except Value Value)

/-- The body of a `yield*`, by itself -/
def each (async : Bool) (it next : Value) : Bool × J Value :=
  (true, ⟨.begin (Read.delegated async) [(.name "it", ⟨some it, true⟩), (.name "next", ⟨some next, true⟩)], .undef, []⟩)

/-- Runs a body until it stops. -/
def advance : Nat → List (Bool × J Value) → State World → Option (Stop × List (Bool × J Value) × State World)
  | 0, _, _ => none
  | _ + 1, [], _ => none
  | n + 1, (strict, j) :: rest, w =>
    match J.step strict j with
    | .op (.host (.other "begin")) _ j => some (.begins, (strict, j) :: rest, w)
    | .op (.host (.other "yield")) [v] j => some (.yields v false, (strict, j) :: rest, w)
    | .op (.host (.other "yield whole")) [v] j => some (.yields v true, (strict, j) :: rest, w)
    | .op (.host (.other "await")) [v] j => some (.awaits v, (strict, j) :: rest, w)
    | .op (.host (.other "yield each")) [it, next] j => advance n (each false it next :: (strict, j) :: rest) w
    | .op (.host (.other "async yield each")) [it, next] j => advance n (each true it next :: (strict, j) :: rest) w
    | _ => match (J.machine strict).run1 (hostOf c) j w with
      | .on j w => advance n ((strict, j) :: rest) w
      | .hangs => none
      | .ends r w => match rest with
        | [] => some (.ends (match r with
          | .ok v => .ok v
          | .thr e => .error e), [], w)
        | (strict, j) :: rest => advance n ((strict, match r with
          | .ok v => (J.machine strict).deliver j v
          | .thr e => (J.machine strict).raise j e) :: rest) w

def coroutineAt (i : Nat) : H Coroutine := fromWorld fun w => w.coroutines.getD i default
def changeCoroutine (i : Nat) (f : Coroutine → Coroutine) : H Unit := change fun w => { w with coroutines := w.coroutines.modify i f }
def newCoroutine (g : Coroutine) : H Nat := fun s =>
  some (.ok s.world.coroutines.size, { s with world := { s.world with coroutines := s.world.coroutines.push g } })

/-- As many steps as a body takes before it stops. One that goes on past them is taken for one that does not end. -/
def mostSteps : Nat := 3000000

/-- Goes on with a body until it stops again. -/
def resume (i : Nat) (how : Sent) : H Stop := do
  let g ← coroutineAt i
  let to (ctl : Ctl Value) : List (Bool × J Value) := match g.at_ with
    | (strict, j) :: rest => (strict, { j with ctl }) :: rest
    | [] => []
  let from_ ← match how with
    | .begin => pure g.at_
    | .next v => pure (to (.val v))
    | .throw v => pure (to (.thr v))
    | .ret v => do pure (to (.thr (← allocate { kind := .returning v, proto := .null })))
  changeCoroutine i fun g => { g with state := .running, at_ := [] }
  let (stop, at_) ← (fun s => match advance c mostSteps from_ s with
    | some (stop, at_, s) => some (.ok (stop, at_), s)
    | none => none : H (Stop × List (Bool × J Value)))
  changeCoroutine i fun g => { g with at_ }
  if let .ends (.error e) := stop then if let some v ← returned e then return .ends (.ok v)
  return stop

/-! ## Async functions and async generators -/

/-- 27.6.3.5 AsyncGeneratorCompleteStep -/
def completeStep (i : Nat) (r : Except Value Value) (done : Bool) : H Unit := do
  let (_, cap) :: queue := (← coroutineAt i).queue | return ()
  changeCoroutine i fun g => { g with queue }
  let _ ← match r with
    | .ok v => do c.call cap.resolve .undef [← iterResult v done]
    | .error e => c.call cap.reject .undef [e]

mutual
/-- 27.6.3.11 AsyncGeneratorDrainQueue -/
partial def drain (i : Nat) : H Unit := do
  match (← coroutineAt i).queue with
  | [] => changeCoroutine i fun g => { g with state := .done }
  | (.ret v, _) :: _ => awaitReturn i v
  | (.throw e, _) :: _ =>
    completeStep c i (.error e) true
    drain i
  | _ :: _ =>
    completeStep c i (.ok .undef) true
    drain i

/-- 27.6.3.10 AsyncGeneratorAwaitReturn -/
partial def awaitReturn (i : Nat) (v : Value) : H Unit := do
  changeCoroutine i fun g => { g with state := .running }
  match ← attempt (promiseResolve c (← fromWorld (·.promise)) v) with
  | .ok p => performThen p ⟨none, .closed i, .closed i⟩
  | .error e =>
    completeStep c i (.error e) true
    drain i
end

/-- Goes on with the body of an async function or async generator, until it waits for something. -/
partial def drive (i : Nat) (how : Sent) : H Unit := do
  match ← resume c i how with
  | .begins => changeCoroutine i fun g => { g with state := .start }
  | .awaits v =>                                                 -- 27.7.5.3 Await
    match ← attempt (promiseResolve c (← fromWorld (·.promise)) v) with
    | .ok p => performThen p ⟨none, .wake i, .wake i⟩
    | .error e => drive i (.throw e)
  | .yields v _ =>                                               -- 27.6.3.8 AsyncGeneratorYield
    completeStep c i (.ok v) false
    match (← coroutineAt i).queue with
    | [] => changeCoroutine i fun g => { g with state := .yielded }
    | (how, _) :: _ => drive i how
  | .ends r =>
    let g ← coroutineAt i
    if g.kind = .asyncGenerator then
      completeStep c i r true
      drain c i
    else let _ ← match r with
      | .ok v => c.call g.result.resolve .undef [v]
      | .error e => c.call g.result.reject .undef [e]

def runJob : Job → H Unit
  | .adopt p thenable f => do
    let (resolve, reject) ← resolvingFunctions p
    if let .error e ← attempt (c.call f thenable [resolve, reject]) then let _ ← c.call reject .undef [e]
  | .react r rejected v => do
    let given : Except Value Value := if rejected then .error v else .ok v
    match if rejected then r.rejected else r.fulfilled with
    | .wake i => drive c i (if rejected then .throw v else .next v)
    | .closed i =>
      completeStep c i given true
      drain c i
    | .pass => finish r given
    | .call f => finish r (← attempt (c.call f .undef [v]))
where
  finish (r : Reaction) (given : Except Value Value) : H Unit := do
    if let some cap := r.to then
      let _ ← match given with
        | .ok v => c.call cap.resolve .undef [v]
        | .error e => c.call cap.reject .undef [e]

/-- 9.5: the jobs there are, and those they make, in turn -/
def runJobs : Nat → Nat → H Unit
  | 0, _ => fun _ => none
  | n + 1, i => do
    let some j ← fromWorld (·.jobs[i]?) | return ()
    runJob c j
    runJobs n (i + 1)

/-- A call of a generator or an async function, whose parameters are in the record `env` (27.5.3.1, 27.6.3.2, 27.7.5.1) -/
def startCoroutine (kind : CoKind) (f env : Value) (strict : Bool) (body : List Stmt) : H Value := do
  let at_ := [(strict, (⟨.block body, env, []⟩ : J Value))]
  if kind = .async then
    let cap ← newCapability c (← fromWorld (·.promise))
    drive c (← newCoroutine { kind, at_, result := cap }) .begin
    return cap.promise
  let i ← newCoroutine { kind, at_ }
  match ← resume c i .begin with
  | .ends (.error e) => throwValue e
  | _ =>
    changeCoroutine i fun g => { g with state := .start }
    let p ← getV c f (key "prototype")
    allocate { kind := .coroutine i, proto := if p.isObj then p else .obj (if kind = .generator then Id.generator else Id.asyncGenerator) false }

/-! ## The built-in functions -/

def coroutineOf (v : Value) (kind : CoKind) : H (Option (Nat × Coroutine)) := do
  if !v.isObj then return none
  let .coroutine i := (← objectAt (idOf v)).kind | return none
  let g ← coroutineAt i
  return if g.kind = kind then some (i, g) else none

/-- 27.5.3.3 GeneratorResume, 27.5.3.4 GeneratorResumeAbrupt -/
def generatorNative (how : Sent) (this : Value) : H Value := do
  let some (i, g) ← coroutineOf this .generator | raise .type "The method was called on what is not a generator"
  if g.state = .running then raise .type "Generator is already running"
  let ended := g.state = .done || (g.state = .start && !(how matches .next _))
  if ended then
    changeCoroutine i fun g => { g with state := .done, at_ := [] }
    match how with
    | .throw e => return ← throwValue e
    | .ret v => return ← iterResult v true
    | _ => return ← iterResult .undef true
  match ← resume c i how with
  | .yields v whole =>
    changeCoroutine i fun g => { g with state := .yielded }
    if whole then return v else iterResult v false
  | .ends r =>
    changeCoroutine i fun g => { g with state := .done }
    match r with
    | .ok v => iterResult v true
    | .error e => throwValue e
  | _ => unknown "a generator that awaits"

/-- 27.6.1.2 - 27.6.1.4 -/
def asyncGeneratorNative (how : Sent) (this : Value) : H Value := do
  let cap ← newCapability c (← fromWorld (·.promise))
  let some (i, g) ← coroutineOf this .asyncGenerator
    | let _ ← c.call cap.reject .undef [← errorOf .type "The method was called on what is not an async generator"]
      return cap.promise
  let isDone := g.state = .done || (g.state = .start && how matches .throw _)
  if isDone then
    changeCoroutine i fun g => { g with state := .done }
    match how with
    | .next _ =>
      let _ ← c.call cap.resolve .undef [← iterResult .undef true]
      return cap.promise
    | .throw e =>
      let _ ← c.call cap.reject .undef [e]
      return cap.promise
    | _ => pure ()
  changeCoroutine i fun g => { g with queue := g.queue ++ [(how, cap)] }
  match how with
  | .ret v =>
    if isDone || g.state = .start then awaitReturn c i v
    else if g.state = .yielded then drive c i how
  | _ => if g.state != .running then drive c i how
  return cap.promise

/-- 27.1.6.4 AsyncFromSyncIteratorContinuation -/
def continuation (cap : Capability) (it r : Value) (closes : Bool) : H Value := orReject c cap do
  let done := toBoolean (← getV c r (key "done"))
  let v ← getV c r (key "value")
  let p ← match ← attempt (promiseResolve c (← fromWorld (·.promise)) v) with
    | .ok p => pure p
    | .error e => do
      if !done && closes then quietly (iteratorClose c it)
      throwValue e
  let rejected ← if done || !closes then pure .pass else do pure (.call (← nativeWith "%promise close" [it]))
  performThen p ⟨some cap, .call (← nativeWith "%promise unwrap" [.bool done]), rejected⟩
  return cap.promise

/-- 27.1.6.2 -/
def fromSyncNative (name : String) (this : Value) (args : List Value) : H Value := do
  let .fromSync it next := (← objectAt (idOf this)).kind | raise .type "The method was called on what is not an iterator"
  let cap ← newCapability c (← fromWorld (·.promise))
  orReject c cap do
    let object (r : Value) : H Value := do
      if !r.isObj then raise .type "Iterator result is not an object"
      return r
    match name with
    | "next" => continuation c cap it (← object (← c.call next it args)) true
    | "return" =>
      let f ← getMethod c it (key "return")
      if f == .undef then
        let _ ← c.call cap.resolve .undef [← iterResult (args.getD 0 .undef) true]
        return cap.promise
      continuation c cap it (← object (← c.call f it args)) false
    | _ =>
      let f ← getMethod c it (key "throw")
      if f == .undef then
        iteratorClose c it
        raise .type "The iterator has no throw method"
      continuation c cap it (← object (← c.call f it args)) true

def promiseNative (name : String) (this : Value) (args : List Value) (newTarget : Option Value) : H Value := do
  let a := args.getD 0 .undef
  match name, args with
  | "Promise", _ =>                                              -- 27.2.3.1
    let some t := newTarget | raise .type "Promise constructor cannot be invoked without 'new'"
    if !a.isCallable then raise .type "Promise resolver is not a function"
    let proto ← getV c t (key "prototype")
    let p ← if proto.isObj then newPromise proto else newPromise
    let (resolve, reject) ← resolvingFunctions p
    if let .error e ← attempt (c.call a .undef [resolve, reject]) then let _ ← c.call reject .undef [e]
    return p
  | "get Promise[Symbol.species]", _ => return this
  | "Promise.resolve", _ =>
    if !this.isObj then raise .type "PromiseResolve called on non-object"
    promiseResolve c this a
  | "Promise.reject", _ =>
    let cap ← newCapability c this
    let _ ← c.call cap.reject .undef [a]
    return cap.promise
  | "Promise.all", _ =>
    let cap ← newCapability c this
    orReject c cap (promiseAll c this a cap)
  | "Promise.prototype.then", _ =>                               -- 27.2.5.4
    if !(← isPromise this) then raise .type "Promise.prototype.then called on what is not a promise"
    let cap ← newCapability c (← speciesOf c this (← fromWorld (·.promise)))
    let handler (f : Value) : Handler := if f.isCallable then .call f else .pass
    performThen this ⟨some cap, handler a, handler (args.getD 1 .undef)⟩
    return cap.promise
  | "Promise.prototype.catch", _ => c.call (← getV c this (key "then")) this [.undef, a]
  | "%promise resolve", p :: called :: rest =>
    if ← first called then resolveWith c p (rest.getD 0 .undef)
    return .undef
  | "%promise reject", p :: called :: rest =>
    if ← first called then settle p (rest.getD 0 .undef) true
    return .undef
  | "%promise capability", holder :: rest =>
    for (k, i) in [("resolve", 0), ("reject", 1)] do
      if let some ⟨.data v _, _, _⟩ ← getOwn (idOf holder) (key k) then
        if v != .undef then raise .type "The promise's functions are there already"
      changeObject (idOf holder) (·.put (key k) ⟨.data (rest.getD i .undef) true, true, true⟩)
    return .undef
  | "%promise all element", called :: values :: .num i :: left :: resolve :: rest =>
    if !(← first called) then return .undef
    createDataOrThrow c values (indexKey i.truncated.toNat) (rest.getD 0 .undef)
    promiseAll.lastOf c left values resolve
  | "%promise unwrap", .bool done :: rest => iterResult (rest.getD 0 .undef) done
  | "%promise close", it :: rest =>
    quietly (iteratorClose c it)
    throwValue (rest.getD 0 .undef)
  | "print", _ =>
    let s ← toStr (conversions c) a
    change fun w => { w with printed := w.printed.push s.shown }
    return .undef
  | name, _ => unknown name

def nativeOf (name : String) (this : Value) (args : List Value) (newTarget : Option Value) : H Value :=
  let a := args.getD 0 .undef
  match name with
  | "%GeneratorPrototype%.next" => generatorNative c (.next a) this
  | "%GeneratorPrototype%.return" => generatorNative c (.ret a) this
  | "%GeneratorPrototype%.throw" => generatorNative c (.throw a) this
  | "%AsyncGeneratorPrototype%.next" => asyncGeneratorNative c (.next a) this
  | "%AsyncGeneratorPrototype%.return" => asyncGeneratorNative c (.ret a) this
  | "%AsyncGeneratorPrototype%.throw" => asyncGeneratorNative c (.throw a) this
  | "%AsyncFromSyncIteratorPrototype%.next" => fromSyncNative c "next" this args
  | "%AsyncFromSyncIteratorPrototype%.return" => fromSyncNative c "return" this args
  | "%AsyncFromSyncIteratorPrototype%.throw" => fromSyncNative c "throw" this args
  | "%AsyncIteratorPrototype%[Symbol.asyncIterator]" => pure this
  | "GeneratorFunction" | "AsyncGeneratorFunction" | "AsyncFunction" => unknown name
  | name =>
    if name.startsWith "Promise" || name.startsWith "get Promise" || name.startsWith "%promise" || name == "print" then promiseNative c name this args newTarget
    else native c name this args newTarget

end
end Js

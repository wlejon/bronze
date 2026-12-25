// oracle: run only
// `eval(text)` called by name runs in the caller's scope (ECMA-262 19.2.1.1);
// called any other way, in the global one.
function report(name, run) {
  let result;
  try {
    result = run();
  } catch (e) {
    result = e.name;
  }
  console.log(name + ":", result);
}

report("reads a local", () => {
  const a = 2;
  let b = 3;
  return eval("a * b");
});
report("writes a local", () => {
  let n = 1;
  eval("n = n + 4; n++");
  return n;
});
report("parameters and arguments", () => (function (p, q) {
  return eval("p + q + arguments.length + arguments[2]");
})(1, 2, 10));
report("this", () => ({ v: 7, m() { return eval("this.v"); } }).m());
report("this in an arrow", () => ({ v: 8, m() { return (() => eval("this.v"))(); } }).m());
report("new.target", () => {
  let seen;
  function F() { seen = eval("new.target === F"); }
  new F();
  return seen;
});
report("typeof a missing name", () => { const a = 1; return eval("typeof a + typeof missingName"); });
report("missing name", () => eval("missingName"));
report("a constant", () => { const c = 1; return eval("c = 2"); });
report("the dead zone", () => { const r = eval("later"); let later = 1; return r; });
report("a call has no object", () => {
  function self() { "use strict"; return this; }
  return eval("self()") === undefined;
});
report("a name shadowed", () => {
  const x = "outer";
  { const x = "inner"; return eval("x") + (() => eval("x"))(); }
});
report("a block's own", () => {
  let out = "";
  for (let i = 0; i < 3; i++) out += eval("i * i") + ";";
  try { throw 5; } catch (caught) { out += eval("caught"); }
  return out;
});
report("destructuring into locals", () => {
  let a, b, rest;
  eval("[a, b = 4, ...rest] = [1, undefined, 5, 6]");
  return a + "," + b + "," + rest;
});

// What a sloppy text declares.
report("var goes to the function", () => {
  eval("var made = 5; function twice(x) { return x * 2; }");
  return twice(made) + typeof made;
});
report("and not further", () => {
  (function () { eval("var hidden = 1"); })();
  return typeof hidden;
});
report("a closure sees it", () => {
  const f = () => made2;
  eval("var made2 = 'late'");
  return f();
});
report("var of a parameter's name", () => (function (p) { eval("var p = p + 1"); return p; })(1));
report("var without a value", () => (function (p) { eval("var p"); return p; })(6));
report("it can be deleted", () => {
  eval("var gone = 1");
  const deleted = delete gone;
  return deleted + typeof gone;
});
report("a local can not", () => { var stays = 1; return eval("delete stays") + typeof stays; });
report("let stays inside", () => { eval("let inside = 1; const c = 2; class K {}"); return typeof inside + typeof c + typeof K; });
report("var over a let", () => { let taken = 1; { eval("var taken = 2"); } return taken; });
report("a loop's var", () => { eval("for (var i = 0, n = 3; i < n; i++);"); return i + n; });
report("a var in a block", () => { eval("if (true) { var deep = 1; } else { var other; }"); return deep + String(other); });

// Strict code keeps what it declares.
report("strict text", () => { eval("'use strict'; var own = 1; function g() {}"); return typeof own + typeof g; });
report("strict caller", () => { "use strict"; eval("var own = 1"); return typeof own; });
report("strict text writes a local", () => { let n = 1; eval("'use strict'; n = 2"); return n; });
report("strict missing name", () => { "use strict"; return eval("missingToo = 1"); });
report("strict eval is strict", () => { "use strict"; return eval("(function () { return this; })()") === undefined; });

// Completion values.
const nothing = [];
for (const text of ["", "var q = 3", "function f() {}", "let z = 1", "5; var q = 3", "5; {}", "1; if (0) 2;", "class C {}",
  "for (var i = 0; i < 3; i++) i * 10", "'a'; ;", "3; do { 4; break; } while (0)"]) {
  nothing.push((() => String(eval(text)))());
}
console.log("completions:", nothing.join(" "));

// Closures, and eval in eval.
report("a closure over the caller", () => {
  let count = 0;
  const step = eval("() => ++count");
  step();
  step();
  return count;
});
report("eval in eval", () => {
  const a = 1;
  return eval("const b = 2; eval('const c = 3; eval(\"a + b + c\")')");
});
report("var from two evals down", () => { eval("eval('var far = 9')"); return far; });
report("this from two evals down", () => ({ v: 3, m() { return eval("eval('this.v')"); } }).m());
report("a function in the text", () => {
  let hidden = 4;
  return eval("(function (hidden2) { return hidden + hidden2 + arguments.length + (this === undefined); })")(5);
});

// Around objects of `with`.
report("eval in with", () => {
  const o = { x: 1, f() { return this === o; } };
  let y = 2;
  with (o) { return eval("x + y") + String(eval("f()")); }
});
report("var in with", () => {
  const o = { x: 1 };
  with (o) { eval("var x = 5; var fresh = 6"); }
  return o.x + String(x) + fresh;
});

// Any other call is of the global scope.
var shared = "global";
globalThis.shared = "global";
report("indirect", () => { const shared = "local"; const e = eval; return e("shared") + (0, eval)("shared") + eval?.("shared"); });
report("indirect this", () => { const e = eval; return e("this === globalThis"); });
report("indirect var", () => { const e = eval; e("var indirectVar = 1; let indirectLet = 2"); return typeof globalThis.indirectVar + typeof indirectLet; });
report("no string", () => { const o = {}; return eval(o) === o && eval() === undefined; });
report("one argument", () => { const a = 1; return eval("a", "2"); });
report("spread", () => { const a = 6; return eval(...["a"]); });
report("another eval", () => { const eval = (x) => x + "!"; return eval("a"); });
report("a syntax error", () => { const a = 1; return eval("a +"); });
report("what it throws", () => { const a = 1; return eval("throw { name: 'mine' + a }"); });
report("a method of a class", () => {
  class A { constructor() { this.v = 1; } get() { return eval("this.v"); } static make = eval("3"); }
  return new A().get() + A.make;
});
report("a derived constructor", () => {
  class A { constructor(v) { this.v = v; } }
  class B extends A { constructor() { const w = eval("40"); super(w); this.w = eval("this.v + 2"); } }
  return new B().w;
});
report("a generator", () => {
  function* g(a) { yield eval("a + 1"); a = 5; yield eval("a"); }
  return [...g(1)].join();
});
report("a default value", () => (function (a, b = eval("a * 2")) { return b; })(21));

const order = [];
Promise.resolve().then(() => order.push("job"));
eval("order.push('eval')");
order.push("after");
console.log(order.join());

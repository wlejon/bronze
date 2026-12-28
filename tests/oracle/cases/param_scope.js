// A parameter's default value sees the parameters and the scope around the
// function, never what the body declares (ECMA-262 10.2.11), and reads a
// parameter not bound yet as uninitialized.
const outcome = (label, run) => {
  try {
    console.log(label, JSON.stringify(run()));
  } catch (e) {
    console.log(label, e.name, e.message);
  }
};
let x = "outer";

outcome("read", () => { function f(a = x) { var x = "body"; return [a, x]; } return f(); });
outcome("closure", () => { let p; const o = { m(_ = (p = () => x)) { var x = "body"; return x; } }; return [o.m(), p()]; });
outcome("both close", () => { let p; const o = { m(_ = (p = () => x)) { var x = "body"; return () => x; } }; return [o.m()(), p()]; });
outcome("let", () => { let p; function f(a = (p = () => x)) { let x = "body"; return [(() => x)(), p()]; } return f(); });
outcome("function", () => { let p; function f(a = (p = () => x)) { function x() {} return [typeof (() => x)(), p()]; } return f(); });
outcome("pattern", () => { function f({ a = x, [x]: b = 2 } = {}) { var x = "body"; return [a, b, x]; } return [f(), f({ outer: 3 })]; });
outcome("generator", () => { function* g(a = x) { var x = "body"; yield a; yield x; } return [...g()]; });
outcome("write", () => { let n = 1; function f(a = (n = 2)) { var n = 3; return n; } return [f(), n]; });

outcome("self", () => { function f(x = x) { return x; } return [f(1), f()]; });
outcome("later", () => { function f(a = x, x) { return a; } return f(undefined, 1); });
outcome("earlier", () => { function f(x, a = x) { return a; } return f(1); });
outcome("typeof", () => { function f(x = typeof x) { return x; } return f(); });
outcome("call", () => { function f(outcome = outcome()) {} return f(); });
outcome("in a pattern", () => { function f([a = b, b] = []) { return a; } return [f([1]), f()]; });
outcome("later closure", () => { function f(a = () => b, b = 5) { return a(); } return f(); });
outcome("same name inside", () => { function f(x = ((x) => x)(1), y = x) { return y; } return f(); });
class Reads { static async *m(x = x) {} }
outcome("async generator", () => Reads.m());

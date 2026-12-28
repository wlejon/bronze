// A sloppy function may give one name to several of its parameters, its `var`s
// and the functions it declares: they are one binding, and a function wins
// over a parameter, the last function over the others.
function twice(a, a) {
  return a;
}
console.log(twice(1, 2), twice("only"), twice.length);

function between(a, b, a) {
  return [a, b, arguments[0], arguments.length];
}
console.log(between(1, 2, 3));

function captured(a, a) {
  return () => a++ + a;
}
console.log(captured(10, 20)());

function overParam(f) {
  const before = typeof f;
  function f() {
    return "function";
  }
  return before + " " + f();
}
console.log(overParam(1), overParam("s"));

function withVar() {
  const before = f();
  var f = 5;
  function f() {
    return "hoisted";
  }
  return [before, f];
}
console.log(withVar());

function bareVar() {
  var f;
  function f() {
    return "kept";
  }
  return f();
}
console.log(bareVar());

function last() {
  const read = () => f();
  const first = [read(), f()];
  f = () => "assigned";
  return [...first, read(), f()];
  function f() {
    return 1;
  }
  function f() {
    return 2;
  }
}
console.log(last(), last());

function three() {
  return pick();
  function pick() {
    return one();
  }
  function one() {
    return 1;
  }
  function one() {
    return 2;
  }
  function one() {
    return 3;
  }
}
console.log(three());

function paramCaptured(f) {
  const get = () => f;
  function f() {}
  const isFunction = typeof get();
  f = 3;
  return [isFunction, get()];
}
let out;
for (let i = 0; i < 2000; ++i) out = paramCaptured(i);
console.log(out);

// A label may stand before an empty statement or a list of `var`s.
function labelled() {
  empty: ;
  list: var x = 1, y = x + 1;
  while (x < 5) skip: { ++x; if (x === 3) break skip; y += x; }
  return [x, y];
}
console.log(labelled());

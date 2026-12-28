// A function declared in a block of sloppy code has the block's binding and a
// `var` of the enclosing function, which takes its value when control reaches
// the declaration (ECMA-262 B.3.2).
function basic(c) {
  const before = typeof f;
  if (c) {
    function f() {
      return "f";
    }
  }
  return [before, typeof f, f && f()];
}
console.log(basic(true), basic(false));

function order() {
  const seen = [];
  {
    seen.push(typeof f, typeof outer());
    f = 1;
    seen.push(typeof f, typeof outer());
    function f() {}
    seen.push(typeof outer());
    f = "block";
    seen.push(f, outer());
  }
  seen.push(f);
  return seen;
  function outer() {
    return f;
  }
}
console.log(order().join(" "));

// Each turn of a loop makes a function of its own, and the last is left.
function loop() {
  const each = [];
  label: for (let i = 0; i < 4; ++i) {
    if (i === 1) continue label;
    function g() {
      return i;
    }
    each.push(() => g());
    if (i === 2) break label;
  }
  return [each.map((e) => e()), g()];
}
console.log(loop());

// No `var` where one would be an error, and none over a parameter.
function conflicts(p) {
  let a = "let";
  {
    function a() {}
    function p() {}
  }
  for (let b of [1]) {
    {
      function b() {}
    }
  }
  try {
    throw 0;
  } catch ({ c = 1 }) {
    {
      function c() {}
    }
  }
  try {
    throw 0;
  } catch (d) {
    {
      function d() {
        return "d";
      }
    }
  }
  return [a, p, typeof b, typeof c, typeof d];
}
console.log(conflicts("parameter"));

function choose(n) {
  switch (n) {
    case 0:
      function h() {
        return 0;
      }
      break;
    case 1:
      break;
    default:
      function h() {
        return 1;
      }
  }
  if (n) function k() {}
  else function m() {}
  return [typeof h, typeof k, typeof m];
}
console.log(choose(0), choose(1), choose(2));

// The clauses share one binding, apart from one of the name outside them.
function shared(n, q) {
  let r = "outside";
  const seen = [];
  switch (n) {
    case 0:
      q = 5;
    case 1:
      seen.push(typeof q);
      function q() {}
      {
        function r() {}
      }
  }
  return [...seen, q, r];
}
console.log(shared(0, "p"), shared(1, "p"), shared(2, "p"));

function sharedLet(n, q) {
  switch (n) {
    case 0:
      let q = 1;
      q = 2;
      n = q;
      break;
    default:
      n = "none";
  }
  return [n, q];
}
console.log(sharedLet(0, "p"), sharedLet(1, "p"));

function replaced() {
  const before = typeof arguments;
  {
    function arguments() {}
  }
  return [before, typeof arguments];
}
console.log(replaced());

// A `var` or a function of the name is the binding that is written.
function existing() {
  var v = 1;
  const before = [v, w()];
  {
    function v() {}
    function w() {
      return "inner";
    }
  }
  function w() {
    return "outer";
  }
  return [...before, typeof v, w()];
}
console.log(existing());

// A function between the block and the mention, and mentions in a closure.
function around() {
  const early = () => typeof x;
  if (true) {
    function x() {
      if (true) {
        function y() {}
      }
      return typeof y;
    }
    function z() {}
  }
  const other = function () {
    {
      function z() {}
    }
  };
  function between() {
    return 1;
  }
  other();
  between();
  return [early(), x(), typeof y, typeof z];
}
console.log(around());

function* paused() {
  yield typeof f;
  {
    yield typeof f;
    function f() {}
  }
  yield typeof f;
}
console.log([...paused()]);

// Strict code has the block's binding only.
function strict() {
  "use strict";
  {
    function s() {}
  }
  return typeof s;
}
console.log(strict());

console.log(typeof top1);
{
  function top1() {}
}
console.log(typeof top1);
{
  function* gen() {}
  async function later() {}
}
console.log(typeof gen, typeof later);

console.log(typeof labelled);
one: two: function labelled() {}

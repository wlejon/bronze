// In a sloppy function with plain parameters `arguments[i]` and the i-th
// parameter are one variable, when that argument was passed (ECMA-262 10.4.4).
function list() {
  return Array.prototype.slice.call(arguments).join();
}

function write(a, b, c) {
  a = a || "A";
  b += 1;
  c = "C";
  return [arguments.length, arguments[0], arguments[1], arguments[2]].join();
}
console.log(write(), write(0), write(1, 2), write(1, 2, 3, 4));

function forward(options, callback) {
  if (typeof options === "function") {
    callback = options;
    options = "none";
  }
  return list.apply(null, arguments) + "|" + options + "|" + typeof callback;
}
console.log(forward("o", 1), forward(function () {}).replace(/\s+/g, ""));

function element(a, b) {
  arguments[0] = "first";
  arguments[1]++;
  arguments[2] = "third";
  const before = a + "," + b;
  a = "again";
  return before + "," + arguments[0] + "," + arguments[1];
}
console.log(element(), element(1), element(1, 2), element(1, 2, 3));

// Every way to write a parameter.
function ways(a, b, c, d, e) {
  var a = a + 1;
  const old = b++;
  [c, { x: d }] = ["c", { x: "d" }];
  for (e of [1, 2]) list(e);
  return old + ":" + list.apply(null, arguments);
}
console.log(ways(1, 2, 3, 4, 5));

function heads(k, i) {
  const seen = [];
  for (k in { p: 1, q: 2 }) seen.push(arguments[0]);
  for (var i = 0; i < 2; i++) seen.push(arguments[1]);
  return seen.join() + "," + arguments[1];
}
console.log(heads("k", "i"));

function closures(a, b) {
  const set = (v) => {
    a = v;
    arguments[1] = v + 1;
  };
  set(5);
  (function (b) {
    b = "inner";
    a++;
    arguments[0] = "own";
  })(1);
  return [a, b, arguments[0], arguments[1]].join();
}
console.log(closures(1, 2));

function named(f) {
  f = function () {};
  return f.name + "," + (arguments[0] === f);
}
console.log(named(1));

function declared(a) {
  function a() {
    return "declared";
  }
  return arguments[0]();
}
console.log(declared(1));

// Deleting an element ends its link, also when it is written again.
function deleted(a, b) {
  delete arguments[0];
  a = 2;
  const there = 0 in arguments;
  arguments[0] = "new";
  arguments[1] = "linked";
  return [there, a, b].join();
}
console.log(deleted(1, 2));

function* paused(a) {
  yield arguments[0];
  a = 2;
  yield arguments[0];
  arguments[0] = 3;
  yield a;
}
console.log([...paused(1)].join());

// Not linked: strict code, and any parameter that is not a plain name.
function strict(a) {
  "use strict";
  a = 2;
  arguments[0] += 5;
  return a + "," + arguments[0];
}
function fallback(a, b = 1) {
  a = 2;
  return a + "," + arguments[0];
}
function rest(a, ...more) {
  arguments[0] = 9;
  return a + "," + more.length;
}
console.log(strict(1), fallback(1), rest(1, 2));

const object = {
  method(a) {
    a = "m";
    return arguments[0];
  },
  set value(v) {
    v = v * 2;
    this.kept = arguments[0];
  },
};
object.value = 4;
console.log(object.method(1), object.kept);

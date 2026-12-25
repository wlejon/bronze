// `with` and functions: `this` of a call, closures, Symbol.unscopables.
var counter = {
  count: 0,
  add(by) {
    this.count += by;
    return this === counter;
  },
  tag(strings, value) {
    return strings.join("|") + value + (this === counter);
  },
};

function bare() {
  "use strict";
  return this;
}

with (counter) {
  console.log(add(2), count, tag`x${1}y`, bare() === undefined);
}
console.log(counter.count);

// A closure keeps the object, and sees what it has when it runs.
var scope = { v: "first" };
var closures = {};
with (scope) {
  closures.get = () => v;
  closures.set = function (value) {
    v = value;
  };
  closures.shadow = function (v) {
    return v;
  };
  closures.args = function () {
    return arguments.length;
  };
}
var v = "global";
scope.v = "second";
console.log(closures.get(), closures.shadow("param"), closures.args(1, 2, 3));
closures.set("third");
console.log(scope.v, v);
delete scope.v;
console.log(closures.get());
closures.set("fourth");
console.log("v" in scope, v);

// Names an object says are not for `with`.
var hidden = { shown: 1, secret: 2, [Symbol.unscopables]: { secret: true, shown: false } };
var secret = "outside";
var shown = "outside";
with (hidden) {
  console.log(shown, secret);
  secret = "still outside";
}
console.log(hidden.secret, secret);

var values = "mine";
var keys = "mine";
with ([1, 2, 3]) {
  console.log(values, keys, length, join("-"), map((x) => x * 2).join());
}
const names = Array.prototype[Symbol.unscopables];
console.log(Object.getPrototypeOf(names), names.values, names.map);

// Generators, async functions and classes made inside.
with ({ start: 5, step: 2, Base: class { hi() { return "hi"; } } }) {
  var gen = function* () {
    start = yield start + step;
    yield start;
  };
  class Derived extends Base {
    total() {
      return start + step + this.hi();
    }
  }
  const g = gen();
  console.log(g.next().value, g.next(40).value, new Derived().total());
  (async () => {
    step = await Promise.resolve(3);
    console.log("async", start + step);
  })();
}

// A function takes the name it is stored under.
var holder = { fn: null };
with (holder) {
  fn = function () {};
}
console.log(holder.fn.name);

// A proxy is asked for each name.
var asked = [];
var proxy = new Proxy({}, {
  has(target, key) {
    if (typeof key === "string") asked.push(key);
    return key === "magic";
  },
  get(target, key) {
    return key === Symbol.unscopables ? undefined : "got " + String(key);
  },
});
with (proxy) {
  console.log(magic, shown);
}
console.log(asked.includes("magic"), asked.includes("shown"));

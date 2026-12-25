// `with`: which names its object answers for, and what is done to them.
var outer = "outer";
var o = { a: 1, b: 2, u: undefined };

with (o) {
  console.log(a, b, outer, u === void 0);
  a = 10;
  b += 5;
  a++;
  outer = "changed";
  console.log(typeof a, typeof missing, delete b, "b" in o);
}
console.log(JSON.stringify(o), outer);

// Properties that come and go, a prototype's included.
var parent = { inherited: "from parent" };
var child = Object.create(parent);
with (child) {
  console.log(inherited);
  inherited = "own now";
  child.outer = "property";
  console.log(outer);
  outer = "stored on child";
  delete child.outer;
  console.log(outer);
}
console.log(child.inherited, parent.inherited, outer);

// The innermost object first; a block's own names before either.
with ({ x: 1, y: 1, z: 1 }) {
  with ({ y: 2, z: 2 }) {
    let z = 3;
    console.log(x, y, z);
  }
  console.log(x, y, z);
}

// `var` is the function's, but its initializer stores where the name is.
function vars(target) {
  with (target) {
    var kept = 1;
    var taken = 2;
  }
  return [kept, taken, JSON.stringify(target)].join(" ");
}
console.log(vars({ taken: 0 }));

// Logical and compound assignments, and what an assignment is worth.
var n = { zero: 0, one: 1, nil: null };
with (n) {
  zero ||= 7;
  one &&= 8;
  nil ??= 9;
  console.log(zero, one, nil, (one = 3), (one *= 4), one--, --one);
}
console.log(JSON.stringify(n));

// The object is found before the value is worked out.
var order = { p: 1 };
var p = "global p";
with (order) {
  p = (delete order.p, "back again");
}
console.log(order.p, p);

// Patterns and loop heads.
var d = { first: 0, rest: null, k: 0, i: 0 };
var plain = 0;
with (d) {
  [first, plain, ...rest] = [1, 2, 3, 4];
  ({ k = 5 } = {});
  console.log(first, plain, rest.join(), k);
  for (i of [1, 2, 3]) if (i === 2) break;
  for (k in { only: 1 });
  for (i = i + 10; i < 14; i++);
}
console.log(JSON.stringify(d), plain);

// A primitive is made an object; null and undefined are not taken.
with ("four") console.log(length, charAt(1));
for (const bad of [null, undefined]) {
  try {
    with (bad) console.log("not reached");
  } catch (e) {
    console.log(e instanceof TypeError);
  }
}

// Leaving the statement early.
function find(list) {
  for (const item of list) {
    with (item) {
      if (skip) continue;
      return name;
    }
  }
}
console.log(find([{ skip: true, name: "a" }, { skip: false, name: "b" }]));

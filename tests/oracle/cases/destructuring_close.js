// What a destructuring target, a default or a nested pattern throws closes the
// iterator being read (ECMA-262 13.15.5.2, 8.6.2); what a step throws does not.
const log = [];
const source = (label, n, { failAt = -1, returns = {}, throws } = {}) => {
  let i = 0;
  return {
    [Symbol.iterator]() { return this; },
    next() {
      if (i === failAt) throw new Error(label + " step");
      return { done: i >= n, value: i++ };
    },
    return() {
      log.push(label + " closed");
      if (throws) throw new Error(label + " return");
      return returns;
    },
  };
};
const run = (label, f) => {
  try {
    console.log(label, JSON.stringify(f()), log.splice(0).join());
  } catch (e) {
    console.log(label, e.message, log.splice(0).join() || "left open");
  }
};
const fail = (what) => { throw new Error(what); };
const o = {};

run("target", () => { [o[fail("target")]] = source("a", 3); });
run("rest target", () => { [...o[fail("rest")]] = source("a", 3); });
run("second target", () => { [o.x, o[fail("second")]] = source("a", 3); });
run("assigned default", () => { let v; [v, v = fail("default")] = { [Symbol.iterator]: () => { const s = source("a", 1); s.next(); return s; } }; });
run("setter", () => { [{ set y(v) { fail("setter"); } }.y] = source("a", 3); });
run("nested", () => { const [p, { q = fail("nested") }] = source("a", 3); });
run("rest nested", () => { const [p, ...{ length, [fail("key")]: k }] = source("a", 3); });
run("error in return", () => { [o[fail("first")]] = source("a", 3, { throws: true }); });
run("step", () => { [o.x, o.y] = source("a", 3, { failAt: 1 }); });
run("no fault", () => { [o.x, o.y = 5] = source("a", 9); return o; });
run("return of a number", () => { try { [o.x] = source("a", 3, { returns: 1 }); } catch (e) { return e.name; } });
run("both", () => { for (const { a = fail("both") } of source("outer", 1)) console.log(a); });

function* waits(from) {
  let got;
  [got, o[yield got]] = from;
  return "finished";
}
for (const how of ["return", "throw", "next"]) {
  run("generator " + how, () => {
    const g = waits(source("g", 5));
    g.next();
    return g[how](how === "throw" ? new Error("thrown in") : "k");
  });
}
let kept = 0;
try {
  for (let i = 0; i < 3; i++) {
    let [a, b = a + i] = [i];
    kept += b;
    [kept, o.z = kept] = [kept + 1];
  }
} finally {
  console.log(kept, o.z);
}

(async () => {
  async function* over(v) { yield* v; }
  try {
    await over({ [Symbol.asyncIterator]: 1, get [Symbol.iterator]() { return fail("asked"); } }).next();
  } catch (e) {
    console.log(e.constructor === TypeError);
  }
})();

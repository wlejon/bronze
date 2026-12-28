// Iterator.zip and zipKeyed (proposal-joint-iteration), chunks and windows
// (proposal-iterator-chunking), and Iterator.prototype.includes.
const show = (label, value) => console.log(label, JSON.stringify(value));
const refused = (label, run) => {
  try {
    show(label, run());
  } catch (e) {
    console.log(label, e.name);
  }
};
const log = [];
const upTo = (name, n) => {
  let i = 0;
  return {
    __proto__: Iterator.prototype,
    next: () => ({ done: i >= n, value: i < n ? name + i++ : undefined }),
    return: () => (log.push("close " + name), {}),
  };
};
const closed = (label) => show(label + " closed", log.splice(0));

show("shortest", [...Iterator.zip([upTo("a", 2), upTo("b", 3), upTo("c", 4)])]);
closed("shortest");
show("longest", [...Iterator.zip([[1, 2, 3], [4]], { mode: "longest", padding: ["x", "y"] })]);
show("longest, unpadded", [...Iterator.zip([[1, 2], [3]], { mode: "longest" })]);
show("strict", [...Iterator.zip([[1, 2], [3, 4]], { mode: "strict" })]);
refused("uneven", () => [...Iterator.zip([upTo("a", 1), upTo("b", 2), upTo("c", 1)], { mode: "strict" })]);
closed("uneven");
show("none", [...Iterator.zip([])]);
const stopped = Iterator.zip([upTo("a", 9), upTo("b", 9)]);
stopped.next();
show("return", stopped.return());
closed("return");
show("after", stopped.next());
refused("string", () => Iterator.zip(["ab"]));
refused("mode", () => Iterator.zip([], { mode: "long" }));

const s = Symbol("s");
const keyed = [...Iterator.zipKeyed({ x: [1, 2], [s]: [3, 4, 5], skipped: undefined })];
show("keyed", keyed);
console.log(keyed[1][s], Object.getPrototypeOf(keyed[0]), Reflect.ownKeys(keyed[0]).length);
show("keyed longest", [...Iterator.zipKeyed({ x: [1, 2], y: [3] }, { mode: "longest", padding: { y: 0 } })]);

show("chunks", [...[1, 2, 3, 4, 5].values().chunks(2)]);
show("windows", [...[1, 2, 3, 4].values().windows(3)]);
show("windows, too few", [...[1, 2].values().windows(3)]);
show("windows, partial", [...[1, 2].values().windows(3, "allow-partial")]);
for (const size of ["2", 1.5, 0, 2 ** 32]) refused("size " + size, () => upTo("a", 1).chunks(size));
closed("sizes");
const pair = upTo("a", 5).windows(2);
pair.next().value.push("mine");
show("own array", pair.next().value);
pair.return();
closed("windows");

show("includes", [upTo("a", 3).includes("a1"), upTo("b", 3).includes("a1"), [NaN].values().includes(NaN)]);
closed("includes");
show("skipping", [[1, 2, 1].values().includes(1, 1), [1, 2].values().includes(1, 1), [1].values().includes(1, Infinity)]);
refused("skip -1", () => [1].values().includes(1, -1));
refused("skip '1'", () => [1].values().includes(1, "1"));

let running;
running = Iterator.zip([{ next: () => ({ done: false, value: 1 }), return: () => (refused("reentered", () => running.next()), {}) }]);
running.return();

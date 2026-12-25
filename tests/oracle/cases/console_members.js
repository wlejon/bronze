// The console's members past the five that log: groups, tables, counters, dir,
// format specifiers, and a Proxy printed as its target.
console.group("outer", 1);
console.log("in\ntwo lines");
console.group();
console.log({ deep: true });
console.groupEnd();
console.groupEnd();
console.groupEnd();
console.log("out");

console.count();
console.count("x");
console.count();
console.countReset();
console.count();

console.table([{ a: 1, b: "two" }, { a: 3, c: null }]);
console.table([[1, 2], [3, 4]], ["1"]);
console.table(["p", { q: 1 }]);
console.table(new Map([["k", 1]]));
console.table(5);

console.dir({ a: { b: { c: { d: 1 } } } }, { depth: 0 });
console.dir({ a: { b: { c: { d: 1 } } } }, { depth: null });
console.dir("text");

console.log("%s is %d years, %i, %f%%", "Ann", "42", 41.9, "1.5rem", "extra");
console.log("100%%", "%c styled", "color: red");
console.log("%cstyled%c plain", "color: red", "");
console.log("100%% alone %s");
console.log("%s %s", "one");
console.log("%x stays", 1);
console.log("%o %O", "quoted", [1]);
const spread = ["%s-%s", 1, 2n, 3];
console.log(...spread);
console.log("%d %i %s", {}, Symbol("s"), Symbol("s"));

console.assert(true, "not shown");
console.assert(false, "on stderr");
console.trace("on stderr");
console.clear();

console.log(new Proxy({ a: 1 }, {}), [new Proxy([1, 2], {})]);
const { proxy, revoke } = Proxy.revocable({}, {});
revoke();
console.log(proxy);
console.log(typeof console.table, typeof console.nothing);
try {
  console.nothing();
} catch (e) {
  console.log(e instanceof TypeError);
}

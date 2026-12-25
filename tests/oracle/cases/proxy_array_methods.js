// An array behind a Proxy with `set` and `deleteProperty` traps and no `get`,
// as state libraries make them: every method that changes the array is seen by
// the traps store by store, in the specification's order.
const log = [];
const target = [1, 2, 3, 4];
const p = new Proxy(target, {
  set(t, key, value, receiver) {
    log.push(`${key}=${value}`);
    return Reflect.set(t, key, value, receiver);
  },
  deleteProperty(t, key) {
    log.push(`-${key}`);
    return Reflect.deleteProperty(t, key);
  },
});

function show(name, result) {
  const shown = result === p ? "the proxy" : String(result);
  console.log(name, "->", shown, "|", log.join(" "), "|", target.join());
  log.length = 0;
}

show("pop", p.pop());
show("shift", p.shift());
show("unshift", p.unshift(8, 9));
show("splice", p.splice(1, 2, "x"));
show("reverse", p.reverse());
show("fill", p.fill(0, 1));
show("copyWithin", p.copyWithin(1, 0));
show("sort", p.sort());
show("push", p.push(5));

console.log(p.push === Array.prototype.push, p.map === Array.prototype.map);
p.forEach((value, index, whole) => {
  if (index === 0) console.log(whole === p);
});
console.log([...p].join(), p.concat([1]).join(), p.indexOf(5), Array.isArray(p.map((x) => x)));
console.log(p.slice(-2).join(), p.join("-"), String(p), p.includes(3), p.at(-1), [...p.entries()].length);

const refusing = new Proxy([1, 2], { set: () => false });
for (const change of [(a) => a.push(3), (a) => a.reverse(), (a) => a.splice(0, 1)]) {
  try {
    change(refusing);
    console.log("not refused");
  } catch (e) {
    console.log(e instanceof TypeError);
  }
}
console.log(refusing.join());

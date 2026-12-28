// @@species may answer any object for slice, splice, concat, flat, flatMap,
// map and filter to build their result in: it is written as whatever it is.
const names = ['slice', 'splice', 'concat', 'flat', 'flatMap', 'map', 'filter'];

function run(label, make) {
  for (const name of names) {
    const a = [1, 2, 3];
    a.constructor = { [Symbol.species]: make(a) };
    let out;
    try {
      const args = name === 'splice' ? [0, 2] : name === 'slice' ? [0, 2] : name === 'concat' ? [[4]]
        : name === 'flat' ? [] : [(x) => x];
      const r = a[name](...args);
      out = r === a ? 'self ' + JSON.stringify(a) : JSON.stringify(r);
    } catch (e) {
      out = e.name;
    }
    console.log(label, name, out);
  }
}

run('plain', () => function (n) { this.asked = n; });
run('frozen', () => function () { return Object.freeze([]); });
run('typed', () => function () { return new Uint8Array(1); });
run('setter', () => function () {
  Object.defineProperty(this, '0', { set() {}, configurable: false });
});
run('longer', () => function () { return [9, 9, 9, 9, 9, 9]; });
run('self', (a) => function () { return a; });
run('proxy', () => function () {
  return new Proxy({}, { defineProperty(t, k, d) { return Reflect.defineProperty(t, k + '!', d); } });
});

// An argument's valueOf shortens the array after its length was read.
const shrinking = Array(5000).fill(7);
const cut = shrinking.slice({ valueOf() { shrinking.length = 0; shrinking.push(1); return 0; } });
console.log(cut.length, cut[0], cut[1], 1 in cut);

// flat asks IsArray, not @@isConcatSpreadable.
const spreadable = { length: 1, 0: 'x', [Symbol.isConcatSpreadable]: true };
const closed = [5];
closed[Symbol.isConcatSpreadable] = false;
console.log([spreadable].flat()[0] === spreadable, [closed].flat()[0]);

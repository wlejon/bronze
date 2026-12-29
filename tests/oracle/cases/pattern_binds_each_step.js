// An array pattern binds each name when the iterator has been stepped for it
// (8.6.2), before the next step and before the iterator is closed, so the
// iterator's own code sees what is bound already; and a hole in a list with a
// spread is no element (13.2.4.1).
const make = (see) => ({
  [Symbol.iterator]() {
    let n = 0;
    return {
      next() { console.log('next sees', see()); return { value: ++n, done: false }; },
      return() { console.log('return sees', see()); return {}; },
    };
  },
});
const asked = (f) => { try { return f(); } catch (e) { return e.name; } };

let a, b;
[a, b] = make(() => [a, b].join());
var v;
var [v] = make(() => v);
{ let [q, r] = make(() => asked(() => q) + ' ' + asked(() => r)); console.log(q, r); }

const fixed = 0;
let z = 0;
try { [z, fixed] = make(() => z); } catch (e) { console.log(e.name, z); }

function first([p, q = p]) { return () => [p, q].join(); }
let g = 0;
console.log(first(make(() => ++g))(), first([5])(), first('xy')(), first(new Float32Array([1.5, 2]))());
let c, d;
const keep = () => [c, d].join();
[c, d] = [1, 2]; console.log(keep());
[c, d] = [d, c]; console.log(keep());
[c, d] = new Set([7]); console.log(keep());
[[c], d] = [[3], 4]; console.log(keep());
console.log(asked(() => { [[c], d] = [null, 9]; }), keep());

const xs = [1];
const list = [, ...xs, , 2];
console.log(0 in list, 1 in list, 2 in list, list.length, Object.keys(list).join());
console.log([...xs, ,].length, 1 in [...xs, ,]);

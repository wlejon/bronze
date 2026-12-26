// What a try assigned is there after it when its catch always leaves, by a
// throw as by a return, and whatever is done with the value next.
const same = (v) => v;
const boom = () => { throw new TypeError('boom'); };

function byThrow(f) { let x; try { x = f(5); } catch (e) { throw new Error('again: ' + e.message); } return x; }
function byEither(f) {
  let x = 'before';
  try { x = f(5); } catch (e) { if (e.code) throw e; throw new Error('second'); }
  return x;
}
function byReturn(f) { let x; try { x = f(5); } catch (e) { return e.message; } return x; }
function counted(f) { let n = 1; try { n = f(5) + 1; } catch (e) { throw e; } n += 10; return n; }
function varied(f) { var x; try { x = f(5); } catch { throw 'thrown'; } if (x) return x; return 'none'; }
function closed(f) { let x; try { x = f(5); } catch (e) { throw e; } return (() => x)(); }
function mentioned(f) { let x = 1; try { x = 2; x = f(5); } catch (e) { throw new Error('x was ' + x); } return x; }
function nested(f) {
  let x, y = 0;
  try {
    try { x = f(5); y = 1; } catch (e) { throw new Error('inner'); }
    y += x;
  } catch (e) { return e.message + ' ' + y; }
  return x + ' ' + y;
}
function looped(f) {
  let last = 0, sum = 0;
  for (let i = 0; i < 4; i++) {
    let x;
    try { x = f(i); last = x; } catch (e) { throw new Error('at ' + i); }
    if (x === 1) continue;
    sum += x;
  }
  return last + ' ' + sum;
}
class Held { constructor(f) { let x; try { x = f(5); } catch (e) { throw e; } this.x = x; } }

for (const run of [byThrow, byEither, byReturn, counted, varied, closed, mentioned, nested, looped, (f) => new Held(f).x]) {
  let out;
  for (let i = 0; i < 200; i++) out = run(same);
  console.log(out);
  try { console.log(run(boom)); } catch (e) { console.log('threw', e.message ?? e); }
}

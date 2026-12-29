// What a pattern and a loop ask of an iterator, and when: an elision steps it
// and leaves `value` unread (8.6.2), a step that fails closes nothing, `break`
// and an outer `continue` close; and what a loop goes through is evaluated
// where the names of its head have no value yet (14.7.5.6).
const log = [];
const make = (n) => ({
  [Symbol.iterator]() {
    let i = 0;
    return {
      next() {
        const k = i++;
        log.push('next' + k);
        return { get done() { log.push('done' + k); return k >= n; }, get value() { log.push('value' + k); return k; } };
      },
      return() { log.push('return'); return {}; },
    };
  },
});
const show = (what) => { console.log(what + ':', log.join(' ') || 'nothing'); log.length = 0; };
const asked = (f) => { try { return f(); } catch (e) { return e.name; } };

{ const [, b] = make(3); show('elision ' + b); }
{ const [, , ] = make(3); show('two elisions'); }
{ const [] = make(3); show('empty'); }
{ let a; [, a] = make(1); show('past the end ' + a); }
{ const [, a, ...r] = make(4); show('rest ' + a + ' ' + r); }
{ let a; const see = () => a; [, a] = make(3); show('seen ' + see()); }
{ const [, a] = [1, 2], [, b] = new Float32Array([1, 2]), [, c] = 'xy'; console.log(a, b, c); }

console.log(asked(() => { for (const k of Object.keys(k)) return 'ran'; return 'none'; }));
console.log(asked(() => { for (let k in k) return 'ran'; return 'none'; }));
{
  const k = { a: 1 };
  console.log(asked(() => { for (const k of Object.keys(k)) return 'ran ' + k; return 'none'; }));
  console.log(asked(() => { for (const j of Object.keys(k)) return 'ran ' + j; return 'none'; }));
}

const failing = { [Symbol.iterator]() { return { next() { throw new RangeError('next'); }, return() { log.push('return'); return {}; } }; } };
console.log(asked(() => { const [a] = failing; })); show('a failing step');
console.log(asked(() => { for (const x of failing); })); show('a failing step of a loop');
console.log(asked(() => { for (const x of make(3)) { try { continue; } finally { if (x === 1) break; } } return 'done'; })); show('finally');
console.log(asked(() => { outer: for (const x of make(2)) for (const y of make(2)) continue outer; return 'done'; })); show('continue outer');

const target = {};
for (target.x of [1, 2]);
for ([target.y] of [[3]]);
for (target.z in { q: 1 });
console.log(JSON.stringify(target));

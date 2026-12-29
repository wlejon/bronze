// One template object for each place in the source (13.2.8.4), however it is
// reached, with the tag found before a substitution is evaluated (13.3.11.1).
const same = (strings) => strings;
const seen = [];
function both(fails) {
  try {
    if (fails) throw 1;
  } catch {
    // on
  } finally {
    seen.push(same`in a finally ${fails}`);
  }
}
both(false);
both(true);
console.log(seen[0] === seen[1], seen[0].length);

function* suspended() {
  for (let i = 0; i < 2; i++) seen.push(same`${yield}around a yield`);
}
const g = suspended();
g.next(); g.next(); g.next();
console.log(seen[2] === seen[3]);

const other = () => same`x`;
const another = () => same`x`;
console.log(other() === other(), other() === another());

const log = [];
const o = {
  get tag() { log.push('tag'); return function (s, ...v) { log.push(this === o, s.raw.join('|'), v.join()); return s; }; },
};
const say = (v) => (log.push(v), v);
const got = o.tag`a${say(1)}\n${say(2)}\u{zz}`;
console.log(log.join(' '), got[1] === '\n', got[2], got.raw[2], Object.isFrozen(got), Object.isFrozen(got.raw));
try { missing`${say('never')}`; } catch (e) { console.log(e.name); }
try { o.nothing`${say('evaluated')}`; } catch (e) { console.log(e.name, log.at(-1)); }
class A { static #t(s) { return s; } static f(x) { return x.#t`p`; } }
console.log(A.f(A) === A.f(A), A.f(A)[0], (() => same``)().length);

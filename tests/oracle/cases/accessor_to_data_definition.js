// CreateDataProperty over an accessor (10.1.6.3): the pair gives way to the
// value, the name keeps its place, and a pair that is not configurable refuses.

const seen = [];
const literal = { a: 1, get b() { seen.push('get'); return 2; }, set b(v) { seen.push('set'); }, c: 3, b: 4 };
console.log(JSON.stringify(literal), Object.keys(literal).join(), seen.length);
console.log(JSON.stringify(Object.getOwnPropertyDescriptor(literal, 'b')));
literal.b = 5;
console.log(literal.b, seen.length);

// A computed name, and a spread: both are definitions and run no setter.
const name = 'k' + 1;
const more = { get [name]() { return 'old'; }, [name]: 'new', ...{ [name]: 'spread' } };
console.log(more.k1, Object.keys(more).join());

// Reads that were taught the getter see the value.
const shared = [];
for (let i = 0; i < 40; i++) {
  const o = { get p() { return 'getter'; } };
  if (i % 2) Object.defineProperty(o, 'p', { value: 'value ' + i, writable: true, enumerable: true, configurable: true });
  shared.push(o);
}
const read = (o) => o.p;
console.log(shared.map(read).filter((v) => v === 'getter').length, read(shared[1]), read(shared[39]));

// A class field over an accessor its base put on the object.
class Base { constructor() { Object.defineProperty(this, 'f', { get: () => 'base', configurable: true, enumerable: true }); } }
class Derived extends Base { f = 'field'; }
const d = new Derived();
console.log(d.f, JSON.stringify(Object.getOwnPropertyDescriptor(d, 'f')));

class Shut { constructor() { Object.defineProperty(this, 'f', { get: () => 'shut', configurable: false }); } }
class Over extends Shut { f = 'field'; }
try { new Over(); console.log('no'); } catch (e) { console.log(e instanceof TypeError); }

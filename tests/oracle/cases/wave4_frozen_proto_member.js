// Member caching across frozen dictionary prototypes (e.g., Object.freeze(Cls.prototype)).
function Field(n) {
  this.ORDER = n;
}
Field.prototype = {
  add(a, b) { return (a + b) % this.ORDER; },
  mul(a, b) { return (a * b) % this.ORDER; },
  kind: 42,
};
Object.freeze(Field.prototype);

class SubField extends Field {
  sub(a, b) { return ((a - b) % this.ORDER + this.ORDER) % this.ORDER; }
}

const f = new Field(97n);
let sum = 0n;
for (let i = 0n; i < 2000n; i += 1n) {
  sum += f.add(i, 7n) + f.mul(i, 3n);
}
console.log(sum.toString(), f.kind);

const sf = new SubField(97n);
console.log(sf.add(50n, 60n).toString(), sf.sub(5n, 10n).toString(), sf.kind);

// Own property shadowing must still take precedence over frozen prototype.
const f2 = new Field(97n);
f2.add = function(a, b) { return a + b + 1000n; };
console.log(f2.add(1n, 2n).toString(), f2.mul(2n, 3n).toString());

// Prototype chain with deleted property before freeze.
const proto = { dead: 1, x: 10, y: 20 };
delete proto.dead;
Object.freeze(proto);
const child = Object.create(proto);
let total = 0;
for (let i = 0; i < 500; i++) total += child.x + child.y;
console.log(total);

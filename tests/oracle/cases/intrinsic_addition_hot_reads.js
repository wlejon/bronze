// A key added to a built-in prototype once the reads that found it nowhere are
// optimized: the guards ask again after the addition and must find it.
class A { constructor() { this.a = 1; } }
class B { constructor() { this.b = 2; this.c = 3; } }
const things = [new A(), new B(), new A(), new B()];
const flag = (o) => o.isAdded;
const tally = () => { const n = [0, 0, 0, 0]; for (let i = 0; i < 400; i++) if (flag(things[i & 3]) !== undefined) n[i & 3]++; return n.join(); };
for (let r = 0; r < 150; r++) { tally(); }
console.log(tally());
Object.prototype.isAdded = 'yes';
console.log(tally(), flag(things[0]), tally());
delete Object.prototype.isAdded;
console.log(tally(), flag(things[1]));
for (let r = 0; r < 150; r++) tally();
Object.prototype.isAdded = () => 1;
console.log(tally(), typeof flag(things[2]));
delete Object.prototype.isAdded;

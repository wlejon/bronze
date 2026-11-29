class Point {
    constructor(x, y, z) {
        this.x = x;
        this.y = y;
        this.z = z;
        Object.freeze(this);
    }
    sum() {
        return this.x + this.y + this.z;
    }
}

class ColorPoint {
    constructor(x, y, c) {
        this.x = x;
        this.y = y;
        this.c = c;
        Object.freeze(this);
    }
    describe() {
        return this.x + ":" + this.y + ":" + this.c;
    }
}

let total = 0;
for (let i = 0; i < 2000; ++i) {
    const p = new Point(i, i + 1, i + 2);
    total += p.sum();
}
const sample = new Point(3, 4, 5);
Object.freeze(sample);
console.log("frozen", Object.isFrozen(sample), Object.isSealed(sample), Object.isExtensible(sample));

sample.x = 99;
console.log("sloppy", sample.x);
function strictAssign(o) {
    "use strict";
    o.x = 99;
}
let threw = false;
try {
    strictAssign(sample);
} catch (e) {
    threw = e instanceof TypeError;
}
console.log("strict", threw, total);

let desc = "";
for (let i = 0; i < 100; ++i) {
    const cp = new ColorPoint(i, i * 2, "red");
    desc = cp.describe();
}
console.log("color", desc);

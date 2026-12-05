// Iteration 5 Stage 1A: cross-input inheritance, spare MemberCells,
// conditional trailing constructor fields, child-field class propagation,
// multi-return ObjectLiteral factories, and polymorphic slot reads/writes.

class Child {
    constructor(v) {
        this.scale = v;
    }
}

class Base {
    constructor(x, y, flag) {
        this.x = x;
        this.y = y;
        this.child = new Child(2);
        if (flag) {
            this.extra = x + y;
        }
    }
    baseScore() {
        return this.x * this.child.scale + this.y;
    }
    kind() {
        return 1;
    }
}

class SubA extends Base {
    constructor(x, y, a) {
        super(x, y, false);
        this.a = a;
    }
    kind() {
        return 10 + this.a;
    }
}

class SubB extends Base {
    constructor(x, y, b) {
        super(x, y, true);
        this.b = b;
    }
    kind() {
        return 20 + this.b;
    }
}

class SubC extends Base {
    constructor(x, y, c) {
        super(x, y, false);
        this.c = c;
    }
}

function makeBuf(mode, n) {
    const arr = new Int32Array(n);
    for (let i = 0; i < n; i++) arr[i] = i + mode + 1;
    if (mode === 0) return { arr, tag: 1 };
    if (mode === 1) return { arr, tag: 2 };
    return { arr, tag: 3 };
}

function runPoly(items) {
    let sum = 0;
    for (let i = 0; i < items.length; i++) {
        const it = items[i];
        it.x = it.x + 1;
        sum += it.baseScore() + it.kind() + (it.extra || 0);
    }
    return sum;
}

const warm = [];
for (let i = 0; i < 64; i++) warm.push(new SubA(i, 1, 3));
const s1 = runPoly(warm);

const mixed = [
    new SubA(1, 2, 3),
    new SubB(4, 5, 6),
    new SubC(7, 8, 9),
    new Base(10, 11, true),
];
const s2 = runPoly(mixed);

let bsum = 0;
for (let m = 0; m < 3; m++) {
    const box = makeBuf(m, 8);
    for (let i = 0; i < box.arr.length; i++) bsum += box.arr[i] * box.tag;
}

console.log(s1, s2, bsum);

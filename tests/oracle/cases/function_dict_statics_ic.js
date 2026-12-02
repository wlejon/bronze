function shadow(obj, prop, value) {
    Object.defineProperty(obj, prop, {
        value,
        enumerable: true,
        configurable: true,
        writable: false,
    });
    return value;
}

class Util {
    static get lazyMap() {
        return shadow(this, "lazyMap", [10, 20, 30, 40]);
    }
    static get lazyScale() {
        return shadow(this, "lazyScale", 3);
    }
    static transform(a, b) {
        return a * 2 + b;
    }
    static factor = 7;
}

function runHot(n) {
    let acc = 0;
    for (let i = 0; i < n; i++) {
        acc += Util.transform(i, Util.factor) + Util.lazyMap[i & 3];
    }
    return acc;
}

// First trigger lazy shadow getters -> converts Util's statics to a mutable dictionary.
console.log("lazy:", Util.lazyMap.join(","), Util.lazyScale);
console.log("hot1:", runHot(1000));

// Mutate static method in place (must not return stale cached function).
Util.transform = function (a, b) {
    return a * 3 - b;
};
console.log("mutated:", runHot(10));

// Redefine static data property via Object.defineProperty (structural/attribute change).
Object.defineProperty(Util, "factor", {
    value: 11,
    writable: true,
    enumerable: true,
    configurable: true,
});
console.log("redefined:", runHot(10));

// Delete static method and verify IC invalidation.
delete Util.transform;
console.log("deleted:", typeof Util.transform);

// Redefine a new method, then subclass Util (marks Util as prototype).
Util.transform = function (a, b) {
    return a + b + 1;
};
class SubUtil extends Util {}
console.log("sub:", SubUtil.transform(4, 5), Util.transform(4, 5));

// Verify >8 lazy shadow reshapes on an instance stay sound.
class ManyShadow {
    constructor(base) {
        this.base = base;
    }
}
for (let k = 0; k < 14; k++) {
    Object.defineProperty(ManyShadow.prototype, "g" + k, {
        get() {
            return shadow(this, "g" + k, this.base + k);
        },
        configurable: true,
    });
}
const inst = new ManyShadow(100);
let s = 0;
for (let rep = 0; rep < 20; rep++) {
    s += inst.g0 + inst.g5 + inst.g10 + inst.g13;
}
console.log("many:", s);

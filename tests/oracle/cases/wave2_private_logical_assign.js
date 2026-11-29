// Logical assignment operators (&&=, ||=, ??=) on private class members.

class Box {
    #a = null;
    #b = 0;
    #c = 5;
    #hits = 0;
    #accBacking = 0;

    bump(v) {
        this.#hits++;
        return v;
    }

    get #acc() {
        return this.#accBacking;
    }
    set #acc(v) {
        this.#accBacking = v * 10;
    }

    test() {
        const r1 = (this.#a ??= this.bump(42));
        const r2 = (this.#a ??= this.bump(99));
        const r3 = (this.#b ||= this.bump(7));
        const r4 = (this.#b ||= this.bump(88));
        const r5 = (this.#c &&= this.bump(12));
        const zero = (this.#a &&= 0);
        const r6 = (this.#a &&= this.bump(55));
        const r7 = (this.#acc ||= this.bump(3));
        return [r1, r2, this.#a, r3, r4, this.#b, r5, zero, r6, r7, this.#acc, this.#hits].join(',');
    }
}

const b = new Box();
console.log(b.test());

class Side {
    #x = undefined;
    run(getTarget) {
        return (getTarget().#x ??= 123);
    }
    read() {
        return this.#x;
    }
}
const s = new Side();
let sEvals = 0;
console.log(s.run(() => { sEvals++; return s; }), s.read(), sEvals);
console.log(s.run(() => { sEvals++; return s; }), s.read(), sEvals);

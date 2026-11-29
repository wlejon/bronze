(() => {
    class Box {
        constructor(v) { this._v = v; }
        get v() { return this._v; }
        set v(x) { this._v = x; }
        add(k) { return this._v + k; }
    }

    let secret = 10;
    class Capture {
        read() { return secret; }
        bump(d) { secret += d; return secret; }
    }

    class Base {
        constructor(a) { this.a = a; }
        label() { return "B:" + this.a; }
    }
    class Sub extends Base {
        constructor(a, b) {
            super(a);
            this.b = b;
        }
        label() { return super.label() + ":" + this.b; }
    }

    class SecretField {
        #x = 40;
        getX() { return this.#x + 2; }
    }

    function outerArgs() {
        const getArg0 = () => arguments[0];
        return getArg0(99);
    }

    function OuterNewTarget() {
        const f = () => new.target === OuterNewTarget;
        if (!new.target) return f();
        this.ok = f();
    }

    function testNestedCapture(x) {
        const inner = (y) => x + y;
        return inner(5);
    }

    function testWithEval(x) {
        try {
            return eval("10 + 6") + secret - 16 + x;
        } catch (e) {
            return (e instanceof TypeError ? secret + x : -1);
        }
    }

    let acc = 0;
    const b = new Box(1);
    for (let i = 0; i < 2000; ++i) {
        b.v = b.v + 1;
        acc += b.v + b.add(2);
    }
    const c = new Capture();
    const s = new Sub(3, 4);
    const sf = new SecretField();
    console.log("box", acc, "cap", c.read(), c.bump(5), "sub", s.label(),
                "priv", sf.getX(), "args", outerArgs(77),
                "nt", new OuterNewTarget().ok, OuterNewTarget(),
                "nested", testNestedCapture(11), "eval", testWithEval(1));
})();

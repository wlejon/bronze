// A Proxy with no `get` trap reads from its target with the proxy as the
// receiver (10.5.8 step 6): a getter's `this` is the proxy, and a built-in
// accessor that needs its own kind of object (a typed array's length, a Map's
// size, an ArrayBuffer's byteLength) refuses the proxy with a TypeError.

function t(name, fn) {
    let got;
    try { got = fn(); } catch (e) { got = 'throws ' + e.constructor.name; }
    console.log(name, got);
}

const u8 = new Uint8Array([1, 2, 3]);
const pu8 = new Proxy(u8, {});
t('u8 length', () => pu8.length);
t('u8 byteLength', () => pu8.byteLength);
t('u8 buffer', () => typeof pu8.buffer);
t('u8 element', () => pu8[1]);
t('u8 out of range', () => pu8[9]);
t('u8 toStringTag', () => pu8[Symbol.toStringTag]);
t('dataview byteLength', () => new Proxy(new DataView(new ArrayBuffer(4)), {}).byteLength);
t('arraybuffer byteLength', () => new Proxy(new ArrayBuffer(4), {}).byteLength);
t('map size', () => new Proxy(new Map([[1, 2]]), {}).size);
t('set size', () => new Proxy(new Set([1]), {}).size);

const o = { a: 1, get me() { return this; } };
const po = new Proxy(o, {});
t('getter this', () => po.me === po);
t('data property', () => po.a);
t('missing', () => po.nope);
class C { static get s() { return this; } }
const pc = new Proxy(C, {});
t('static getter this', () => pc.s === pc);
t('array length', () => new Proxy([1, 2], {}).length);
t('array method', () => new Proxy([3, 1, 2], {}).slice(1).join(','));
t('function name', () => new Proxy(function f() {}, {}).name);
t('string wrapper length', () => new Proxy(new String('abc'), {}).length);

// A proxy on another object's prototype chain: the read keeps the original receiver.
const base = { get who() { return this.tag; } };
const child = Object.create(new Proxy(base, {}));
child.tag = 'child';
t('chain receiver', () => child.who);
// Nested proxies: the outer one is the receiver all the way down.
const inner = new Proxy(o, {});
const outer = new Proxy(inner, {});
t('nested getter this', () => outer.me === outer);

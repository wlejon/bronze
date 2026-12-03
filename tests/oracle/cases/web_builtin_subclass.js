// `class X extends <web builtin>`: the instance is the builtin's (its slots,
// its methods work) with X's prototype, and the subclass's own fields land on
// it. A derived class's receiver has a root sized for the class's fields,
// which internal slots cannot use, so the builtin builds its instance over
// the default root of the subclass's prototype (builtin_web.cpp
// subclassShapeOr), or adopts that prototype (webSubclassable).
const cases = [
  ['Event', () => ['a', { bubbles: true }], (o) => o.type + ':' + o.bubbles],
  ['CustomEvent', () => ['b', { detail: 7 }], (o) => o.detail],
  ['EventTarget', () => [], (o) => typeof o.addEventListener],
  ['MessageEvent', () => ['message', { data: 5 }], (o) => o.data],
  ['AbortController', () => [], (o) => typeof o.signal],
  ['ReadableStream', () => [], (o) => typeof o.getReader],
  ['WritableStream', () => [], (o) => typeof o.getWriter],
  ['TransformStream', () => [], (o) => typeof o.readable],
  ['CompressionStream', () => ['gzip'], (o) => typeof o.writable],
  ['DecompressionStream', () => ['gzip'], (o) => typeof o.readable],
  ['Headers', () => [{ a: '1' }], (o) => o.get('a')],
  ['URL', () => ['https://x.test/p?q=1'], (o) => o.pathname],
  ['URLSearchParams', () => ['a=1'], (o) => o.get('a')],
  ['Blob', () => [['hi']], (o) => o.size],
  ['DOMException', () => ['m', 'AbortError'], (o) => o.name],
  ['TextEncoder', () => [], (o) => o.encoding],
];
for (const [name, args, check] of cases) {
  const Base = globalThis[name];
  const Sub = class extends Base {
    constructor(...a) { super(...a); this.f1 = 1; this.f2 = 2; this.f3 = 3; }
  };
  const o = new Sub(...args());
  console.log(name, o instanceof Sub, o instanceof Base,
              Object.getPrototypeOf(o) === Sub.prototype, String(check(o)), o.f3);
}

// A subclass of a subclass, and Reflect.construct with a different NewTarget.
class E1 extends Event {}
class E2 extends E1 { constructor(t) { super(t); this.k = 'k'; } }
const e2 = new E2('deep');
console.log('deep', e2 instanceof E2, e2 instanceof E1, e2 instanceof Event, e2.type, e2.k);
const r = Reflect.construct(Event, ['z'], E1);
console.log('reflect', r instanceof E1, r.type);

// The subclass instance is a real target and a real event.
class Bus extends EventTarget { constructor() { super(); this.count = 0; } }
const bus = new Bus();
let got = null;
bus.addEventListener('ping', (ev) => { got = ev; bus.count++; });
const ping = new E2('ping');
bus.dispatchEvent(ping);
console.log('dispatch', got === ping, ping.target === bus, bus.count);

// initEvent retypes an event that is not being dispatched and clears the
// flags a previous dispatch set.
const ie = new Event('a', { cancelable: true });
bus.addEventListener('a', (ev) => ev.preventDefault());
bus.dispatchEvent(ie);
const before = ie.defaultPrevented;
ie.initEvent('b', true, false);
console.log('initEvent', before, ie.type, ie.bubbles, ie.cancelable, ie.defaultPrevented, ie.target);

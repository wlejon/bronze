// 10.1.6.3, exhaustively: every descriptor over every property there may be, on
// objects of each kind, at a shape and at a table, open and closed.
const g1 = () => 1, g2 = () => 2, s1 = v => {}, s2 = v => {};
const names = new Map([[g1, 'g1'], [g2, 'g2'], [s1, 's1'], [s2, 's2']]);
const tri = [undefined, false, true];
const descs = [];
for (const e of tri) for (const c of tri) {
  const base = {}; if (e !== undefined) base.enumerable = e; if (c !== undefined) base.configurable = c;
  descs.push(base);
  for (const w of tri) for (const v of ['none', 1, 'a' + 'b'.repeat(1), -0]) {
    if (w === undefined && v === 'none') continue;
    const d = { ...base }; if (v !== 'none') d.value = v; if (w !== undefined) d.writable = w; descs.push(d);
  }
  for (const g of ['none', undefined, g1]) for (const s of ['none', s1, s2]) {
    if (g === 'none' && s === 'none') continue;
    const d = { ...base }; if (g !== 'none') d.get = g; if (s !== 'none') d.set = s; descs.push(d);
  }
}
const starts = [null];
for (const e of [false, true]) for (const c of [false, true]) {
  for (const w of [false, true]) for (const v of ['ab', 0]) starts.push({ value: v, writable: w, enumerable: e, configurable: c });
  for (const [g, s] of [[g1, s1], [g1, undefined], [undefined, s1]]) starts.push({ get: g, set: s, enumerable: e, configurable: c });
}
const say = v => Object.is(v, -0) ? '-0' : typeof v === 'function' ? names.get(v) : typeof v === 'string' ? `"${v}"` : String(v);
const showD = d => d === undefined ? 'none' : Object.keys(d).map(k => k[0] + ':' + say(d[k])).join(' ');
const S = Symbol('s');
const kinds = {
  plain: () => ({}), table: () => { const o = { a: 1, z: 2 }; delete o.a; return o }, array: () => [1, 2], fn: () => { 'use strict'; return function f() {} },
  arrow: () => () => 0, bare: () => Object.create(null), instance: () => new (class { })(), typed: () => new Uint8Array(2), map: () => new Map(),
  re: () => /x/, date: () => new Date(0), str: () => Object('q'), err: () => new Error('m'), proto: () => { const o = {}; Object.create(o); return o },
  args: () => (function () { return arguments })(1), proxy: () => new Proxy({}, {}), cls: () => class { }, gen: () => (function* () { })(), prom: () => Promise.resolve(),
};
const hash = (h, s) => { for (let i = 0; i < s.length; i++) h = Math.imul(h ^ s.charCodeAt(i), 16777619) >>> 0; return h };
const keys = {
  plain: ['x', S, '7', '__proto__'], table: ['x'], array: ['x', 'length', '0', '5'], fn: ['x', 'name', 'prototype'], arrow: ['length'],
  bare: ['x'], typed: ['x', '0', '2', '1.5'], map: ['x'], re: ['lastIndex'], str: ['0', 'length', 'x'], err: ['message'],
  proto: ['x', 'toString'], args: ['0'], proxy: ['x'], cls: ['prototype'], gen: ['x'],
};
for (const [kn, make] of Object.entries(kinds)) for (const key of keys[kn] ?? []) {
  let h = 2166136261, n = 0;
  for (const how of ['open', 'closed']) for (const st of starts) for (const d of descs) {
    const o = make(); if (st) { try { Object.defineProperty(o, key, st) } catch { continue } } if (how === 'closed') Object.preventExtensions(o);
    let r; try { r = Reflect.defineProperty(o, key, d) } catch (e) { r = e.name }
    let t = 'ok'; try { Object.defineProperty(o, key, d) } catch (e) { t = e.name }
    const line = `${how} [${showD(st ?? undefined)}] <- {${showD(d)}} = ${r} ${t} [${showD(Object.getOwnPropertyDescriptor(o, key))}] ${Object.getOwnPropertyNames(o).length} ${say(typeof key === 'symbol' ? 0 : o[key])}`;
    h = hash(h, line); n++;
  }
  console.log(kn, String(key), n, h.toString(16));
}

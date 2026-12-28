// A property key is its code units: names outside ASCII, a NUL and a lone surrogate, on every kind of object, own and inherited, by every question a program can ask.
const mk = { obj: () => ({}), fn: () => function () { }, arr: () => [], view: () => new Uint8Array(1), map: () => new Map, str: () => Object("s"), re: () => /a/, date: () => new Date, err: () => new Error("x"), dict: () => { const o = {}; for (let i = 0; i < 90; i++) o["m" + i] = i; return o; }, px: () => new Proxy({}, {}), cls: () => class { static é() { } }, froz: () => Object.create(Object.freeze({ é: 1, 漢: 2, "a\0b": 3 })) };
const keys = ["é", "漢", "a\0b", "\ud800", "ÿÿ", "ascii", "\0"];
const has = (o, k) => k in o, get = (o, k) => o[k], del = (o, k) => delete o[k];
const fresh = (s) => { let r = ""; for (let i = 0; i < s.length; i++) r += s[i]; return r; };
const t = (f) => { try { return JSON.stringify(f()) ?? "u"; } catch (e) { return e.name; } };
for (const n in mk) for (const k0 of keys) for (const k of [k0, fresh(k0)]) {
  const o = mk[n](), c = mk[n](); let s = n + " " + escape(k) + ":";
  s += t(() => has(o, k)); o[k] = 5; Object.setPrototypeOf(c, o);
  for (const q of [o, c]) s += " " + [t(() => has(q, k)), t(() => get(q, k)), t(() => Object.hasOwn(q, k)), t(() => q.hasOwnProperty(k)), t(() => Reflect.has(q, k)), t(() => Reflect.get(q, k)), t(() => Object.getOwnPropertyDescriptor(q, k)?.value), t(() => q.propertyIsEnumerable(k)), t(() => Object.keys(q).map(escape)), t(() => { const r = []; for (const z in q) if (z[0] !== "m") r.push(escape(z)); return r; }), t(() => ({ ...q })[k]), t(() => Object.entries(q).filter(e => e[0][0] != "m").length), t(() => q.é), t(() => q.漢), t(() => "é" in q), t(() => { const { [k]: z, ...rest } = q; return [z, Object.keys(rest).length]; })].join();
  s += t(() => del(o, k)) + t(() => has(o, k)) + t(() => { Object.defineProperty(o, k, { get() { return 9; }, configurable: true }); return [has(o, k), o[k], c[k], del(o, k), o[k]]; });
  console.log(s);
}
const js = JSON.parse('{"é":1,"漢":{"é":2},"a\\u0000b":3}'); console.log(js.é, js.漢.é, js["a\0b"], "é" in js, JSON.stringify(js));

// What a built-in defines on an object it makes is defined, not assigned: no setter or
// getter of a prototype has a say. And `length` of an empty String object is its own.
const t = (n, f) => { let r; try { r = f(); } catch (e) { r = e.constructor.name + ""; } console.log(n, r); };
const D = (o, k) => JSON.stringify(Object.getOwnPropertyDescriptor(o, k));
t("sp.length", () => String.prototype.length + " " + D(String.prototype, "length"));
t("has", () => "length" in String.prototype); t("own", () => Object.prototype.hasOwnProperty.call(String.prototype, "length"));
t("create", () => Object.create(String.prototype).length); t("in create", () => "length" in Object.create(String.prototype));
t("names", () => Object.getOwnPropertyNames(String.prototype).includes("length"));
t("empty", () => { const s = new String(""); return s.length + D(s, "length") + ("length" in s) + Object.getOwnPropertyNames(s); });
t("empty write", () => { "use strict"; new String("").length = 3; });
t("below empty", () => { "use strict"; const o = Object.create(new String("")); const a = o.length; o.length = 3; return a + "," + o.length; });
t("below xy", () => { const o = Object.create(new String("xy")); return o.length + o[1] + ("length" in o) + (1 in o); });
t("tostr", () => String.prototype.toString() === "" && Object.prototype.toString.call(String.prototype));
t("Number.prototype", () => Object.prototype.toString.call(Number.prototype) + Number.prototype.valueOf() + Object.prototype.toString.call(Boolean.prototype) + Boolean.prototype.valueOf());
t("Array.prototype", () => Array.isArray(Array.prototype) + " " + Array.prototype.length + Object.create(Array.prototype).length);
t("Function.prototype", () => typeof Function.prototype + Function.prototype.length + JSON.stringify(Function.prototype.name) + Object.create(Function.prototype).length + Function.prototype());
for (const C of [Error, TypeError, RangeError, AggregateError, SuppressedError]) for (const k of ["message", "cause", "errors", "error", "suppressed"]) t(C.name + " " + k, () => {
  class E extends C { } let sets = 0;
  Object.defineProperty(E.prototype, k, { get() { return "got"; }, set() { sets++; }, configurable: true });
  const mk = () => C === AggregateError ? new E([1], "m", { cause: 1 }) : C === SuppressedError ? new E(1, 2, "m") : new E("m", { cause: 1 });
  return sets + String(mk()[k]) + D(mk(), k);
});
t("frozen proto", () => { class E extends Error { } Object.defineProperty(E.prototype, "message", { value: "p", writable: false }); return new E("m").message; });
t("match", () => { const m = /(?<g>a)/d.exec("xa"); return D(m, "index") + D(m, "input").length + D(m, "groups") + Object.keys(m); });
t("fn proto", () => { function F() { } return D(F, "prototype"); });
t("entries", () => { class A extends Array { } Object.defineProperty(A.prototype, 0, { set() { throw 1; }, configurable: true }); return new A(5, 6)[0] + "," + A.of(7)[0] + "," + A.from([8])[0]; });

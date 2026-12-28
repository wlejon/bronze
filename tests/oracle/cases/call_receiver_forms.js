// The receiver of a call and of a template's tag (13.3.6.1, 13.3.11.1), through super, private names, optional chains and parentheses, which end a chain.
class A { m(...a) { return [this?.n, a.length]; } }
class B extends A { n = 4; #p(...a) { return [this.n, a.length]; }
 a() { return super.m`x`; } b() { return (super.m)(); } c() { return super["m"]?.(); } d() { return super.m?.(1); } e() { return super.zz?.(1); }
 f() { return this.m`a${1}b`; } g() { return this["m"]`a`; } h() { return (this.m)`a`; } i() { return (this?.m)(3); } j() { return this.#p`x`; } k() { return super["m"]`x`; } l() { return super.m(...[1, 2]); } m2() { return super["m"](...[1, 2]); } n2() { return super.m.call({ n: 9 }); } o() { return super.m?.(...[1]); } }
for (const k of "a b c d e f g h i j k l m2 n2 o".split(" ")) { let r; try { r = JSON.stringify(new B()[k]()); } catch (e) { r = e.name + e.message; } console.log(k, r); }
const t = (n, f) => { let r; try { r = JSON.stringify(f()); } catch (e) { r = e.name; } console.log(n, r); };
const o = { v: 1, m(...a) { return [this?.v, a.length]; }, in: { v: 2, m(...a) { return [this?.v, a.length]; } } }, u = undefined;
t(1, () => (o?.m)(1)); t(2, () => (o.in?.m)`a`); t(3, () => (u?.m)(1)); t(4, () => (u?.m)?.(1)); t(5, () => (u?.m).x?.y);
t(6, () => (u?.m)?.(1).z.y); t(7, () => (o?.["m"])(1, 2)); t(8, () => (o.q?.m)?.(1)); t(9, () => (o?.in.m)()); t(10, () => (o?.in).m());
t(11, () => ((o?.in).m)?.()); t(12, () => { let c = 0; const r = (u?.[c++])?.(c++); return [r ?? null, c]; }); t(13, () => (0, o.m)()); t(14, () => (0, o.m)`x`);
t(15, () => (o.m)?.(1)); t(16, () => o?.in?.m(1)); t(17, () => { let k = 0; const r = (o?.[(k++, "in")])?.m((k++, 1)); return [r, k]; });
t(18, () => delete (u?.a)); t(19, () => delete (o.in?.zz)); t(20, () => (u?.a.b).c); t(21, () => new (o?.m)()); t(22, () => typeof (u?.a)); t(23, () => o.m`a${1}${2}`);
t(24, () => { function f() { return this === undefined || this === globalThis; } return [f``, (f)``, [f][0]``]; }); t(25, () => { let x = [String.raw]; return [x[0]`\n${1}`, "ab".concat`c`, "abc".at`0`]; });

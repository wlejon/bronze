// Bindings and completions at the edges: a class's own name, what a derived
// constructor returns, a catch parameter's scope, the prototype of a generator.
const t=(n,f)=>{ let r; try { r=String(f()) } catch(e) { r=e.name+': '+(e.name==='Error'?e.message:'') } console.log(n, r) };
t('c1',()=>{ class C { constructor() { C = 42; } } new C(); return 'no' });
t('c2',()=>{ new (class C { constructor() { C = 42; } }); return 'no' });
t('c3',()=>{ class C { m() { C = 42; } } new C().m(); return 'no' });
t('c4',()=>{ new (class C { m() { C = 42; } }).m(); return 'no' });
t('c5',()=>{ class C { get x() { C = 42; } } new C().x; return 'no' });
t('c6',()=>{ (new (class C { get x() { C = 42; } })).x; return 'no' });
t('c7',()=>{ class C { set x(_) { C = 42; } } new C().x=15; return 'no' });
t('c8',()=>{ (new (class C { set x(_) { C = 42; } })).x=15; return 'no' });
t('d1',()=>{ class C extends class {} { constructor(){ super(); try { return 0 } catch(e) { return } } } new C(); return 'no' });
t('d2',()=>{ class C extends class {} { constructor(){ try { return 0 } catch(e) { super() } } } new C(); return 'no' });
t('d3',()=>{ class C extends class {} { constructor(){ try { return } catch(e) { super() } } } new C(); return 'no' });
t('d4',()=>{ class C extends class {} { constructor(){ try { return undefined } finally { super() } } } return typeof new C() });
t('d5',()=>{ class C extends class {} { constructor(){ super(); try { return 0 } finally { return } } } return typeof new C() });
t('h1',()=>{ let x=[1]; for (const x of [x]) {} return 'no' });
t('h2',()=>{ let x=[1]; for (const x of x) {} return 'no' });
t('h3',()=>{ let x={a:1}; for (let x in x) {} return 'no' });
t('h4',()=>{ let x=[()=>1]; for (let x of [()=>x]) { return typeof x } });
t('s1',()=>{ var p,b; let x='outside'; try { throw [] } catch([_=p=function(){return x}]) { b=function(){return x}; let x='inside'; } return p()+b() });
t('g1',()=>{ function* g(){} return g() instanceof g });
t('g2',()=>{ function* g(){} return Object.getPrototypeOf(g())===g.prototype });
t('g3',()=>{ function* g(){} const p={}; g.prototype=p; return Object.getPrototypeOf(g())===p });
t('g4',()=>{ function* g(){} g.prototype=null; const GP=Object.getPrototypeOf(function*(){}).prototype; return Object.getPrototypeOf(g())===GP });
t('g5',()=>{ function* g(){ yield 1 } g.prototype.foo=function(){ return this.next().value }; return g().foo() });
t('g6',()=>Object.prototype.toString.call((function*(){})()));
t('g7',()=>{ const o={*m(){yield 1}}; return o.m() instanceof o.m });
t('sy',()=>{ class S extends Symbol { constructor(){ super() } } new S; return 'no' });
// A closure's first generator, asked for its prototype late, or not at all.
const fresh = () => function* () { yield 1; };
t('f1', () => { const g = fresh(), a = g(); g.prototype.x = 5; return [a.x, a instanceof g, Object.getPrototypeOf(a) === g.prototype] });
t('f2', () => { const g = fresh(), a = g(), p = Object.getPrototypeOf(a); return [p === g.prototype, Object.getPrototypeOf(g()) === p, Object.getOwnPropertyNames(p).length] });
t('f3', () => { const g = fresh(), a = g(); a.own = 1; const b = g(); g.prototype.y = 2; return [a.own, a.y, b.y, Object.keys(a)] });
t('f4', () => { const g = fresh(), a = g(), o = { z: 3 }; Object.setPrototypeOf(a, o); g.prototype.z = 4; return [a.z, g().z, a instanceof g] });
t('f5', () => { const g = fresh(), a = g(), o = { z: 3 }; g.prototype = o; return [a.z, g().z, a instanceof g, g() instanceof g] });
t('f6', () => { const g = fresh(), a = g(); return [g.prototype.isPrototypeOf(a), a.next().value, a.__proto__ === g.prototype] });
t('f7', () => { const g = async function* () {}, a = g(); g.prototype.x = 6; return [a.x, a instanceof g] });
t('f8', () => { const g = function* self() { yield self; }, a = g(); return [a.next().value === g, a instanceof g] });

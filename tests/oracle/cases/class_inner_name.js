// 15.7.14: a class body reads the inner binding of the class's name, a constant
// that keeps the class when the outer name is assigned.
class C { m(){ return C } s(){ C = 1 } static f = () => C; static t(){ try { C = 2; return 'no' } catch(e){ return e.name+': '+e.message } } }
const k=C; console.log(k.t()); C = 5; console.log(C, new k().m()===k, k.f()===k);
const E = class D { m(){ return D } s(){ try { D = 1; return 'no'} catch(e){ return e.name } } }; console.log(new E().m()===E, new E().s());
{ let probe; class B extends (probe = () => B, Object) {} const b=B; B = 3; console.log(probe()===b); }
try { class X extends X {} } catch(e){ console.log(e.name, e.message) }
class G { static #p = 1; static r(){ return G.#p } } const g=G; G = null; console.log(g.r());
class H { [(() => { try { return H } catch(e) { return e.name } })()] = 1 } console.log(JSON.stringify(new H()));
let Z = class Y { static y = Y; static { try { Y = 1 } catch(e) { console.log('block', e.name) } } }; console.log(Z.y === Z);
const F = function f(){ 'use strict'; try { f = 1; return 'no' } catch(e){ return e.name } }; console.log(F());
const F2 = function f(){ f = 1; return typeof f }; console.log(F2());
class Q { static a = 1; static b(){ for (Q of [1]) ; } static c(){ [Q] = [1] } static d(){ Q++ } }
for (const n of ['b','c','d']) try { Q[n](); console.log('no') } catch(e){ console.log(n, e.name) }

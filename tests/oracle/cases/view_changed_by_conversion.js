// A typed array, a DataView or an Atomics operand whose conversion resizes or
// detaches the buffer, and the array members that call each element's own method.
const t=(f)=>{ try { return f() } catch(e){ return e.name } };
console.log([12.5, null, undefined, 'x', {toLocaleString(){return 'L'}}].toLocaleString());
console.log(t(()=>[Object.create(null)].toLocaleString()), t(()=>Array.prototype.toLocaleString.call({length:2,0:1,1:{toLocaleString(){return 7}}})));
console.log(new Float64Array([1.5,2]).toLocaleString(), t(()=>Int8Array.prototype.toLocaleString.call([1])));
{ const a=[1,2]; a.join=()=> 'own'; console.log(String(a), a+''); class A extends Array { join(){ return 'sub' } } console.log(String(A.of(1,2))); a.join=3; console.log(String(a)); }
const D=()=>{ const b=new ArrayBuffer(32,{maxByteLength:64}); const f=new Float64Array(b,0,4); f.set([1,2,3,4]); return [b,f] };
{ const [b,f]=D(); console.log(t(()=>f.fill({valueOf(){ b.resize(16); return 1 }}))); }
{ const [b]=D(); const f=new Float64Array(b); console.log(t(()=>f.fill({valueOf(){ b.resize(64); return 9 }}).join())); }
{ const [b]=D(); const f=new Float64Array(b); console.log(t(()=>f.filter(function(v,i){ if(i==0) b.resize(8); return true }).join())); }
{ const [b]=D(); const f=new Float64Array(b); console.log(t(()=>f.with(0,{valueOf(){ b.resize(16); return 7 }}).join())); }
{ const [b]=D(); const f=new Float64Array(b); console.log(t(()=>f.with(3,{valueOf(){ b.resize(16); return 7 }}).join())); }
{ const [b]=D(); const f=new Float64Array(b); console.log(t(()=>f.with(4,{valueOf(){ b.resize(64); return 7 }}).join())); }
{ const [b]=D(); const f=new Float64Array(b); console.log(t(()=>f.slice(0,{valueOf(){ b.resize(16); return 4 }}).join())); }
{ const [b,f]=D(); console.log(t(()=>f.slice(0,{valueOf(){ b.resize(16); return 4 }}).join())); }
{ const [b,f]=D(); console.log(f.lastIndexOf(1,undefined), f.lastIndexOf(2,undefined), f.lastIndexOf(4)); }
{ const e=new Int8Array(0); const bad={valueOf(){throw new Error('conv')}}; console.log(e.indexOf(0,bad), e.includes(0,bad), t(()=>e.join({toString(){throw new TypeError}}))); }
console.log(new Int8Array('3').length, new Int8Array(null).length, new Int8Array(true).length, t(()=>new Int8Array(Symbol())), t(()=>new Int8Array(3n)), new Int8Array(function(a,b){}).length, t(()=>new Int8Array('-1')));
{ const [b,f]=D(); b.resize(16); console.log(t(()=>new Float32Array(f))); }
{ const s=new SharedArrayBuffer(4,{maxByteLength:4}); console.log(s.growable, t(()=>s.grow(-1)), t(()=>s.grow(8)), t(()=>s.grow(4))); }
{ const b=new ArrayBuffer(4,{maxByteLength:8}); structuredClone(b,{transfer:[b]}); console.log(b.resizable, b.detached, b.maxByteLength); }
{ const [b]=D(); const i=new Int32Array(b,0,8); console.log(t(()=>Atomics.add(i,{valueOf(){b.resize(8);return 0}},1))); b.resize(32); console.log(t(()=>Atomics.store(i,0,{valueOf(){b.resize(8);return 0}})), t(()=>Atomics.add(i,0,1))); }
{ const i=new BigInt64Array(2); console.log(Atomics.store(i,0,{valueOf(){return 33n}}), Atomics.store(i,0,true), Atomics.notify(i,0)); }
{ const s=new Set(['a','b','c']); const o={size:3,has(v){ if(v==='a') s.delete('c'); return ['x','a','b'].includes(v)},*keys(){throw 1}}; console.log(s.isSubsetOf(o)); }
{ const u=new Uint8Array([1,2,3,4,5,6,7,8]); u.constructor={[Symbol.species]:function(n){ return new Uint8Array(u.buffer,2) }}; console.log(u.slice(1,4).join()); }
{ const [b,f]=D(); let r=[]; for (const k of [0,1]) r.push(t(()=>new Set([1,2,3]).isDisjointFrom(new Set([3])))); console.log(r); }

// Own-property rules the kinds with storage beside their shape have: an
// array's read-only `length` and every mutator over a guarded array, a typed
// array's seal, a String wrapper's characters, a prototype cycle.
"use strict";const t=(f)=>{try{return String(f())}catch(e){return e.name}};
const d=(o,k)=>JSON.stringify(Object.getOwnPropertyDescriptor(o,k));
const u=new Uint8Array(3);u.c=1;console.log(t(()=>Object.seal(u)),Object.isExtensible(u),t(()=>{u.zz=1}));
const v=new Uint8Array(3);console.log(t(()=>Object.freeze(v)),Object.isExtensible(v));
const a=[1,2];
console.log(t(()=>Object.defineProperty(a,"length",{writable:false}).length),d(a,"length"),t(()=>a.push(1)),t(()=>a.pop()),t(()=>a.shift()),t(()=>a.unshift(3)),t(()=>a.splice(0,1)),t(()=>{a.length=0}),t(()=>{a.length=2}),t(()=>{a[5]=1}),t(()=>{a[2]=1}),t(()=>{a["2"]=1}),JSON.stringify(a),t(()=>{a[0]=9}),a[0],t(()=>{a.x=1}),a.x,Reflect.set(a,2,1),Reflect.set(a,"length",1),Reflect.defineProperty(a,"length",{writable:true}),Reflect.defineProperty(a,2,{value:1}),Reflect.defineProperty(a,1,{value:7}),t(()=>delete a[0]),t(()=>{a[0]=4}),JSON.stringify(a));
const app=(x,i)=>{x[i]=i};const hot=[];for(let i=0;i<5000;i++)app(hot,i);const c=[0,1];Object.defineProperty(c,"length",{writable:false});console.log(t(()=>app(c,2)),c.length,t(()=>app(c,1)));
const pu=(x)=>x.push(1);for(let i=0;i<5000;i++)pu(hot);console.log(t(()=>pu(c)),c.length);
const e=[];Object.defineProperty(e,"length",{writable:false});Object.preventExtensions(e);console.log(Object.isFrozen(e),Object.isSealed(e));
const g=[1,2,3];Object.defineProperty(g,1,{value:2,configurable:false});console.log(t(()=>Object.defineProperty(g,"length",{value:0,writable:false})),g.length,d(g,"length"));
const h=[1];Object.defineProperty(h,"length",{value:5,writable:false});console.log(h.length,t(()=>{h[3]=1}),t(()=>{h[5]=1}),JSON.stringify(h),t(()=>h.sort().length),t(()=>h.reverse().length),t(()=>h.fill(0).length));
const s=Object("ab");console.log(t(()=>delete s[0]),t(()=>delete s.length),t(()=>delete s[5]),Reflect.defineProperty(s,0,{value:"a"}),Reflect.defineProperty(s,0,{value:"b"}),Reflect.defineProperty(s,"length",{value:2}),Reflect.defineProperty(s,"length",{writable:true}),Reflect.defineProperty(s,5,{value:1}));
const p1={},p2=[],p3=()=>1;Object.setPrototypeOf(p2,p1);Object.setPrototypeOf(p3,p2);console.log(t(()=>Object.setPrototypeOf(p1,p3)),t(()=>Object.setPrototypeOf(p2,p3)));
const m=[3,1,2];m.tag=1;Object.defineProperty(m,"length",{writable:false});const n=m.concat([1]);n.push(1);console.log(n.length,m.slice().push(1),t(()=>m.push()),t(()=>[...m].push(1)));
const S=(x)=>{const o=[];for(let i=0;i<x.length;i++)o.push(i in x?x[i]:"_");return o.join()+"|"+x.length};
const kinds={frozen:Object.freeze,sealed:Object.seal,pe:Object.preventExtensions,len:(q)=>Object.defineProperty(q,"length",{writable:false}),ex:(q)=>Object.defineProperty(q,1,{value:8,configurable:false,writable:true,enumerable:true}),ro:(q)=>Object.defineProperty(q,1,{value:8,configurable:true,writable:false,enumerable:true}),acc:(q)=>Object.defineProperty(q,1,{get(){return 5},configurable:true}),named:(q)=>{q.zz=1}};
const ops={push:(q)=>q.push(1),push0:(q)=>q.push(),pop:(q)=>q.pop(),shift:(q)=>q.shift(),unshift:(q)=>q.unshift(9),unshift0:(q)=>q.unshift(),spliceG:(q)=>q.splice(0,1,7,8),spliceS:(q)=>q.splice(0,2,7),spliceE:(q)=>q.splice(0,1,7),splice0:(q)=>q.splice(0,0),rev:(q)=>q.reverse(),sort:(q)=>q.sort(),fill:(q)=>q.fill(4),cw:(q)=>q.copyWithin(0,1),len:(q)=>{q.length=1},same:(q)=>{q.length=q.length},neg:(q)=>{q.length=-1}};
for(const [kn,kf] of Object.entries(kinds))for(const base of [()=>[],()=>[3],()=>[3,1,2],()=>[3,,1],()=>[,3]])for(const [on,of] of Object.entries(ops)){if(kn==="frozen"&&on==="sort"&&base().length===1)continue;const q=base();kf(q);const r=t(()=>JSON.stringify(of(q)));console.log(kn,S(base()),on,r,S(q));}

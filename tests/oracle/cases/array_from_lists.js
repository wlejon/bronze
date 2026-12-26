// %TypedArray%.from takes its whole list before it converts or calls anything,
// and an array-like is asked for every index, whoever comes to hold one.
const go=(n,f)=>{let r;try{r=f();r=r&&r.length!==undefined?r.constructor.name+"["+Array.from(r,v=>Object.is(v,-0)?"-0":String(v)).join()+"]":String(r);}catch(e){r=e.name;}console.log(n,r);};
go("map changes the array",()=>{const a=[1,2,3];return Float32Array.from(a,(v,i)=>{if(i===0)a[2]=9;return v;});});
go("map shortens the array",()=>{const a=[1,2,3];return Float32Array.from(a,(v,i)=>{if(i===0)a.length=1;return v;});});
go("map changes the view",()=>{const a=new Int8Array([1,2,3]);return Float32Array.from(a,(v,i)=>{if(i===0)a[2]=9;return v;});});
go("valueOf changes the array",()=>{const a=[1,{valueOf(){a[2]=9;return 2;}},3];return Float64Array.from(a);});
go("what map is given",()=>Float32Array.from([5],(...a)=>a.length));
go("map's this",()=>Float32Array.from([5],function(){"use strict";return this===undefined?1:2;}));
go("holes",()=>Float32Array.from([1,,3]));
go("strings",()=>Int16Array.from(["7","x",null,true]));
go("narrowed",()=>Uint8Array.from(new Float64Array([1.9,-1,300,NaN])));
go("clamped",()=>Uint8ClampedArray.from([1.5,2.5,-4,999]));
go("half and minus nought",()=>Float64Array.from(new Float32Array([0.1,-0])));
go("big from number",()=>BigInt64Array.from([1]));
go("big from number view",()=>BigInt64Array.from(new Int8Array([1])));
go("number from big view",()=>Int8Array.from(new BigInt64Array([1n])));
go("big from big view",()=>BigUint64Array.from(new BigInt64Array([-1n])));
go("empty big from number view",()=>BigInt64Array.from(new Int8Array(0)));
class V extends Float32Array{};go("subclass",()=>V.from(new Int8Array([1,2])));go("subclass of array",()=>V.from([1,2.5]));
class T extends Float32Array{constructor(n){throw new RangeError("no");}}go("constructor throws",()=>T.from([1]));go("constructor throws, view",()=>T.from(new Int8Array(2)));
const shared=new Float32Array([1,2,3,4,5]);class S extends Float32Array{constructor(n){super(shared.buffer,4,4);}}
go("constructor hands out the source's memory",()=>S.from(shared.subarray(0,4)));
go("set",()=>Int32Array.from(new Set([3,1,3])));go("string",()=>Uint8Array.from("123"));go("like an array",()=>Uint8Array.from({length:2,0:4,1:5},v=>v*2));
{const a=[1,2,3];a[Symbol.iterator]=function*(){yield 8;};go("an array's own iterator",()=>Float32Array.from(a));go("same, constructed",()=>new Float32Array(a));}
{const a=new Int8Array([1,2]);a[Symbol.iterator]=function*(){yield 8;};go("a view's own iterator",()=>Float32Array.from(a));}
go("of",()=>Float32Array.of(1,"2",3.5));
{const a=[];for(let i=0;i<2000;i++)a.push(i*0.5);go("long",()=>[Float32Array.from(a).reduce((x,y)=>x+y),Int32Array.from(a).reduce((x,y)=>x+y)]);}
const all=(x)=>JSON.stringify(x,(k,v)=>v===undefined?"undefined":v);
{const o={length:5};console.log(all(Array.from(o,(v,i)=>{if(i===1)o[3]="late";return v;})));}
{const o={length:4,2:"own"};console.log(all(Array.from(o)),all(Array.from(o,(v,i)=>[v,i])));}
{const o={length:4,get 1(){return "got";}};console.log(all(Array.from(o)));}
{const o={length:3};console.log(all(Array.from(o,(v,i)=>{if(i===0)Object.defineProperty(o,"2",{get(){return "defined";}});return v;})));}
{const o=Object.create({1:"inherited"});o.length=3;console.log(all(Array.from(o)));}
{const o=Object.create(new Proxy({},{get(t,k){return typeof k==="symbol"?undefined:"p"+k;}}));Object.defineProperty(o,"length",{value:2});console.log(all(Array.from(o)));}
{const o=new String("abc");o[Symbol.iterator]=undefined;console.log(all(Array.from(o)));}
{const o={length:3};console.log(all(Array.from(o,(v,i)=>{if(i===0)Object.setPrototypeOf(o,{2:"new parent"});return v;})));}
{const o={length:3};console.log(all(Array.from(o,(v,i)=>{if(i===0)Object.prototype[1]="everyone";return v;})));delete Object.prototype[1];}
{const o={length:3,"01":"no","-1":"no","1.5":"no"};console.log(all(Array.from(o)));}
console.log(all(Math.max.apply(null,{length:2,0:3,1:4})),all(Reflect.apply(Array.of,null,{length:2})));

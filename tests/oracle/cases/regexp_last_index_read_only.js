// A `lastIndex` made read-only refuses every spelling of the write.
'use strict'; const r=/./g; Object.defineProperty(r,'lastIndex',{writable:false}); const k=['last','Index'].join('');
for (const f of [()=>{r[k]=4},()=>{r.lastIndex=4},()=>{r[k]=0},()=>{delete r[k]}]) { try { f(); console.log('no', r.lastIndex) } catch(e) { console.log(e.name) } }
class S extends RegExp {}; const s=new S('.','g'); Object.defineProperty(s,'lastIndex',{writable:false}); try { s[k]=4; console.log('no') } catch(e) { console.log(e.name) }

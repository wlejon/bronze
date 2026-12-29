// oracle: run only
// Line continuations, `/` after a function expression, a bare `yield` in a
// template, several labels on one loop, words that are names in a script, and
// the completion values of statements.
const t=(s)=>{ try { return String((0,eval)(s)) } catch(e){ return e.name } };
for (const s of ["'a\\\u2028b'","'a\\\u2029b'","`a\\\u2028b`","String.raw`a\\\u2028b`","'a\u2028b'.length","(function(){return 1} / 2)","({} / 2)","isNaN(function(){} / function(){return 1})",
 "function* g(){ return `1${yield}3` } g().next(); 1","function* g2(){ return [yield, yield] } 2","function* g3(){ return {a: yield} } 3","function* g4(){ (yield) ? yield : yield } 4","function* g5(){ yield\n/1/g } 5","function*g6(){ yield /1/g } 6",
 "a: b: for (var i=0;i<3;i++) { continue a } i","a: b: c: for (var i=0;i<3;i++) { continue b } i","a: { b: for (var i=0;i<3;i++) { continue a } } i","if (false) { L: let\n{} } 7","var let; let = 8; let","var o={let:1}; let\no",
 "var await; await = 9; await","var await=1; (function(){ return await })()","async function f(){ var await }","var {await:zz}={await:3}; zz","await: 5","var yield=3; yield","l\\u0065t = 4; let","L: let\nx","do ; while(0) 5","var x\\u{61}=5; xa","x\u{102A7}=1","var \u{20000}=6; \u{20000}","var \\u{20000}=7; \\u{20000}","var a\\u200c=1;a\\u200c",
 "with({}) label: function g(){}","x = 5\n++\ny","var a=1;a\n/1/g","a++ / 2","a\n++\na", "1; with({}) { }","2; with({}) { 3; }","1; do { 2; with({}) { 3; break; } 4; } while (false);","1; if (false) {}","3; switch(1){ case 1: }","4; try { } finally { }","5; L: { 6; break L }","1; var x=2","1; function zz(){}","1; class ZZ{}","1;;;;","1; do { } while(false)","1; do { 2; break } while(false)","1; for (var i of [1,2]) { i; if (i==2) break; }"]) console.log(JSON.stringify(s), t(s));

// A sticky search, a split's limit, a species matcher, a RegExp whose method is
// undefined, and the digits of a Number that rounds up to a power of ten.
console.log((9.999999999999999e-22).toPrecision(16),(1e21).toPrecision(16),(1.25).toPrecision(2),(1.45).toPrecision(2),(0.000001).toPrecision(1),(123.456).toPrecision(4),(5e-324).toPrecision(3), (1.5e300).toPrecision(5));
{ const r=/./g; Object.defineProperty(r,Symbol.replace,{value:undefined}); console.log('aa /./g /./g aa'.replaceAll(r,'z')); Object.defineProperty(r,Symbol.split,{value:undefined}); console.log('a/./gb'.split(r)); }
console.log(/a/y[Symbol.search]('ba'), 'ba'.search(/a/y), 'ab'.search(/a/y), /./[Symbol.split]('abc',-23), 'abc'.split('',-1), 'abc'.split('b',4294967297), 'abc'.split('',NaN));
{ let gets=0; const c={valueOf(){gets++; return 0}}; const r=/./; r.lastIndex=c; r.exec('abc'); console.log(gets, r.lastIndex===c); }
{ const re=/\d/u; let n=0,a; re.constructor={[Symbol.species]:function(){ n++; a=[...arguments]; return /\w/g }}; const it=re[Symbol.matchAll]('a*b'); console.log(n,a.length,a[0]===re,a[1], [...it].length); }

// A keyword after a dot is a property's name: a slash after it divides.
const o = { in: 12, of: 6, return: 8, typeof: 4, if: (x) => x * 10, await: 9, delete: { in: 30 } };
console.log(o.in / o.of, o.return / 2 / 2, o.typeof / 4);
console.log(o.if(3) / 5 / 2, o?.in / 3, o.await / 3, o.delete.in / 10);
console.log(o ? o.in / o.of : 1);
const t = `${o.in / 4}` + `/x/`;
console.log(t, 'a/b'.split(/\//).length, [/=/.test('=')][0]);
if (o.in) /x/.test('x') && console.log('a regex after a condition');

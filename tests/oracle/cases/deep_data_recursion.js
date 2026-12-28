// oracle: run only
// Data nested deeper than the stack is a RangeError where the runtime walks it
// by recursion, never the end of the process.
let deep = [];
for (let i = 0; i < 200000; i++) deep = [deep];
let proxies = {};
for (let i = 0; i < 200000; i++) proxies = new Proxy(proxies, {});
const loop = [];
loop.push(loop);

function name(f) {
  try {
    f();
    return 'finished';
  } catch (e) {
    return e.name;
  }
}

console.log('flat', name(() => loop.flat(Infinity)));
console.log('String', name(() => String(deep)));
console.log('stringify', name(() => JSON.stringify(deep)));
console.log('get', name(() => proxies.x));
console.log('has', name(() => 'x' in proxies));
console.log('set', name(() => { proxies.x = 1; }));
console.log('keys', name(() => Object.keys(proxies)));

// The process goes on.
console.log([1, [2, [3]]].flat(Infinity).join());

// A long chain of operators is a program like any other.
console.log(eval('1' + '+1'.repeat(1200)), eval('[' + '1+1,'.repeat(5000) + ']').length);

// What an array inherits under a symbol, read once Symbol.iterator has been
// read off one (which is answered without a call from then on).
const read = (a, k) => a[k];
console.log(typeof read([], Symbol.iterator), [...[1, 2]].length);

const onArray = Symbol("on array"), onObject = Symbol("on object"), nowhere = Symbol("nowhere");
Array.prototype[onArray] = "array's";
Object.prototype[onObject] = "object's";
console.log([][onArray], [1][onObject], [][nowhere]);
console.log(read([], onArray), read([3], onObject), read([], nowhere));
delete Array.prototype[onArray];
console.log([][onArray], read([], onArray));
console.log([][Symbol.iterator] === Array.prototype.values, read([], Symbol.toStringTag));

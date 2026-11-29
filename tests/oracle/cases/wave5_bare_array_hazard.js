// Ensure Object.create({ 0: ... }) trips the non-bare array hazard
// without disabling bare array element reads/writes/push/pop or breaking
// custom-prototype arrays reading through holes.
const indexedProto = Object.create({ 0: 'proto0', 1: 'proto1' });
console.log('proto', indexedProto[0], indexedProto[1]);

function sumAndPush(arr, n) {
  let sum = 0;
  for (let i = 0; i < arr.length; ++i) {
    sum += arr[i];
  }
  const tmp = [];
  for (let i = 0; i < n; ++i) tmp.push(i * 2);
  let last = tmp.pop();
  return sum + tmp[0] + last;
}

const data = [10, 20, 30, 40];
let acc = 0;
for (let k = 0; k < 150; ++k) {
  acc += sumAndPush(data, 4);
}
console.log('bare', acc);

// Sparse bare array with hole still reads undefined (not indexedProto[0]).
const sparse = new Array(3);
sparse[2] = 99;
console.log('sparse', sparse[0], sparse[1], sparse[2]);

// Custom-prototype array MUST still see inherited index property on hole.
class SubArr extends Array {}
SubArr.prototype[0] = 'sub0';
function readFirst(a) {
  return a[0] + ':' + a[1];
}
const sub = new SubArr(2);
sub[1] = 'own1';
for (let k = 0; k < 50; ++k) {
  if (k === 49) console.log('sub', readFirst(sub));
}

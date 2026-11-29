function sumRev(arr) {
  let s = 0;
  for (let i = arr.length - 1; i >= 0; i--) {
    s += arr[i];
  }
  return s;
}

function collectRev(arr, out) {
  for (let i = arr.length - 1; i >= 0; i--) {
    out.push(arr[i].v);
  }
  return out.length;
}

function fillInc(arr) {
  for (let i = 0; i < arr.length; i++) {
    arr[i] = i * 2 + 1;
  }
  return sumRev(arr);
}

function firstElem(arr) {
  return arr[0];
}

let numTotal = 0;
let objTotal = 0;
let writeTotal = 0;
for (let k = 0; k < 500; k++) {
  numTotal += sumRev([1, 2, 3]);
  numTotal += sumRev([]);
  const shrunk = [10, 20];
  shrunk.length = 0;
  numTotal += sumRev(shrunk);

  const out = [];
  objTotal += collectRev([{ v: 3 }, { v: 4 }], out);
  objTotal += collectRev([], out);
  const oShrunk = [{ v: 9 }];
  oShrunk.length = 0;
  objTotal += collectRev(oShrunk, out);

  writeTotal += fillInc([0, 0, 0]);
  writeTotal += fillInc([]);
  const wShrunk = [1];
  wShrunk.length = 0;
  writeTotal += fillInc(wShrunk);
}

console.log(numTotal, objTotal, writeTotal);
console.log(firstElem([42]), firstElem([]), firstElem([99]));

class SubArr extends Array {}
Object.defineProperty(SubArr.prototype, 0, {
  get() { return 77; },
  configurable: true,
});
const subEmpty = new SubArr();
const subHole = new SubArr(1);
console.log(sumRev([1, 2]), sumRev([]), sumRev(subEmpty), firstElem([5]), firstElem([]), firstElem(subEmpty), firstElem(subHole));
delete SubArr.prototype[0];

let count = 0;
export function log(...what) {
  console.log(++count, ...what);
}

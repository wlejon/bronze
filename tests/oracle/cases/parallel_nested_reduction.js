function mandelbrot(size, maxIter) {
  let count = 0;
  const invSize = 2.0 / size;
  for (let y = 0; y < size; y++) {
    const ci = y * invSize - 1.0;
    for (let x = 0; x < size; x++) {
      const cr = x * invSize - 1.5;
      let zr = 0.0, zi = 0.0;
      let iter = 0;
      while (iter < maxIter) {
        const zr2 = zr * zr;
        const zi2 = zi * zi;
        if (zr2 + zi2 > 4.0) break;
        zi = 2.0 * zr * zi + ci;
        zr = zr2 - zi2 + cr;
        iter++;
      }
      count += iter;
    }
  }
  return count;
}

// Nested integer sum whose total can exceed INT32_MAX (must fall back to slow
// path and deopt cleanly to exact IEEE-754 double when overflow is possible).
function sumGrid(w, h, stepLimit, init) {
  let total = init;
  for (let y = 0; y < h; y++) {
    for (let x = 0; x < w; x++) {
      let k = 0;
      while (k < stepLimit) k++;
      total += k;
    }
  }
  return total;
}

console.log("mb_200_50:" + mandelbrot(200, 50));
console.log("mb_0_50:" + mandelbrot(0, 50));
console.log("mb_50_0:" + mandelbrot(50, 0));
console.log("mb_neg:" + mandelbrot(-4, 10));
console.log("grid_fit:" + sumGrid(100, 100, 50, 0));
// Overflow case: 100 * 100 * 50 = 500000; starting near INT32_MAX overflows i32!
console.log("grid_ovf_init:" + sumGrid(100, 100, 50, 2147400000));
// Overflow case: 1000 * 1000 * 3000 = 3,000,000,000 > INT32_MAX (keep runtime tiny with early break)
function sumLarge(w, h, maxK) {
  let total = 2147480000;
  for (let y = 0; y < h; y++) {
    for (let x = 0; x < w; x++) {
      let k = 0;
      while (k < maxK) k++;
      total += k;
    }
  }
  return total;
}
console.log("grid_ovf_big:" + sumLarge(64, 64, 10));

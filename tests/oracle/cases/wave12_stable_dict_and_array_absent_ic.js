function makeDictVisitor() {
  const o = {};
  for (let i = 0; i < 40; i++) o["k" + i] = i + 1;
  delete o.k5;
  o.enter = () => 7;
  o.exit = () => 11;
  return o;
}

function readVisitorHot(v) {
  let acc = 0;
  for (let i = 0; i < 500; i++) {
    if (v.noScope) acc += 100;
    if (v.denylist) acc += 200;
    if (v.shouldSkip) acc += 300;
    if (v.enter) acc += v.enter();
    if (v.exit) acc += v.exit();
    acc += (v.k0 || 0) + (v.k12 || 0) + (v.k5 || 0);
  }
  return acc;
}

const out = [];
const v = makeDictVisitor();
out.push(readVisitorHot(v));

// Mutate dictionary past > 8 reshapes while reading in hot loop.
for (let step = 0; step < 12; step++) {
  if (step === 0) v.noScope = true;
  else if (step === 1) delete v.noScope;
  else if (step === 2) v.denylist = true;
  else if (step === 3) {
    Object.defineProperty(v, "k12", {
      get() { return 50 + step; },
      configurable: true,
    });
  } else if (step === 4) {
    Object.setPrototypeOf(v, { shouldSkip: true });
  } else {
    const key = "dyn_" + step;
    v[key] = step;
    out.push(readVisitorHot(v));
    delete v[key];
  }
  out.push(readVisitorHot(v));
}

// Bare-array absent IC test alongside strings and objects.
function readTypeHot(items) {
  let acc = 0;
  for (let r = 0; r < 200; r++) {
    for (let i = 0; i < items.length; i++) {
      const t = items[i].type;
      acc += t === undefined ? 1 : (t | 0);
    }
  }
  return acc;
}

const arrA = [1, 2, 3];
const arrB = [4, 5];
const mix = [arrA, arrB, { type: 5 }, "abc"];
out.push(readTypeHot(mix));

arrB.type = 9;
out.push(readTypeHot(mix));

Array.prototype.type = 3;
out.push(readTypeHot(mix));
delete Array.prototype.type;
out.push(readTypeHot(mix));

Object.prototype.type = 4;
out.push(readTypeHot(mix));
delete Object.prototype.type;
out.push(readTypeHot(mix));

console.log(out.join(","));

class AstPath {
  constructor(node) {
    this.stack = [node];
  }
  getNode() {
    return this.stack[this.stack.length - 1];
  }
  call(cb, ...names) {
    const prevLen = this.stack.length;
    let cur = this.getNode();
    for (let i = 0; i < names.length; i++) {
      cur = cur[names[i]];
      this.stack.push(cur);
    }
    const res = cb(this);
    this.stack.length = prevLen;
    return res;
  }
  each(cb, ...names) {
    return this.call((p) => {
      const arr = p.getNode();
      let acc = 0;
      for (let i = 0; i < arr.length; i++) {
        p.stack.push(arr[i]);
        acc += cb(p, i);
        p.stack.pop();
      }
      return acc;
    }, ...names);
  }
}

function sumRest(a = 10, b = 20, ...rest) {
  let s = a + b;
  for (let i = 0; i < rest.length; i++) s += rest[i];
  return s;
}

const tree = {
  body: [
    { left: { val: 3 }, right: { val: 4 } },
    { left: { val: 5 }, right: { val: 6 } },
  ],
};

function run(iters) {
  const path = new AstPath(tree);
  let total = 0;
  for (let i = 0; i < iters; i++) {
    total += path.each((p) => {
      return p.call((q) => q.getNode().val, "left") +
             p.call((q) => q.getNode().val, "right");
    }, "body");
    if ((i & 3) === 0) total += sumRest();
    else if ((i & 3) === 1) total += sumRest(1);
    else if ((i & 3) === 2) total += sumRest(1, 2, 3, 4, 5, 6);
    else total += sumRest(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
  }
  return total;
}

console.log(run(3000));

function expandToProperty(proto, prop, backing) {
  Object.defineProperty(proto, prop, {
    get() {
      return this[backing];
    },
    set(v) {
      this[backing] = v;
    },
    configurable: true,
  });
}

class Node {
  constructor(x, y) {
    this._x = x;
    this._y = y;
  }
}
expandToProperty(Node.prototype, "pos", "_x");
expandToProperty(Node.prototype, "rot", "_y");

class SubNode extends Node {
  constructor(x, y, z) {
    super(x, y);
    this._z = z;
  }
}

function sumNodes(arr) {
  let acc = 0;
  for (let i = 0; i < arr.length; i++) {
    const n = arr[i];
    acc += n.pos + n.rot;
    n.pos = n.pos + 1;
    // Allocate garbage to force minor/major GC while MemberCell[2] holds closures
    if ((i & 31) === 0) {
      const tmp = { a: i, b: [i, i + 1, i + 2, i + 3] };
      acc += tmp.a & 1;
    }
  }
  return acc;
}

const nodes = [];
for (let i = 0; i < 200; i++) {
  nodes.push((i & 1) === 0 ? new Node(i, i * 2) : new SubNode(i, i * 3, i));
}

let res = 0;
for (let r = 0; r < 25; r++) res += sumNodes(nodes);

// Override one accessor on prototype -> cell invalidation
Object.defineProperty(Node.prototype, "pos", {
  get() {
    return this._z !== undefined ? this._z : this._x;
  },
  set(v) {
    this._x = v;
  },
  configurable: true,
});
res += sumNodes(nodes);
console.log(res);

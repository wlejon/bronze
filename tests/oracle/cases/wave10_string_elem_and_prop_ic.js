function readType(doc) {
  return doc.type;
}

class D0 { constructor() { this.type = "a"; this.a = 1; } }
class D1 { constructor() { this.type = "b"; this.b = 2; } }
class D2 { constructor() { this.type = "c"; this.c = 3; } }
class D3 { constructor() { this.type = "d"; this.d = 4; } }
class D4 { constructor() { this.type = "e"; this.e = 5; } }
class D5 { constructor() { this.type = "f"; this.f = 6; } }

function testStringsAndPoly(iters) {
  const docs = ["hello", new D0(), new D1(), new D2(), new D3(), new D4(), new D5()];
  const ascii = "abcdefghijklmnopqrstuvwxyz0123456789";
  let view = "prefix_";
  for (let i = 0; i < 40; i++) view += "0123456789";
  const u16 = "αβγ😀xyz";

  let typeHits = 0;
  let charSum = 0;
  let methodLen = 0;
  for (let i = 0; i < iters; i++) {
    const d = docs[i % docs.length];
    const t = readType(d);
    if (t !== undefined) typeHits++;
    const idx = i % ascii.length;
    charSum += ascii[idx].charCodeAt(0);
    if (ascii[-1] !== undefined || ascii[999] !== undefined || ascii[1.5] !== undefined) {
      throw new Error("bad oob");
    }
    charSum += ascii[-0].charCodeAt(0);
    charSum += view[i % view.length].charCodeAt(0);
    charSum += u16[i % u16.length].charCodeAt(0);
    if (i === 1000) {
      methodLen += ascii.slice(2, 5).length;
    }
  }

  // Prototype mutation must invalidate cached absent read
  String.prototype.type = "str-proto-type";
  const afterMutate = readType("hello");
  delete String.prototype.type;
  const afterDelete = readType("hello");
  return [typeHits, charSum, methodLen, afterMutate, String(afterDelete)].join(":");
}

console.log(testStringsAndPoly(3000));

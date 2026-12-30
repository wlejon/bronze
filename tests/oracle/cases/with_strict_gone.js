// A property of a `with` object that goes between being found and being read or
// written is a ReferenceError in strict code (9.1.1.2.5, 9.1.1.2.6), and not
// one in code that is not strict.
function strict(o, how) {
  with (o) {
    return (function () {
      "use strict";
      try {
        return how === 0 ? x : how === 1 ? (x = (delete o.x, 5)) : how === 2 ? (x += 1) : x++;
      } catch (e) {
        return e.name;
      }
    })();
  }
}
const goes = () => ({ get x() { delete this.x; return 2; }, set x(v) {} });
console.log(strict({ x: 1 }, 0), strict({ x: 1 }, 2), strict({ x: 1 }, 3));
console.log(strict({ x: 1 }, 1), strict(goes(), 0), strict(goes(), 2), strict(goes(), 3));

// The value is worked out once, before the property is asked for again.
let order = "";
const t = { x: 1 };
with (t) {
  (function () {
    "use strict";
    x += { valueOf() { order += "v"; return 4; } };
  })();
}
console.log(t.x, order);

const s = goes();
with (s) {
  x += 1;
}
console.log(s.x);

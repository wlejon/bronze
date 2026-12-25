// Functions named by a computed key, `delete` of a plain name in sloppy code,
// what an array inherits under a symbol, and a computed write of lastIndex.
const key = "made" + 1;
const symbol = Symbol("tagged");
const other = function () {};
const o = {
  [key]: class {},
  [symbol]: () => 1,
  [key + "f"]: function () {},
  [key + "own"]: function own() {},
  [key + "other"]: other,
  [key + "m"]() {},
  [1 + 1]: () => 2,
};
console.log(o[key].name, o[symbol].name, o[key + "f"].name, o[key + "own"].name);
console.log(o[key + "other"].name, o[key + "m"].name, o[2].name);

globalThis.loose = 1;
function local(parameter) {
  var inner = 2;
  return [delete parameter, delete inner, delete local, parameter, inner].join();
}
console.log(delete loose, typeof loose, delete neverThere, local(3));

const mark = Symbol("mark");
Array.prototype[mark] = "inherited";
class Sub extends Array {}
const bare = [];
console.log([][mark], new Sub()[mark], bare[Symbol("none")]);
bare[mark] = "own";
console.log(bare[mark], [][mark]);
delete Array.prototype[mark];

const re = /a/g;
const name = ["last", "Index"].join("");
re[name] = 2;
console.log(re.lastIndex, re.exec("aaaa").index, Object.keys(re).length);
Object.freeze(re);
re[name] = 0;
console.log(re.lastIndex);

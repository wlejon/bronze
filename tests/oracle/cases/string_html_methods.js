// String.prototype's HTML methods (ECMA-262 B.2.2.2 to B.2.2.14).
const s = "x<y";
const plain = ["big", "blink", "bold", "fixed", "italics", "small", "strike", "sub", "sup"];
for (const name of plain) console.log(name, s[name](), s[name].length, s[name].name);
for (const name of ["anchor", "fontcolor", "fontsize", "link"]) {
  console.log(name, s[name]('a"b"'), s[name](), s[name].length);
}
console.log(String.prototype.bold.call(12), String.prototype.link.call(true, 3));
try {
  String.prototype.sup.call(null);
} catch (e) {
  console.log(e.name);
}

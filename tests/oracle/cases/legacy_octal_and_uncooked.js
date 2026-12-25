// What sloppy code may write and strict code may not: octal escapes in strings
// (B.1.2) and octal numbers (B.1.1), as old colour libraries have them.
const codes = (s) => Array.from(s, (c) => c.codePointAt(0)).join();
console.log(codes("\033[1m"), codes("\1"), codes("\0"), codes("\08"), codes("\377"), codes("\400"));
console.log(codes("\12\012\0012"), codes('\8\9'), codes("a\7b"));
console.log(017, 010 + 1, 08, 09.5, 019, 00, -0777);
console.log({ 010: "eight" }[8], { "\101": 1 }.A);

// A tagged template takes any escape: the text as written is always there, and
// the cooked one is undefined where the escape means nothing (13.2.8.4).
console.log(String.raw`C:\users\x\08${1}\unknown`);
function parts(strings, ...values) {
  return strings.map((s) => (s === undefined ? "undefined" : JSON.stringify(s))).join() + "|" +
    strings.raw.join() + "|" + values.join();
}
console.log(parts`\u{110000}${1}ok\n${2}\xg`);
console.log(parts`\101`, parts`\0`);

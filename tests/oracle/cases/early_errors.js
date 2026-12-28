// oracle: run only
// Programs that are errors before they run, and close neighbours that are not.
// Each is given to an indirect eval, so it is parsed as a script.
const isError = (src) => {
  try {
    (0, eval)(`(function () {}); if (false) { ${src} }`);
    return "ok";
  } catch (e) {
    return e instanceof SyntaxError ? "SyntaxError" : e.name;
  }
};
const both = (group, bad, good) => {
  console.log(group);
  for (const src of bad) console.log("  bad ", src, "->", isError(src));
  for (const src of good) console.log("  good", src, "->", isError(src));
};

both("redeclaration", [
  "let a; let a;",
  "let a; var a;",
  "{ var b; } let b;",
  "const c = 1; function c() {}",
  "var f; function f() {}",
  "class D {} let D;",
  "try {} catch (e) { let e; }",
  "function f(p) { let p; }",
  "switch (0) { case 0: let s; default: let s; }",
], [
  "var a; var a;",
  "function g() { var f; function f() {} }",
  "try {} catch (e) { var e; }",
  "let a; { let a; }",
  "function f(p) { var p; }",
]);

both("strict names", [
  "function f() { 'use strict'; var eval; }",
  "function f() { 'use strict'; arguments = 1; }",
  "function f(a, a) { 'use strict'; }",
  "function f() { 'use strict'; '\\8'; }",
  "function f(a = 1) { 'use strict'; }",
], [
  "function f(a, a) {}",
  "function f() { '\\8'; }",
  "function f() { 'use strict'; return arguments; }",
]);

both("labels and jumps", [
  "a: a: ;",
  "break;",
  "continue;",
  "a: { continue a; }",
  "while (0) { break missing; }",
], [
  "a: { break a; }",
  "a: while (0) { continue a; }",
  "a: ; a: ;",
]);

both("for heads", [
  "for (true ? 0 : 0 in {}; false;) ;",
  "for (let x of [], []) ;",
  "for (async of [1]) ;",
  "for (let i, j of []) ;",
], [
  "for (true ? 0 in {} : 0; false;) ;",
  "for (var i = (0 in {}); false;) ;",
  "for (var x in {}, {}) ;",
  "for (async of => {}; false;) ;",
  "for (var f = [0 in []]; false;) ;",
]);

both("operands", [
  "3in []",
  "--a?.b",
  "a?.b = 1",
  "`\\8`",
  "`\\00`",
  "new.target",
  "class C { #f; m() { 1 + #f in this; } }",
  "class C { #f; m() { #f in #f in this; } }",
  "class C { constructor() { super(); } }",
  "({ __proto__: 1, __proto__: 2 })",
  "[...a, ] = b",
], [
  "3 in []",
  "--a[b?.c]",
  "class C { #f; m() { return #f in this; } }",
  "({ __proto__: 1, ['__proto__']: 2 })",
  "[a, ] = b",
]);

both("regular expressions", ["/{2}/", "/[\\d-a]/u", "/(/"], ["/a{/", "/[\\d-a]/", "/x{2}/"]);
console.log(["1", "-", "a", "b"].filter((c) => /[\d-a]/.test(c)).join(""));

// `let`, `await`, `using` and `yield` are names where they are not keywords.
both("contextual words", ["let let = 1;", "let\n[a] = b; let a;", "async () => { var await; }"], [
  "var let; let = 1;",
  "var await;",
  "var using = []; using[0] = 1;",
  "var yield;",
  "class C { static { (() => 0)(); } }",
]);

// oracle: run only
// White space, line terminators and names as ECMA-262 12 spells them.

// \v and \f are white space; so are these, wherever a space may stand.
console.log(eval('1\v+\f2'), eval('1\u00a0+\ufeff3\u3000'), eval('/a/\u00a0.source'));

// A line comment ends at any line terminator, and so does a statement.
console.log(eval('1 // one\u2028 + 1'), eval('1 // one\u2029 + 2'), eval('1 // one\r + 3'));
console.log(eval('var a = 1\u2028var b = 2; a + b'));
console.log(eval('var c = 5; c /* \u2028 */ ++c; c'));

// An escape in a name is the character it names.
var \u0061bc = 1;
abc += 1;
console.log(abc, ab\u{63}, { \u0061: 1 }.a, { a: 2 }.\u{61});
var 𠮷 = 'astral', \u{20BB7}2 = 'escaped';
console.log(𠮷, 𠮷2);
var ünï = 'letters', a\u200cb = 'joined';
console.log(\u00fcn\u00ef, a‌b);

// A reserved word is a property name however it is written, and nothing else.
console.log({ \u0069f: 'if' }.if, { n\u0065w: 'new' }.n\u0065w);
function refuses(source) {
  try {
    (0, eval)(source);
    return 'accepted';
  } catch (e) {
    return e.name;
  }
}
console.log(refuses('v\\u0061r x = 1'), refuses('\\u0069f (1) {}'), refuses('var n\\u0065w'));
console.log(refuses('({ g\\u0065t x() {} })'), refuses('\\u0061sync function f() {}'));
console.log(refuses('var \\u0030a'), refuses('var a\\u{2F}'), refuses('var \\u{110000}'));

// Private names and class element names.
class C {
  #\u0061 = 1;
  #\u{6F}\u{6F} = 2;
  static 'a string' = 3;
  'method name'() { return 4; }
  static '#hash' = 5;
  static async 'later'() {}
  get 'got'() { return 6; }
  st\u0061tic = 7;
  sum() { return this.#a + this.#oo; }
}
const c1 = new C();
console.log(c1.sum(), C['a string'], c1['method name'](), C['#hash'], c1.got, c1.static);
console.log(new (class { 'constructor'() { this.made = true; } })().made);
console.log(refuses('class A { x y }'), refuses('class A { x = 1 y = 2 }'), refuses('class A { x\n y }'));

// The body of a regular expression ends at a line, and its flags at the name's end.
console.log(refuses('/a\u2028/'), refuses('/a\\\n/'), /[/]\/x/gi.flags);

// Regression tests for Wave 1 compatibility and codegen fixes.

// 1. Lexer: division immediately after private field (#name / expr).
class DivAfterPrivate {
    #x = 12;
    div(y) {
        return this.#x / y;
    }
}
console.log(new DivAfterPrivate().div(3));
console.log(new DivAfterPrivate().div(4));

// 2. String.prototype.trimLeft / trimRight.
console.log('[' + '  hi  '.trimLeft() + ']');
console.log('[' + '  hi  '.trimRight() + ']');

// 3. Assigning / defining non-object fn.prototype.
function NullProto() {}
NullProto.prototype = null;
console.log(NullProto.prototype);
console.log(Object.getPrototypeOf(new NullProto()) === Object.prototype);
try {
    console.log({} instanceof NullProto);
} catch (e) {
    console.log(e instanceof TypeError);
}
class DerivedFromNullProto extends NullProto {}
console.log(Object.getPrototypeOf(DerivedFromNullProto.prototype));

function UndefProto() {}
Object.defineProperty(UndefProto, 'prototype', { value: undefined });
console.log(UndefProto.prototype);
console.log(Object.getPrototypeOf(new UndefProto()) === Object.prototype);

// 4. First-class console and globalThis.console.
console.log(typeof console, console === globalThis.console, typeof console.log);
const logRef = console.log;
logRef('console-ref', 42);

// 5. LooseEq nullish / non-number / object fast paths.
const objA = { v: 1 };
const objB = { v: 1 };
function checkLoose(a, b) {
    return (a == null) + ',' + (a != null) + ',' + (a == b) + ',' + (a != b);
}
console.log(checkLoose(null, undefined));
console.log(checkLoose(undefined, 0));
console.log(checkLoose(objA, objA));
console.log(checkLoose(objA, objB));
console.log(checkLoose(0, false));
console.log(checkLoose('5', 5));

// 6. Hot truthy loop (verifies harvest does not mis-mark loop block as neverRan).
function sumChain(head) {
    let total = 0;
    let cur = head;
    while (cur) {
        total += cur.v;
        cur = cur.next;
    }
    return total;
}
let chain = null;
for (let i = 1; i <= 200; ++i) {
    chain = { v: i, next: chain };
}
let grandTotal = 0;
for (let r = 0; r < 50; ++r) {
    grandTotal += sumChain(chain);
}
console.log(grandTotal);

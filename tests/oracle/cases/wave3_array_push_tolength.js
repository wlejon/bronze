const o1 = { length: 4294967296 };
const r1 = [].push.call(o1, "a", "b");
console.log(r1, o1[4294967296], o1[4294967297], o1.length);

const o2 = { length: 9007199254740991 };
console.log([].push.call(o2), o2.length);

let threw = false;
try {
    [].push.call({ length: 9007199254740991 }, 1);
} catch (e) {
    threw = e instanceof TypeError;
}
console.log(threw);

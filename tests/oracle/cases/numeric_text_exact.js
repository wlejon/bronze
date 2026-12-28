// An integer in any radix, of any length, is the nearest Number, whoever reads
// it: ToNumber of a string, parseInt, and a literal in the source.
console.log(Number("0x100000000000000000000"), Number("0Xffffffffffffffffffffffff"));
console.log(Number("0o7777777777777777777777777"), Number("0b1" + "0".repeat(80)));
console.log(Number("0x20000000000001"), Number("0x20000000000003"), Number("0x200000000000010000000001"));
console.log(Number("0x" + "f".repeat(256)), Number("0x1" + "0".repeat(255)), Number("0x" + "0".repeat(300) + "7"));

console.log(parseInt("553039591615463214"), parseInt("-8467474983621056105603675"), parseInt("9007199254740993"));
console.log(parseInt("0a7Bb0d9cBead74ec", 16), parseInt("00000011111000000101010100101010100101101101100101001110000110", 2));
console.log(parseInt("0043504881286699376", 36), parseInt("2222222222222222222222222222222222222222", 3));
console.log(parseInt("9".repeat(400)), parseInt("1".repeat(1100), 2), parseInt("-0"), Object.is(parseInt("-0"), -0));

console.log(0x200000000000010000000001, 0x20000000000003, 0b100000000000000000000000000000000000000000000000000011);
console.log(0o7777777777777777777777777, 0xffff_ffff_ffff_ffff_ffff);

for (const text of ["", " ", "+", "-", ".", "5.", ".5", "-.5e1", "1e", "1e+", "0x", "0xg", "-0x1", "00x1", "0b2",
    "0o8", "1_0", "Infinity", "-Infinity", "infinity", "Infinityx", "1 1", "1e1000", "-1e-1000", "0e5", "007"]) {
    console.log(JSON.stringify(text), Number(text), parseFloat(text), parseInt(text));
}

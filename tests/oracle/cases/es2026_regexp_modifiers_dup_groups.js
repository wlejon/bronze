// ES2025/ES2026 RegExp: duplicate named capture groups & inline modifiers (?ims-ims:...)

// 1. Duplicate named capture groups across `|` alternatives
const reDup = /(?<year>\d{4})-(?<month>\d{2})|(?<month>\d{2})\/(?<year>\d{4})/d;
const m1 = reDup.exec("2026-12");
const m2 = reDup.exec("07/2025");
console.log("dup1:", m1.groups.year, m1.groups.month, JSON.stringify(m1.indices.groups));
console.log("dup2:", m2.groups.year, m2.groups.month, JSON.stringify(m2.indices.groups));
console.log("dup keys:", JSON.stringify(Object.keys(m1.groups)), JSON.stringify(Object.keys(m2.groups)));

// Backreference `\k<name>` with duplicate named groups
const reBack = /(?:(?<q>a)\k<q>|(?<q>b)\k<q>)/;
console.log("dup back:", reBack.test("aa"), reBack.test("bb"), reBack.test("ab"));

// Replace `$<name>` and function replacer `groups`
console.log("dup replace str:", "07/2025".replace(reDup, "$<year>-$<month>"));
console.log("dup replace fn:", "07/2025".replace(reDup, (...args) => {
  const g = args[args.length - 1];
  return g.year + ":" + g.month;
}));

// Invalid duplicate named groups (same alternative or nested) -> SyntaxError
const badDups = ["(?<k>a)(?<k>b)", "(?<k>(?<k>a))", "((?<k>a)|b)(?<k>c)"];
console.log("bad dups:", badDups.map((p) => {
  try { new RegExp(p); return "ok"; } catch (e) { return e.name; }
}).join(","));

// 2. Inline modifiers (?ims-ims:...)
const reI = /(?i:abc)def/;
console.log("mod i:", reI.test("ABCdef"), reI.test("ABCDEF"), reI.test("abcdef"));

const reNegI = /(?-i:abc)def/i;
console.log("mod -i:", reNegI.test("abcDEF"), reNegI.test("ABCdef"));

const reNested = /(?i:a(?-i:b)c)/;
console.log("mod nested:", reNested.test("AbC"), reNested.test("ABC"), reNested.test("abc"));

const reM = /(?m:^bar$)/;
console.log("mod m:", reM.test("foo\nbar\nbaz"), /(?-m:^bar$)/m.test("foo\nbar\nbaz"));

const reS = /(?s:a.b)/;
console.log("mod s:", reS.test("a\nb"), /(?-s:a.b)/s.test("a\nb"));

const reBackMod = /(?i:(a)\1)(?-i:x)/;
console.log("mod back:", reBackMod.test("aAx"), reBackMod.test("aAX"));

// Invalid modifier syntax -> SyntaxError
const badMods = ["(?ii:a)", "(?i-i:a)", "(?-:a)", "(?g:a)", "(?i-m-s:a)"];
console.log("bad mods:", badMods.map((p) => {
  try { new RegExp(p); return "ok"; } catch (e) { return e.name; }
}).join(","));

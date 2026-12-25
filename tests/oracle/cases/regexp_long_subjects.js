// Subjects of a megabyte: what a match remembers to go back to is limited by
// memory and not by how many turns a loop took.
const n = 1 << 20;
const show = (name, m) =>
    console.log(name, m ? m.map((x) => (x === undefined ? "-" : x.length)).join(",") + " @" + m.index : "null");

// Lazy, up to a terminator.
const lead = /^\s*(\/\*[\s\S]*?\*\/|(?:\/\/[^\n]*\n)+)/;
show("block comment", lead.exec("  /*" + "x y\n".repeat(n / 4) + "*/ code */"));
show("line comments", lead.exec("// ab\n".repeat(200000) + "code"));
show("unterminated", lead.exec("/*" + "x".repeat(n)));
show("lazy, at least two", /^[ab]{2,}?c/.exec("ab".repeat(n / 2) + "c"));
const commented = ("/*" + "x".repeat(20) + "*/;").repeat(40000);
console.log("comments removed", commented.replace(/\/\*[\s\S]*?\*\//g, "").length);

// Greedy, giving back.
const a = "a".repeat(n);
show("greedy to the last b", /^(.*)b(.*)$/.exec(a + "b" + a));
show("one given back", /a*ab/.exec(a + "b"));
show("alternatives given back", /(?:a|ab)*c/.exec("aab".repeat(300000) + "c"));

// Nested groups: a turn clears what the turn before captured.
show("nested groups", /^((a)(b)|(c))*$/.exec("abc".repeat(350000)));

// Lookbehind.
const xs = "x".repeat(n) + "yyyz";
show("lookbehind", /z(?<=^(x+)y*z)/.exec(xs));
show("lookbehind giving back", /z(?<=(x)(x*)y*z)/.exec(xs));
show("negative lookbehind", /z(?<!^x+y*z)/.exec(xs));

// Backreferences.
show("backreference", /^(a+)b\1$/.exec(a + "b" + a));
show("repeated backreference", /^(ab|cd)\1*$/.exec("ab".repeat(n / 2)));
show("folded backreference", /^(.+)-\1$/iu.exec("\u{10400}".repeat(n / 2) + "-" + "\u{10428}".repeat(n / 2)));

// Case-insensitive classes of code points.
show("folded class", /^[\u{10428}-\u{1044F}k]+$/iu.exec("\u{10400}K\u212A".repeat(n / 4)));
show("folded property", /^\p{Lu}+?!$/iu.exec("aB".repeat(n / 2) + "!"));

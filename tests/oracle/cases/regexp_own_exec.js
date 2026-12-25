// A RegExp with an `exec` of its own: the string methods find their matches
// through it (22.2.7.1). Transpiled named groups are such a class.
class Named extends RegExp {
  constructor(source, flags, names) {
    super(source, flags);
    this.names = names || (source instanceof Named ? source.names : {});
  }
  exec(string) {
    const result = super.exec(string);
    if (result) {
      result.groups = {};
      for (const name in this.names) result.groups[name] = result[this.names[name]];
    }
    return result;
  }
}

const date = new Named("(\\d+)-(\\d+)", "g", { year: 1, month: 2 });
const text = "from 2025-10 to 2026-12.";
console.log(text.replace(date, "$<month>/$<year>"), date.lastIndex);
console.log(text.replace(date, "[$&|$1|$$|$<none>|$3]"));
console.log(text.replace(date, (all, y, m, at, whole, groups) => `${groups.year}+${m}@${at}:${whole === text}`));
console.log(text.match(date).join(), text.search(date), date.lastIndex);
console.log([...text.matchAll(date)].map((m) => m.groups.month + "@" + m.index).join());
console.log(JSON.stringify("a1-2b3-4c".split(date)), JSON.stringify("a1-2b3-4c".split(date, 2)));

// Without `g`: one match, with everything `exec` gave it.
const once = new Named("(b)(c)?", "", { letter: 1, missing: 2 });
const found = "abcabc".match(once);
console.log(found.index, found.groups.letter, found.groups.missing);
console.log("abab".replace(once, "<$<letter>$<missing>>"));

// Empty matches move on by themselves, over whole characters with `u`.
const empty = new Named("", "gu");
console.log("a\u{1F600}b".replace(empty, "-") === "-a-\u{1F600}-b-", "ab".match(empty).length);
console.log(JSON.stringify("a\u{1F600}b".split(empty)));

// An own `exec`, called once for each match asked for.
const counted = /x/g;
let calls = 0;
counted.exec = function (string) {
  calls++;
  return RegExp.prototype.exec.call(this, string);
};
console.log("axbxc".replace(counted, "_"), calls);

// An object that is no RegExp at all.
let left = 2;
const machine = {
  flags: "g",
  lastIndex: 0,
  exec: () => (left-- > 0 ? { index: 2 - left, 0: "zz", length: 1 } : null),
};
console.log(RegExp.prototype[Symbol.replace].call(machine, "abcdefgh", "$&!"));

const wrong = /x/;
wrong.exec = () => 5;
try {
  "x".replace(wrong, "");
} catch (e) {
  console.log(e instanceof TypeError);
}

// Annex B's compile.
const again = /a/g;
again.lastIndex = 1;
console.log(again.compile("b+", "i") === again, String(again), again.lastIndex, again.test("aBB"));
console.log(String(again.compile(/c/m)), again.multiline);

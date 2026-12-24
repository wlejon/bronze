// Intl.Segmenter: text in the pieces a reader sees (UAX #29).
const pieces = (granularity, text) => [...new Intl.Segmenter('en', { granularity }).segment(text)];
const show = (granularity, text) => console.log(JSON.stringify(pieces(granularity, text).map((s) => s.segment)));

show('grapheme', 'e\u0301a👨‍👩‍👧🇫🇷🇩🇪👍🏽\r\nक्षि한');
show('word', "Don't pay $3.50, naïve_one 漢字 かな!");
console.log(pieces('word', "It's 3.50, ok?").filter((s) => s.isWordLike).map((s) => `${s.index}:${s.segment}`).join(' '));
show('sentence', 'Hello there. "Why?" he said. It cost 3.5 dollars.\nA new line');
show('grapheme', '');
show('grapheme', '\ud83da\udc4d');

const flags = new Intl.Segmenter().segment('ab🇫🇷🇩🇪c');
const at = (i) => { const s = flags.containing(i); return s && `${s.index}:${s.segment}`; };
console.log(at(0), at(3), at(7), at(10), at(11), at(-1), at(), at(NaN));
console.log('isWordLike' in flags.containing(0), flags.containing(3).input === 'ab🇫🇷🇩🇪c');

const it = flags[Symbol.iterator]();
console.log(it.next().value.segment, it[Symbol.iterator]() === it, Object.prototype.toString.call(it), Object.prototype.toString.call(new Intl.Segmenter()));
console.log(JSON.stringify(new Intl.Segmenter('de-at', { granularity: 'word' }).resolvedOptions()), Intl.Segmenter.supportedLocalesOf(['en-us', 'FR']).join());
for (const f of [() => new Intl.Segmenter('en', { granularity: 'line' }), () => new Intl.Segmenter('not a locale'), () => Intl.Segmenter('en'), () => new Intl.Segmenter('en', 1)]) {
  try { f(); console.log('no error'); } catch (e) { console.log(e.name); }
}

// A long text, cut where a reader would.
const long = 'añ👩‍🚀 '.repeat(5000);
let n = 0;
for (const _ of new Intl.Segmenter().segment(long)) n++;
console.log(n, Intl.getCanonicalLocales(['EN-latn-us', 'sr-cyrl', 'en-Latn-US']).join());

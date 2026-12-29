// `console` is a name like any other: a parameter, a variable of a block, an
// imported object or a new value of the global itself is what a call calls.
const said = [];
const say = (x) => { said.push(x); };
function asParameter(console) { console.log('parameter'); console.warn?.('none'); }
asParameter({ log: say });
{ const console = { warn: say, error: (...a) => say(a.join('+')) }; console.warn('block'); console.error('a', 'b'); }
(function () { var console = { log: say }; return () => console.log('closure'); })()();
function late() { try { console.log('early'); } catch (e) { say(e.name); } let console = { log: say }; console.log('late'); }
late();
const kept = globalThis.console;
globalThis.console = { log: (x) => say('global ' + x) };
console.log('replaced');
[1, 2].forEach((x) => console.log(x));
globalThis.console = kept;
console.log(said.join('\n'));

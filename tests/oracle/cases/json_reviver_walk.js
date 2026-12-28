// Which source text a reviver is handed when members are not where the text
// wrote them, and what the walk leaves in place.
const walk = (text, act = () => {}) => {
  const seen = [];
  const out = JSON.parse(text, function (k, v, c) {
    seen.push(`${k}=${c.source ?? "-"}`);
    const r = act.call(this, k, v, c);
    return r === undefined ? v : r;
  });
  console.log(seen.join(" "), JSON.stringify(out));
};

walk(`{"a":1.0,"b":2.50,"c":"x"}`);
walk(`{"a":1.0,"a":1}`);
walk(`{"a":1.0,"a":"s","b":3e0}`);
walk(`{"b":1.0,"2":2.0,"1":3.0,"a":4.0}`);
walk(`{"\\u0061":1.0,"b":2.0}`);
walk(`{"a\\nb":1.0,"\\u00e9":2.0,"\u0416":3.0}`);
walk(`{"\\u0061":1.0,"a":1}`);
walk(`{"":0.0,"x":{"":-0.0}}`);
walk(`[1.0,[2.0,[]],{}]`);
walk(`{"a":1.0,"b":1,"c":1.00}`, function (k) { if (k === "a") delete this.b; });
walk(`{"a":1.0,"b":1,"c":1.00}`, function (k) { if (k === "a") { delete this.b; this.b = 1; } });
walk(`{"a":1.0,"b":2.0}`, function (k) { if (k === "a") this.b = 3; });
walk(`{"a":1.0,"a":1.00}`, function (k) { if (k === "a") this.z = 1; });
walk(`[1.0,2.0,3.0]`, function (k) { if (k === "0") this.length = 2; });
walk(`{"a":{"b":[1.0,2.0]},"c":3.0}`, (k, v) => (typeof v === "number" ? v * 2 : undefined));

// What was handed back is a plain property again, whatever a reviver made it.
const hidden = JSON.parse(`{"a":1,"b":2}`, function (k, v) {
  if (k === "a") Object.defineProperty(this, "b", { value: 2, enumerable: true, writable: false, configurable: true });
  return v;
});
hidden.b = 5;
console.log(hidden.b, JSON.stringify(Object.getOwnPropertyDescriptor(hidden, "b")));

const many = {};
for (let i = 0; i < 300; i++) many["k" + ((i * 7) % 300)] = i;
let sum = 0;
JSON.parse(JSON.stringify(many), (k, v, c) => { if (c.source !== undefined) sum += Number(c.source) === v ? 1 : 1000; return v; });
console.log(sum);

const contexts = [];
JSON.parse(`[1,"q",null,{}]`, (k, v, c) => { contexts.push(c); return v; });
console.log(JSON.stringify(contexts), contexts[0] === contexts[1], Object.getPrototypeOf(contexts[0]) === Object.prototype);

// The functions a promise hands out are ordinary built-in ones.
const shape = (f) => `${JSON.stringify(Object.getOwnPropertyNames(f))} ${f.length} "${f.name}"`;
new Promise((resolve, reject) => { console.log(shape(resolve), shape(reject)); try { new resolve(); } catch (e) { console.log(e.name); } });
class Seen extends Promise { constructor(run) { super(run); console.log(shape(run)); } }
Promise.resolve.call(Seen, 1);
const all = [];
Promise.all.call(function (run) { run(() => {}, () => {}); }, []);
Promise.all([{ then(a, b) { all.push(shape(a), shape(b)); a(1); } }]).then(() => console.log(all.join()));

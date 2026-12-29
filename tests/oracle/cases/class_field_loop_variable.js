// A field's initializer is a function of the class (15.7.10): what it reads of
// a loop's own variable is that pass's, whenever an object is made.
const made = (classes) => classes.map((C) => new C().n).join();
{
  const all = [];
  for (let i = 0; i < 3; i++) all.push(class { n = i; });
  console.log('field', made(all));
}
{
  const all = [];
  for (let i = 0; i < 3; i++) all.push(class { #p = i; get n() { return this.#p; } });
  console.log('private field', made(all));
}
{
  const all = [];
  for (let i = 0; i < 3; i++) { class A { n = i * 10; } all.push(A); }
  console.log('declared', made(all));
}
{
  const all = [];
  for (let i = 0; i < 3; i++) all.push(class { n = [i, i + 1].join('+'); });
  console.log('in an array', made(all));
}
{
  const all = [];
  for (let i = 0; i < 3; i++) all.push(class { static n = i; });
  console.log('static', all.map((C) => C.n).join());
}
{
  const all = [];
  for (let i = 0; i < 3; i++) all.push(class { ['k' + i] = 1; });
  console.log('key', all.map((C) => Object.keys(new C()).join()).join());
}
{
  const all = [];
  for (let i = 0, step = 1; i < 6; i += step, step++) all.push(class extends Object { n = i + ':' + step; });
  console.log('two names', made(all));
}
{
  const all = [];
  let j = 0;
  while (j < 3) { let k = j; all.push(class { n = k; }); k += 5; j++; }
  console.log('while', made(all));
}
{
  const all = [];
  for (const v of ['a', 'b']) all.push(class { n = v; });
  for (const v in { c: 1, d: 1 }) all.push(class { n = v; });
  console.log('of and in', made(all));
}

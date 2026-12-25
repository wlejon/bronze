// A `for await` that ends by a throw closes its iterator, waits for that, and
// gives the throw to the caller: from its body, and from the iterator itself.
const log = [];
async function* numbers(name) {
  try {
    for (let i = 0; ; i++) yield i;
  } finally {
    await null;
    log.push(name + " closed");
  }
}
const byHand = (back) => ({
  [Symbol.asyncIterator]() {
    return { next: async () => ({ done: false, value: 1 }), return: back };
  },
});
async function body(source, name) {
  try {
    for await (const n of source) if (n >= 1) throw new Error(name);
  } catch (e) {
    log.push("caught " + e.message);
  }
}
async function main() {
  await body(numbers("generator"), "generator");
  await body(byHand(async () => { log.push("return called"); return {}; }), "by hand");
  await body(byHand(async () => { throw new Error("from return"); }), "return rejects");
  await body(byHand(() => { throw new Error("from return"); }), "return throws");
  await body(byHand(undefined), "no return");
  const failing = { [Symbol.asyncIterator]: () => ({ next: async () => { throw new Error("next"); }, return: async () => { log.push("not asked"); return {}; } }) };
  await body(failing, "never");
  for await (const n of numbers("break")) if (n > 2) break;
  console.log(log.join("\n"));
}
main();

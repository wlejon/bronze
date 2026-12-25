// An async iterator whose own step fails is not asked to `return`: the step's
// result is not an object, or its `done` or `value` throws. The body's throw,
// and a throw while the head takes the value apart, still ask.
const log = [];
const from = (result) => ({
  [Symbol.asyncIterator]: () => ({
    next: () => result,
    return() {
      log.push("  return called");
      return {};
    },
  }),
});
const failing = (name) => ({
  done: false,
  value: 1,
  get [name]() {
    throw new RangeError(name);
  },
});
async function walk(name, source) {
  log.push(name);
  let turns = 0;
  try {
    for await (const { length } of source) {
      turns++;
      throw new Error("body " + length);
    }
  } catch (e) {
    log.push("  " + (e instanceof TypeError ? "TypeError" : e.name + " " + e.message) + ", " + turns);
  }
}
async function main() {
  await walk("a number", from(5));
  await walk("a promise of undefined", from(Promise.resolve(undefined)));
  await walk("done throws", from(failing("done")));
  await walk("value throws", from(failing("value")));
  await walk("a rejected step", from(Promise.reject(new Error("step"))));
  await walk("the head throws", from({ done: false, value: null }));
  await walk("the body throws", from({ done: false, value: "abc" }));
  // The loop's own bindings, assigned before the step that fails.
  let sum = 0;
  let left = 3;
  const counting = { [Symbol.asyncIterator]: () => ({ next: async () => (left-- > 0 ? { done: false, value: left } : null) }) };
  try {
    for await (const n of counting) sum += n + 1;
  } catch (e) {
    log.push("sum " + sum + " " + (e instanceof TypeError));
  }
  console.log(log.join("\n"));
}
main();

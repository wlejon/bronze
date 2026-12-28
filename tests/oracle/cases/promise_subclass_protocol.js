// What the promise methods read and call when a promise, its constructor or
// its `then` is a program's own.
const log = [];
class Logged extends Promise {
  then(a, b) {
    log.push("then");
    return super.then(a, b);
  }
}

const main = async () => {
  const p = Logged.resolve(1);
  console.log(p instanceof Logged, Logged.resolve(p) === p, Promise.resolve(p) === p);

  p.catch(() => {});
  console.log("catch", log.splice(0).join());
  const f = p.finally(() => {});
  console.log("finally", log.splice(0).join(), f instanceof Logged);
  await f;
  log.length = 0;

  // `resolve` is read once from the constructor and called for each element.
  let reads = 0;
  class Counted extends Promise {
    static get resolve() {
      ++reads;
      return super.resolve;
    }
  }
  console.log(await Counted.all([1, 2, 3]), reads);
  console.log(JSON.stringify(await Counted.allSettled([1, Promise.reject(2)])), reads);
  console.log(await Counted.race([5, 6]), await Counted.any([Promise.reject(0), 7]), reads);

  // An element whose `then` settles twice counts once.
  const twice = {
    then(resolve) {
      resolve("a");
      resolve("b");
    },
  };
  console.log(await Promise.all([twice, "c"]));

  // A `then` that calls back before it returns.
  class Eager extends Promise {
    static resolve(v) {
      return { then: (ok) => ok(v) };
    }
  }
  console.log(await Eager.all([1, 2]));

  // A species of the promise's own.
  const q = Promise.resolve(0);
  q.constructor = { [Symbol.species]: Logged };
  console.log(q.then(() => {}) instanceof Logged);
  q.constructor = null;
  try {
    q.then(() => {});
  } catch (e) {
    console.log(e.name);
  }
  q.constructor = undefined;
  console.log(q.then(() => {}) instanceof Promise);

  for (const bad of [undefined, 1, {}, () => {}]) {
    try {
      Promise.all.call(bad, []);
      console.log("no error");
    } catch (e) {
      console.log(e.name);
    }
  }
  console.log(await Promise.reject(1).finally(() => 2).catch((e) => e));
  console.log(await Promise.resolve(1).finally(() => Promise.reject(3)).catch((e) => e));
};
main().then(() => console.log("done"));

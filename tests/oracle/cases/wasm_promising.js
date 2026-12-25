// WebAssembly.promising, WebAssembly.Suspending and WebAssembly.SuspendError.

// (module (import "m" "f" (func (param i32) (result i32)))
//   (func (export "g") (param i32) (result i32)
//     (i32.add (call 0 (local.get 0)) (i32.const 1))))
const module = new WebAssembly.Module(new Uint8Array([
  0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
  1, 6, 1, 0x60, 1, 0x7f, 1, 0x7f,
  2, 7, 1, 1, 0x6d, 1, 0x66, 0, 0,
  3, 2, 1, 0,
  7, 5, 1, 1, 0x67, 0, 1,
  10, 11, 1, 9, 0, 0x20, 0, 0x10, 0, 0x41, 1, 0x6a, 0x0b,
]));
const make = (f) => new WebAssembly.Instance(module, { m: { f } }).exports.g;
const { promising, Suspending, SuspendError } = WebAssembly;

async function attempt(label, body) {
  try {
    console.log(label, await body());
  } catch (e) {
    console.log(label, e.name, e instanceof SuspendError);
  }
}

async function main() {
  const doubled = make(new Suspending(async (x) => {
    await null;
    return x * 2;
  }));
  const wait = promising(doubled);
  console.log(wait.length, wait(1) instanceof Promise);
  console.log(await wait(20));
  console.log((await Promise.all([1, 2, 3].map((x) => wait(x)))).join());

  // The calls suspended at once end in the order their promises settle.
  const resolvers = [];
  const held = promising(make(new Suspending((x) => new Promise((resolve) => (resolvers[x] = resolve)))));
  const ended = [];
  const calls = [0, 1, 2].map((x) => held(x).then((r) => ended.push(r)));
  resolvers[2](30);
  resolvers[0](10);
  resolvers[1](20);
  await Promise.all(calls);
  console.log(ended.join());

  // Garbage made while a call is suspended.
  const busy = promising(make(new Suspending(async (x) => {
    let kept = [];
    for (let i = 0; i < 200000; i++) kept = [i, { x }, kept.length];
    await null;
    return kept[1].x;
  })));
  console.log((await Promise.all([5, 6].map((x) => busy(x)))).join());

  await attempt("rejected", () => promising(make(new Suspending(async () => {
    throw new RangeError("mine");
  })))(1));
  await attempt("thrown", () => promising(make(() => {
    throw new RangeError("mine");
  }))(1));
  await attempt("converted late", () => promising(make(new Suspending(async () => ({ valueOf: () => 8 }))))(1));
  await attempt("no promise", () => make(new Suspending((x) => x + 1))(5));
  await attempt("not promising", () => doubled(1));
  await attempt("JS between", () => promising(make((x) => doubled(x)))(1));
  await attempt("nested", () => promising(make(new Suspending((x) => wait(x))))(4));

  await attempt("Suspending(5)", () => new Suspending(5));
  await attempt("without new", () => Suspending(() => 1));
  await attempt("promising(f)", () => promising(() => 1));
}
main().then(() => console.log("done"));

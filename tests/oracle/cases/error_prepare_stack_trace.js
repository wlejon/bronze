// Error.prepareStackTrace: what it answers is the error's `stack`, for a new
// Error, one the engine throws and Error.captureStackTrace.
const plain = new Error("before").stack;
console.log(typeof plain);

const seen = [];
Error.prepareStackTrace = function (error, sites) {
  seen.push(this === Error, String(error), Array.isArray(sites));
  return sites;
};

class Greeter {
  constructor() { this.made = new Error("made").stack; }
  greet() { return new Error("greet").stack; }
}
function outer() { return inner(); }
function inner() { return new Error("inner").stack; }
const show = (s) => [s.getTypeName(), s.getFunctionName(), s.getMethodName(), s.isToplevel(), s.isConstructor()].join(" ");

const nested = outer();
console.log(nested[0].getFunctionName(), nested[1].getFunctionName(), nested[0].isConstructor(), nested[0].isEval());
console.log(nested[0].getLineNumber(), nested[0].getColumnNumber(), nested[1].getLineNumber(), nested[1].getColumnNumber());
console.log(/error_prepare_stack_trace\.js$/.test(nested[0].getFileName()), nested[0].getFileName() === nested[1].getScriptNameOrSourceURL());
console.log(/^inner \(.*error_prepare_stack_trace\.js:17:27\)$/.test(String(nested[0])));
console.log(show(new Greeter().greet()[0]));
console.log(show(new Greeter().made[0]));
console.log(seen.slice(0, 3).join(" "));

// The callsites package, as it is written.
function callsites() {
  const before = Error.prepareStackTrace;
  try {
    let result = [];
    Error.prepareStackTrace = (_, sites) => {
      const own = sites.slice(1);
      result = own;
      return own;
    };
    new Error().stack;
    return result;
  } finally {
    Error.prepareStackTrace = before;
  }
}
function whoCalls() { return callsites()[0].getFunctionName(); }
console.log(whoCalls());

try {
  JSON.parse("null").x;
} catch (e) {
  console.log(e instanceof TypeError, Array.isArray(e.stack), e.stack[0].getLineNumber());
}

const held = {};
function capturing() { Error.captureStackTrace(held, capturing); return held.stack; }
function asks() { return capturing(); }
console.log(asks()[0].getFunctionName());

// An answer of any kind, errors made inside it included.
Error.prepareStackTrace = (error, sites) => {
  const within = new Error("within");
  return { message: error.message, text: typeof within.stack, some: sites.length > 0 };
};
const { stack } = new Error("object");
console.log(stack.message, stack.some);

Error.prepareStackTrace = undefined;
console.log(new Error("after").stack.split("\n")[0]);

// The hook stays when the limit is written after it, the first time too.
Error.prepareStackTrace = (error, sites) => sites.length;
Error.stackTraceLimit = 1;
Error.captureStackTrace(held);
console.log(held.stack, typeof Error.prepareStackTrace);
Error.prepareStackTrace = undefined;

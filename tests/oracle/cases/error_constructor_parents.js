// 20.5.6.2: the constructor of every other error class inherits from Error,
// its statics included.
const classes = [TypeError, RangeError, SyntaxError, ReferenceError, EvalError, URIError, AggregateError];
for (const C of classes) {
  console.log(
    C.name,
    Object.getPrototypeOf(C) === Error,
    C.captureStackTrace === Error.captureStackTrace,
    Object.hasOwn(C, "captureStackTrace"),
    Error.isPrototypeOf(C),
  );
}
console.log(Object.getPrototypeOf(Error) === Function.prototype);
class Mine extends RangeError {}
console.log(Object.getPrototypeOf(Mine) === RangeError, typeof Mine.captureStackTrace);
console.log(new TypeError("x") instanceof Error, new AggregateError([]) instanceof Error);

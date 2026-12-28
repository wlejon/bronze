// `print` is a name like any other: undeclared until the program makes a global
// of it, and then that global, from every function that reads it.
console.log(typeof print, 'print' in globalThis);
try {
  print('no');
} catch (e) {
  console.log(e.name + ': ' + e.message);
}
globalThis.print = (s) => console.log('mine ' + s);
print('here');
function later(s) {
  print(s);
}
later('in a function');
Promise.resolve('in a job').then(later);
console.log(typeof print, print === globalThis.print);

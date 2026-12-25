// A pattern from a string with both a NUL and a line terminator: the newline is
// escaped in `source`, and nothing after the NUL is lost.
const re = new RegExp('[\0\n]+x', 'g');
console.log(JSON.stringify(re.source), 'a\0\nxb'.replace(re, '-'));
console.log(JSON.stringify(new RegExp('a\0/b').source));

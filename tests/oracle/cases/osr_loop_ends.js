// A hot loop's code is built from the values a few of its rounds held, and
// hands the call back where the loop ends: what comes after it sees them all.

function endsLong(n) {
  let sum = 0;
  let last = null;
  let flag = false;
  let count = 0;
  for (let i = 0; i < n; i++) {
    sum += i * 0.5;           // whole at every 64th round
    if (i % 1000 === 999) last = { at: i, sum };
    flag = !flag;
    count = (count + 7) | 0;
  }
  const parts = [];
  parts.push('sum ' + sum);
  parts.push('last ' + last.at + ' ' + last.sum);
  parts.push('flag ' + flag);
  parts.push('count ' + count);
  parts.push(typeof sum + ' ' + typeof flag + ' ' + typeof last);
  const text = parts.join(', ');
  return text + ' (' + text.length + ')';
}

function endsInThrow(n) {
  let sum = 0;
  try {
    for (let i = 0; i < n; i++) sum += i % 3;
    const text = 'over ' + sum + ' after ' + n + ' rounds of three';
    if (sum > 10) throw new RangeError(text + '!');
    return text;
  } catch (e) {
    return e.name + ': ' + e.message + ' ' + sum;
  } finally {
    sum = -1;
  }
}

// Whole for a long time, then not; a number, then a string.
function turns(n) {
  let a = 0;
  let b = 0;
  for (let i = 0; i < n; i++) {
    a += i < n - 5 ? 1 : 0.25;
    b = i < n - 3 ? b + 1 : b + 'x';
  }
  const out = ['a', a, 'b', b, 'is', typeof b];
  return out.map((v) => '[' + v + ']').join('') + out.length;
}

function leavesEarly(n, stop) {
  let i = 0;
  outer: for (;;) {
    for (let k = 0; k < 10; k++) {
      if (++i === stop) break outer;
      if (i > n) break outer;
    }
  }
  const rest = [];
  if (i === stop) rest.push('stopped at ' + i);
  else rest.push('ran to ' + i);
  rest.push(String(i - stop), String(n - i), String(-0 * i));
  return rest.join(' / ') + ' ' + Object.is(-0 * i, -0);
}

function* yields(n) {
  let s = 0;
  for (let i = 0; i < n; i++) s += i & 3;
  yield s;
  const text = 'then ' + s + ' and ' + (s + 0.5) + ' and more of the same';
  yield text;
}

for (let round = 0; round < 3; round++) {
  console.log(endsLong(200000 + round));
  console.log(endsInThrow(200000 + round));
  console.log(turns(300000 + round));
  console.log(leavesEarly(400000, 300007 + round), leavesEarly(200000, -1));
  console.log([...yields(200000 + round)].join(' | '));
}

let total = 0;
for (let i = 0; i < 300000; i++) total += i * 0.5;
const after = ['top', total, total % 1, typeof total].join(' ');
console.log(after, after.length);

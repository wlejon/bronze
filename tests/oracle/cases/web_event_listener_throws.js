// A listener that throws: the exception is reported (on stderr) and the
// dispatch goes on, so the listeners after it run and dispatchEvent returns
// normally. Holds for a handleEvent object and for an AbortSignal's onabort,
// which run inside the same dispatch.
const order = [];
const t = new EventTarget();
t.addEventListener('x', () => { order.push('a'); throw new Error('first listener'); });
t.addEventListener('x', { handleEvent() { order.push('b'); throw new TypeError('handleEvent'); } });
t.addEventListener('x', (e) => { order.push('c:' + (e.target === t)); });
let returned;
try {
  returned = t.dispatchEvent(new Event('x', { cancelable: true }));
} catch (e) {
  returned = 'threw ' + e.message;
}
console.log('listeners: ' + order.join(',') + ' returned=' + returned);

const ac = new AbortController();
const abortOrder = [];
ac.signal.onabort = () => { abortOrder.push('onabort'); throw new Error('onabort'); };
ac.signal.addEventListener('abort', () => abortOrder.push('listener'));
let abortThrew = false;
try { ac.abort(); } catch (e) { abortThrew = true; }
console.log('abort: ' + abortOrder.join(',') + ' threw=' + abortThrew + ' aborted=' + ac.signal.aborted);

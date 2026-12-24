// `Temporal` as a property of the global object, and as an object.
const own = Object.getOwnPropertyDescriptor(globalThis, 'Temporal');
console.log(own.enumerable, own.configurable, 'Temporal' in globalThis, Object.keys(globalThis).includes('Temporal'));
console.log(typeof Temporal, Temporal === globalThis.Temporal, Object.prototype.toString.call(Temporal), Object.keys(Temporal).length);
console.log(Object.getOwnPropertyNames(Temporal).sort().join());
console.log(Temporal.PlainDate.name, Temporal.PlainDate.length, Temporal.PlainDate.prototype.add.length, String(Temporal.PlainDate));
console.log(Object.prototype.toString.call(new Temporal.PlainTime(1)), Object.prototype.toString.call(Temporal.Now));

class Day extends Temporal.PlainDate {
  get weekend() { return this.dayOfWeek > 5; }
}
const day = new Day(2026, 12, 26);
console.log(day.weekend, day instanceof Temporal.PlainDate, String(day), day.add({ days: 1 }) instanceof Day);

// The clock and Date's are one.
const now = Temporal.Now.instant().epochMilliseconds, date = Date.now();
console.log(Math.abs(date - now) < 60000, Temporal.Now.timeZoneId() === Intl.DateTimeFormat().resolvedOptions().timeZone);

try { Temporal.PlainDate(2026, 1, 1); } catch (e) { console.log(e.name); }
try { Temporal.PlainDate.prototype.add.call({}, 'P1D'); } catch (e) { console.log(e.name); }

// It can be replaced, as any other global can.
const real = Temporal;
globalThis.Temporal = { mine: true };
console.log(Temporal.mine, globalThis.Temporal.mine, Object.keys(globalThis).includes('Temporal'));
globalThis.Temporal = real;
console.log(String(Temporal.PlainDate.from('2026-01-01')));

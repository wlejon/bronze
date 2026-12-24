// Temporal's plain types: dates, times, months and what is done with them.
const D = Temporal.PlainDate, T = Temporal.PlainTime, DT = Temporal.PlainDateTime;
const show = (...xs) => console.log(xs.map(String).join(' '));
const fails = (f) => { try { return String(f()); } catch (e) { return e.name; } };

const d = D.from('2024-02-29');
show(d, d.year, d.month, d.monthCode, d.day, d.dayOfWeek, d.dayOfYear, d.weekOfYear, d.yearOfWeek, d.inLeapYear);
show(d.add({ years: 1 }), d.add({ months: 12, days: 1 }), d.subtract({ weeks: 9 }), d.with({ month: 4, day: 31 }));
show(fails(() => d.add({ years: 1 }, { overflow: 'reject' })), fails(() => D.from('2023-02-29')), fails(() => D.from('2023-02-28T00:00Z')));
show(D.from({ year: 2023, month: 2, day: 31 }), fails(() => D.from({ year: 2023, month: 2, day: 31 }, { overflow: 'reject' })));
show(D.from('20240229'), D.from('2024-02-29T12:30+01:00[Europe/Paris][u-ca=iso8601]'), D.from('-000044-03-15').year);

// Differences, which count whole units and then what is left.
const a = D.from('2020-01-31'), b = D.from('2021-03-01');
show(a.until(b), a.until(b, { largestUnit: 'month' }), a.until(b, { largestUnit: 'year' }), b.since(a, { largestUnit: 'year' }), b.until(a, { largestUnit: 'week' }));
show(a.until(b, { smallestUnit: 'month', roundingMode: 'halfExpand' }), D.compare(a, b), a.equals('2020-01-31'));
show(['2024-12-30', '2021-01-03', '2020-12-31'].map((x) => { const w = D.from(x); return `${w.yearOfWeek}-W${w.weekOfYear}-${w.dayOfWeek}`; }));

const t = T.from('13:45:30.123456789');
show(t, t.microsecond, t.add({ hours: 12 }), t.round('minute'), t.round({ smallestUnit: 'minute', roundingIncrement: 30 }), t.with({ hour: 1 }));
show(t.until('15:00'), t.until('15:00', { smallestUnit: 'minute' }), t.toString({ fractionalSecondDigits: 3 }), t.toString({ smallestUnit: 'minute' }));
show(fails(() => T.from('25:00')), T.from({ hour: 25, minute: 10 }), fails(() => T.from('2021-12')), T.from('T12'));

const dt = new DT(2026, 12, 31, 23, 59, 59, 999);
show(dt, dt.round('second'), dt.add({ milliseconds: 1 }), dt.toPlainDate(), dt.toPlainTime());
show(dt.until('2027-02-01T00:00', { largestUnit: 'year' }), DT.compare(dt, '2026-12-31'), JSON.stringify({ dt }));

const ym = Temporal.PlainYearMonth.from('2024-02');
show(ym, ym.daysInMonth, ym.add({ months: 11 }), ym.toPlainDate({ day: 31 }), ym.until('2025-01'));
const md = Temporal.PlainMonthDay.from('02-29');
show(md, md.monthCode, md.toPlainDate({ year: 2025 }), md.toPlainDate({ year: 2028 }));

// They have no order of their own, and say so.
show(fails(() => d < b), fails(() => +t), [b, a, d].sort(D.compare));
show(D.from('-271821-04-19'), D.from('+275760-09-13'), fails(() => D.from('+275760-09-14')));

// Temporal.Duration: balancing, rounding and totals, with a date to count from
// where a month or a day has no one length.
const U = Temporal.Duration;
const show = (...xs) => console.log(xs.map(String).join(' '));
const fails = (f) => { try { return String(f()); } catch (e) { return e.name; } };

show(U.from('P1Y2M3W4DT5H6M7.008009010S'), U.from('-PT1.5H'), U.from({ minutes: 90 }), new U(), new U().blank, new U(0, 0, 0, -1).sign);
show(U.from({ minutes: 90 }).round({ largestUnit: 'hour' }), U.from('PT100H').round({ largestUnit: 'day' }), U.from('PT1H29M59S').round('hour'), U.from('PT1H30M').round('hour'));
show(U.from('PT2H40M').round({ smallestUnit: 'minute', roundingIncrement: 15, roundingMode: 'floor' }), U.from('PT90M').total('hour'), U.from('P1DT12H').total('day'));
show(U.from('PT1H').add('PT45M'), U.from('PT1H').subtract({ hours: 3 }), U.from('P1D').negated(), U.from('-PT5S').abs(), U.compare('PT60M', 'PT1H'));

const months = U.from('P40D');
show(months.round({ largestUnit: 'month', relativeTo: '2024-02-01' }), months.round({ largestUnit: 'month', relativeTo: '2023-01-01' }), U.from('P1M').total({ unit: 'day', relativeTo: '2024-02-01' }));
show(U.from('P18M').total({ unit: 'year', relativeTo: '2024-01-01' }), U.compare('P1M', 'P30D', { relativeTo: '2024-02-01' }));
show(U.from('PT24H').round({ largestUnit: 'day', relativeTo: '2026-03-08T00:00[America/New_York]' }), U.from('P1D').total({ unit: 'hour', relativeTo: '2026-03-08T00:00[America/New_York]' }));

show(fails(() => months.round({ largestUnit: 'month' })), fails(() => new U(1, -1)), fails(() => U.from('P1M').add('P1D')), fails(() => U.from({ hour: 1 })), fails(() => U.from('P')));
show(U.from('PT9007199254740991S').seconds, fails(() => U.from({ seconds: 2 ** 53 })), U.from({ milliseconds: 1500 }), U.from({ hours: 1 }).toString({ fractionalSecondDigits: 2 }));

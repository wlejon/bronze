// Exact times and time zones: days of 23 and 25 hours, hours that are skipped
// or come twice, and offsets that disagree with the zone.
const Z = Temporal.ZonedDateTime, I = Temporal.Instant;
const show = (...xs) => console.log(xs.map(String).join(' '));
const fails = (f) => { try { return String(f()); } catch (e) { return e.name; } };

const eve = Z.from('2026-03-07T12:00[America/New_York]');
show(eve.add({ days: 1 }), eve.add({ hours: 24 }), eve.add({ days: 1 }).hoursInDay, eve.offset, eve.epochMilliseconds);
show(eve.until(eve.add({ days: 1 })), eve.until(eve.add({ days: 1 }), { largestUnit: 'day' }));

// 02:30 is not on New York's clocks on 8 March, and 01:30 is twice on 1 November.
for (const disambiguation of ['compatible', 'earlier', 'later', 'reject']) {
  show(disambiguation, fails(() => Z.from('2026-03-08T02:30[America/New_York]', { disambiguation })), fails(() => Z.from('2026-11-01T01:30[America/New_York]', { disambiguation })));
}
const wrong = '2026-07-01T12:00-05:00[America/New_York]';
show(fails(() => Z.from(wrong)), Z.from(wrong, { offset: 'use' }), Z.from(wrong, { offset: 'ignore' }));

const spring = eve.getTimeZoneTransition('next');
show(spring, spring.getTimeZoneTransition('previous'), Z.from('2026-01-01[UTC]').getTimeZoneTransition('next'));
show(Z.from('2045-07-01T00:00[Europe/Dublin]').offset, Z.from('2045-01-01T00:00[Australia/Lord_Howe]').offset, Z.from('2020-01-01T00:00[Asia/Kathmandu]').offset);
show(Z.from('2018-11-04T12:00[America/Sao_Paulo]').startOfDay());

const i = I.from('2026-12-24T20:15:30.5+05:30');
show(i, i.epochNanoseconds, i.toString({ timeZone: 'Asia/Tokyo' }), i.toZonedDateTimeISO('Asia/Tokyo'), i.round('hour'));
show(I.fromEpochMilliseconds(0), I.fromEpochNanoseconds(-1n), fails(() => I.from('2026-12-24T20:15')), fails(() => new I(8640000000000000000001n)));
show(new Date(86400000).toTemporalInstant(), i.until('2026-12-25T00:00Z'), I.compare(i, '2026-12-25T00:00Z'));

// A zone is matched without regard to case and keeps the name it was given.
show(Z.from('2026-01-01T00:00[us/pacific]').timeZoneId, Z.from('2026-01-01T00:00[us/pacific]').equals('2026-01-01T00:00[America/Los_Angeles]'));
show(Z.from('2026-01-01T00:00+01:00[+01:00]').withTimeZone('UTC'), fails(() => Z.from('2026-01-01T00:00[Mars/Olympus]')), fails(() => Z.from('2026-01-01T00:00')));

show(i.toZonedDateTimeISO('America/New_York').toLocaleString('en-US'));
show(new Intl.DateTimeFormat('en-US', { timeZone: 'Asia/Tokyo' }).format(i), new Intl.DateTimeFormat('en-US', { month: 'long', day: 'numeric' }).format(Temporal.PlainDate.from('2026-12-24')));
show(fails(() => new Intl.DateTimeFormat('en-US').format(eve)), fails(() => new Intl.DateTimeFormat('en-US', { hour: 'numeric' }).format(Temporal.PlainDate.from('2026-12-24'))));

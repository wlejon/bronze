
// ---- time zones -------------------------------------------------------------
//
// A zone is its name: "UTC", "+05:30", or one of the time zone database's.

function toZone(v) {
    if (isObject(v) && isZoned(v)) return zonedOf(v).zone;
    const text = toStringStrict(v, "a time zone");
    if (ZONE_NOTE.test(text)) return namedZone(text);
    if (DATE_TIME.test(text)) {
        const p = parseDateTime(text, "a time zone");
        if (p.zone !== undefined) return namedZone(p.zone);
        if (p.offset === "Z") return "UTC";
        if (p.offset !== undefined && ZONE_NOTE.test(p.offset)) return namedZone(p.offset);
    }
    $ThrowRangeError(`'${text}' names no time zone`);
}
// What ZONE_NOTE takes, as the zone's own name.
function namedZone(text) {
    const offset = parseOffset(text);
    const name = offset !== undefined ? offsetText(offset) : $ZoneName(text);
    if (name === undefined) $ThrowRangeError(`there is no time zone '${text}'`);
    return name;
}
// The nanoseconds to add to an exact time for the zone's local one.
function offsetAt(zone, day, ns) {
    if (zone === "UTC") return 0;
    const c = zone.charCodeAt(0);
    if (c === 43 || c === 45) return parseOffset(zone);
    return $ZoneOffset(zone, day * 86400000 + floorDiv(ns, 1000000)) * 1000000;
}
// The exact times a local one names in a zone: none, one or two, earlier first.
function instantsOf(zone, day, ns) {
    const before = offsetAt(zone, day - 1, ns), after = offsetAt(zone, day + 1, ns);
    const out = [];
    const tries = before === after ? [before] : before > after ? [before, after] : [after, before];
    for (let i = 0; i < tries.length; i++) {
        const at = shift(day, ns, -tries[i]);
        if (offsetAt(zone, at.day, at.ns) === tries[i]) out.push(at);
    }
    return out;
}
function instantFor(zone, day, ns, disambiguation) {
    checkDateTime(day, ns);
    const all = instantsOf(zone, day, ns);
    let at;
    if (all.length === 1) at = all[0];
    else if (disambiguation === "reject")
        $ThrowRangeError(`${dateText(day)}T${timeText(ns, "auto")} ${all.length === 0 ? "is skipped" : "happens twice"} in ${zone}`);
    else if (all.length === 2) at = all[disambiguation === "later" ? 1 : 0];
    else {
        // Skipped by a clock put forward: read with the offset of the other side.
        const before = offsetAt(zone, day - 1, ns), after = offsetAt(zone, day + 1, ns);
        at = shift(day, ns, -(disambiguation === "earlier" ? after : before));
    }
    checkInstant(at.day, at.ns);
    return at;
}
function disambiguationOption(o) {
    return stringOption(o, "disambiguation", ["compatible", "earlier", "later", "reject"], "compatible");
}
// A change of a zone's offset between two exact times that have different
// ones: the first whole second of the new one, which every zone changes at.
function changeBetween(zone, a, b) {
    const offset = offsetAt(zone, floorDiv(a, 86400), mod(a, 86400) * 1000000000);
    while (b - a > 1) {
        const mid = floorDiv(a + b, 2);
        if (offsetAt(zone, floorDiv(mid, 86400), mod(mid, 86400) * 1000000000) === offset) a = mid;
        else b = mid;
    }
    return { day: floorDiv(b, 86400), ns: mod(b, 86400) * 1000000000 };
}
// The next change of the offset after an exact time or the last before it;
// null when there is none from 1840 to 2200.
function transition(zone, day, ns, by) {
    const lead = zone.charCodeAt(0);
    if (zone === "UTC" || lead === 43 || lead === 45) return null;
    const first = -47482 * 86400, last = 84006 * 86400, step = 86400;
    let at = day * 86400 + floorDiv(ns, 1000000000);
    if (by < 0 && ns % 1000000000 === 0) at -= 1;
    at = max(first, min(last, at));
    const offset = (s) => offsetAt(zone, floorDiv(s, 86400), mod(s, 86400) * 1000000000);
    let here = offset(at);
    while (by > 0 ? at < last : at > first) {
        const next = at + by * step;
        const there = offset(next);
        if (there !== here) return by > 0 ? changeBetween(zone, at, next) : lastChange(zone, next, at, here);
        at = next;
        here = there;
    }
    return null;
}
function lastChange(zone, a, b, offset) {
    while (b - a > 1) {
        const mid = floorDiv(a + b, 2);
        if (offsetAt(zone, floorDiv(mid, 86400), mod(mid, 86400) * 1000000000) === offset) b = mid;
        else a = mid;
    }
    return { day: floorDiv(b, 86400), ns: mod(b, 86400) * 1000000000 };
}
function startOfDay(zone, day) {
    const all = instantsOf(zone, day, 0);
    let at = all[0];
    if (all.length === 0) {
        const from = shift(day - 1, 0, -offsetAt(zone, day - 1, 0));
        at = transition(zone, from.day, from.ns, 1);
    }
    checkInstant(at.day, at.ns);
    return at;
}
// { day, ns } on the zone's clocks of a zoned time.
function localOf(z) { return shift(z.day, z.ns, offsetAt(z.zone, z.day, z.ns)); }

// The difference between two exact times (BigInt) by a zone's calendar.
function untilZoned(from, to, zone, largest) {
    if (from === to) return span(0, 0, 0, 0, 0n);
    const a0 = addExact(0, 0, from), b0 = addExact(0, 0, to);
    const a = localOf({ day: a0.day, ns: a0.ns, zone }), b = localOf({ day: b0.day, ns: b0.ns, zone });
    if (a.day === b.day) return span(0, 0, 0, 0, to - from);
    const s = to < from ? -1 : 1;
    let back = sign(b.ns - a.ns) === -s ? 1 : 0;
    let day, time;
    for (; ; back++) {
        day = b.day - back * s;
        time = to - exactIn(day, a.ns, zone);
        if (signBig(time) !== -s || back > 2) break;
    }
    const d = untilDate(a.day, day, min(largest, DAY));
    return span(d.years, d.months, d.weeks, d.days, time);
}

// ---- Temporal.Instant

let isInstant, instantOf;
class Instant {
    #day;
    #ns;
    static {
        isInstant = (v) => isObject(v) && #ns in v;
        instantOf = (v) => ({ day: v.#day, ns: v.#ns });
    }
    constructor(epochNanoseconds) {
        const at = addExact(0, 0, $ToBigInt(epochNanoseconds));
        checkInstant(at.day, at.ns);
        this.#day = at.day;
        this.#ns = at.ns;
    }
    static from(item) { const at = toInstant(item); return instantAt(at.day, at.ns); }
    static fromEpochMilliseconds(ms) { return fromMilliseconds(+ms); }
    static fromEpochNanoseconds(ns) { return new Instant(ns); }
    static compare(one, two) {
        const a = toInstant(one), b = toInstant(two);
        return compareExact(a.day, a.ns, b.day, b.ns);
    }
    get epochMilliseconds() { return this.#day * 86400000 + floorDiv(this.#ns, 1000000); }
    get epochNanoseconds() { return exactOf(this.#day, this.#ns); }
    add(duration) { return movedInstant(this.#day, this.#ns, duration, 1); }
    subtract(duration) { return movedInstant(this.#day, this.#ns, duration, -1); }
    until(other, options = undefined) { return instantDifference(this.#day, this.#ns, toInstant(other), options, false); }
    since(other, options = undefined) { return instantDifference(this.#day, this.#ns, toInstant(other), options, true); }
    round(options) {
        const o = instantRounding(options);
        const at = roundInstant(this.#day, this.#ns, o.increment, o.mode);
        return instantAt(at.day, at.ns);
    }
    equals(other) { const o = toInstant(other); return this.#day === o.day && this.#ns === o.ns; }
    toZonedDateTimeISO(timeZone) { return zonedAt(this.#day, this.#ns, toZone(timeZone)); }
    toString(options = undefined) { return this.#text(options); }
    #text(options) {
        const o = optionsOf(options);
        const digits = digitsOption(o), mode = modeOption(o, "trunc"), unit = unitOption(o, "smallestUnit"), named = o.timeZone;
        const p = precisionOf(digits, mode, unit);
        const zone = named === undefined ? undefined : toZone(named);
        const at = roundInstant(this.#day, this.#ns, p.increment, p.mode);
        if (zone === undefined) return `${dateText(at.day)}T${timeText(at.ns, p.digits)}Z`;
        const l = localOf({ day: at.day, ns: at.ns, zone });
        return `${dateText(l.day)}T${timeText(l.ns, p.digits)}${roundedOffset(offsetAt(zone, at.day, at.ns))}`;
    }
    toJSON() { return this.#text(undefined); }
    toLocaleString(locales = undefined, options = undefined) { return localeText(this.#day, this.#ns, undefined, locales, options, "both"); }
    valueOf() { refuseOrder("Instant"); }
}
function instantAt(day, ns) { return new Instant(exactOf(day, ns)); }
function fromMilliseconds(ms) {
    if (!(ms - ms === 0) || ms % 1 !== 0) $ThrowRangeError("epochMilliseconds must be an integer");
    const day = floorDiv(ms, 86400000);
    return instantAt(day, (ms - day * 86400000) * 1000000);
}
function toInstant(v) {
    if (isObject(v)) {
        if (isInstant(v)) return instantOf(v);
        if (isZoned(v)) return zonedOf(v);
    }
    const text = toText(v, "an exact time");
    const p = parseDateTime(text, "an exact time");
    if (p.ns === undefined || p.offset === undefined) $ThrowRangeError(`'${text}' has no time and offset from UTC, which an exact time needs`);
    const at = shift(p.day, p.ns, p.offset === "Z" ? 0 : -parseOffset(p.offset));
    checkInstant(at.day, at.ns);
    return at;
}
function movedInstant(day, ns, duration, by) {
    const f = fieldsOf(toDuration(duration));
    if (largestOf(f) <= DAY) $ThrowRangeError("only hours and smaller can be added to an Instant");
    const at = addExact(day, ns, $BigInt(by) * timeSpan(f, HOUR));
    checkInstant(at.day, at.ns);
    return instantAt(at.day, at.ns);
}
function instantDifference(day, ns, to, options, since) {
    const o = differenceOptions(options, HOUR, NANOSECOND, NANOSECOND, SECOND, since);
    const t = roundBig(exactOf(to.day, to.ns) - exactOf(day, ns), UNIT_NS_BIG[o.smallest] * $BigInt(o.increment), o.mode);
    return fromSpan(span(0, 0, 0, 0, since ? -t : t), o.largest);
}
function instantRounding(options) {
    if (options === undefined) $ThrowTypeError("round needs a smallestUnit");
    const o = typeof options === "string" ? { smallestUnit: options } : optionsOf(options);
    const increment = incrementOption(o);
    const mode = modeOption(o, "halfExpand");
    const smallest = checkUnit(unitOption(o, "smallestUnit"), "smallestUnit", HOUR, NANOSECOND, false);
    if (smallest === NONE) $ThrowRangeError("smallestUnit is required");
    checkIncrement(increment, NS_DAY / UNIT_NS[smallest], true);
    return { increment: increment * UNIT_NS[smallest], mode };
}
// Increments divide a day, so an exact time is rounded within its own.
function roundInstant(day, ns, increment, mode) {
    const r = roundUp(ns, increment, mode);
    return r >= NS_DAY ? { day: day + 1, ns: 0 } : { day, ns: r };
}
// To the minute, as the text of a zoned time gives it.
function roundedOffset(ns) {
    const size = roundUp(abs(ns), UNIT_NS[MINUTE], "halfExpand");
    return offsetText(ns < 0 ? -size : size);
}

// ---- Temporal.ZonedDateTime

let isZoned, zonedOf;
class ZonedDateTime {
    #day;
    #ns;
    #zone;
    static {
        isZoned = (v) => isObject(v) && #zone in v;
        zonedOf = (v) => ({ day: v.#day, ns: v.#ns, zone: v.#zone });
    }
    constructor(epochNanoseconds, timeZone, calendar = undefined) {
        const at = addExact(0, 0, $ToBigInt(epochNanoseconds));
        checkInstant(at.day, at.ns);
        const name = toStringStrict(timeZone, "a time zone");
        if (!ZONE_NOTE.test(name)) $ThrowRangeError(`'${name}' names no time zone`);
        this.#zone = namedZone(name);
        checkCalendar(calendar);
        this.#day = at.day;
        this.#ns = at.ns;
    }
    #local() { return shift(this.#day, this.#ns, offsetAt(this.#zone, this.#day, this.#ns)); }
    #offset() { return offsetText(offsetAt(this.#zone, this.#day, this.#ns)); }
    #date() { return civil(this.#local().day); }
    static from(item, options = undefined) { const z = zonedOf(toZoned(item, options)); return zonedAt(z.day, z.ns, z.zone); }
    static compare(one, two) {
        const a = zonedOf(toZoned(one)), b = zonedOf(toZoned(two));
        return compareExact(a.day, a.ns, b.day, b.ns);
    }
    get calendarId() { return this.#zone === undefined ? undefined : "iso8601"; }
    get timeZoneId() { return this.#zone; }
    get era() { return this.#zone === undefined ? undefined : undefined; }
    get eraYear() { return this.#zone === undefined ? undefined : undefined; }
    get year() { return this.#date().y; }
    get month() { return this.#date().m; }
    get monthCode() { return "M" + pad(this.#date().m, 2); }
    get day() { return this.#date().d; }
    get hour() { return timePart(this.#local().ns, HOUR); }
    get minute() { return timePart(this.#local().ns, MINUTE); }
    get second() { return timePart(this.#local().ns, SECOND); }
    get millisecond() { return timePart(this.#local().ns, 7); }
    get microsecond() { return timePart(this.#local().ns, 8); }
    get nanosecond() { return timePart(this.#local().ns, 9); }
    get epochMilliseconds() { return this.#day * 86400000 + floorDiv(this.#ns, 1000000); }
    get epochNanoseconds() { return exactOf(this.#day, this.#ns); }
    get dayOfWeek() { return dayOfWeek(this.#local().day); }
    get dayOfYear() { return dayOfYear(this.#local().day); }
    get weekOfYear() { return weekOf(this.#local().day).week; }
    get yearOfWeek() { return weekOf(this.#local().day).year; }
    get hoursInDay() {
        const day = this.#local().day;
        const a = startOfDay(this.#zone, day), b = startOfDay(this.#zone, day + 1);
        return ((b.day - a.day) * NS_DAY + b.ns - a.ns) / UNIT_NS[HOUR];
    }
    get daysInWeek() { return this.#zone === undefined ? 0 : 7; }
    get daysInMonth() { const c = this.#date(); return daysInMonth(c.y, c.m); }
    get daysInYear() { return leap(this.#date().y) ? 366 : 365; }
    get monthsInYear() { return this.#zone === undefined ? 0 : 12; }
    get inLeapYear() { return leap(this.#date().y); }
    get offsetNanoseconds() { return offsetAt(this.#zone, this.#day, this.#ns); }
    get offset() { return this.#offset(); }
    with(like, options = undefined) {
        const f = readChanges(like, DATE_TIME_OFFSET);
        const l = this.#local();
        const o = optionsOf(options);
        const disambiguation = disambiguationOption(o), prefer = offsetOption(o, "prefer"), overflow = overflowOption(o);
        const day = resolveDate(f, civil(l.day), overflow), ns = clockNs(clockIn(f, clockOf(l.ns)), overflow);
        const at = instantWith(this.#zone, day, ns, f.offset === undefined ? this.#offset() : f.offset, disambiguation, prefer, false);
        return zonedAt(at.day, at.ns, this.#zone);
    }
    withPlainTime(time = undefined) {
        const day = this.#local().day;
        const at = time === undefined ? startOfDay(this.#zone, day) : instantFor(this.#zone, day, nsOfTime(toTime(time)), "compatible");
        return zonedAt(at.day, at.ns, this.#zone);
    }
    withTimeZone(timeZone) { return zonedAt(this.#day, this.#ns, toZone(timeZone)); }
    withCalendar(calendar) { toCalendar(required(calendar, "calendar")); return zonedAt(this.#day, this.#ns, this.#zone); }
    add(duration, options = undefined) { return movedZoned(zonedOf(this), duration, 1, options); }
    subtract(duration, options = undefined) { return movedZoned(zonedOf(this), duration, -1, options); }
    until(other, options = undefined) { return zonedDifference(zonedOf(this), zonedOf(toZoned(other)), options, false); }
    since(other, options = undefined) { return zonedDifference(zonedOf(this), zonedOf(toZoned(other)), options, true); }
    round(options) {
        const o = roundOptions(options, DAY);
        const l = this.#local();
        if (o.smallest === DAY) {
            const a = startOfDay(this.#zone, l.day), b = startOfDay(this.#zone, l.day + 1);
            const length = (b.day - a.day) * NS_DAY + b.ns - a.ns;
            // (A day that begins twice, its clocks put back over midnight, is past its length.)
            const gone = min(length - 1, (this.#day - a.day) * NS_DAY + this.#ns - a.ns);
            const at = roundUp(gone, length, o.mode) === 0 ? a : b;
            return zonedAt(at.day, at.ns, this.#zone);
        }
        const ns = roundUp(l.ns, UNIT_NS[o.smallest] * o.increment, o.mode);
        const at = instantWith(this.#zone, ns >= NS_DAY ? l.day + 1 : l.day, ns % NS_DAY, this.#offset(), "compatible", "prefer", false);
        return zonedAt(at.day, at.ns, this.#zone);
    }
    equals(other) {
        const o = zonedOf(toZoned(other));
        return this.#day === o.day && this.#ns === o.ns && (this.#zone === o.zone || $SameZone(this.#zone, o.zone));
    }
    startOfDay() { const at = startOfDay(this.#zone, this.#local().day); return zonedAt(at.day, at.ns, this.#zone); }
    getTimeZoneTransition(options) {
        if (options === undefined) $ThrowTypeError("getTimeZoneTransition needs a direction");
        const o = typeof options === "string" ? { direction: options } : optionsOf(options);
        const direction = stringOption(o, "direction", ["next", "previous"], undefined);
        if (direction === undefined) $ThrowRangeError("direction is 'next' or 'previous'");
        const at = transition(this.#zone, this.#day, this.#ns, direction === "next" ? 1 : -1);
        return at === null ? null : zonedAt(at.day, at.ns, this.#zone);
    }
    toInstant() { return instantAt(this.#day, this.#ns); }
    toPlainDate() { return dateAt(this.#local().day); }
    toPlainTime() { return timeAt(this.#local().ns); }
    toPlainDateTime() { const l = this.#local(); return dateTimeAt(l.day, l.ns); }
    toString(options = undefined) { return this.#text(options); }
    #text(options) {
        const o = optionsOf(options);
        const calendar = calendarText(o), digits = digitsOption(o);
        const showOffset = stringOption(o, "offset", ["auto", "never"], "auto");
        const mode = modeOption(o, "trunc"), unit = unitOption(o, "smallestUnit");
        const showZone = stringOption(o, "timeZoneName", ["auto", "never", "critical"], "auto");
        const p = precisionOf(digits, mode, unit);
        const at = roundInstant(this.#day, this.#ns, p.increment, p.mode);
        const l = localOf({ day: at.day, ns: at.ns, zone: this.#zone });
        const offset = showOffset === "never" ? "" : roundedOffset(offsetAt(this.#zone, at.day, at.ns));
        const zone = showZone === "never" ? "" : `[${showZone === "critical" ? "!" : ""}${this.#zone}]`;
        return `${dateText(l.day)}T${timeText(l.ns, p.digits)}${offset}${zone}${calendar}`;
    }
    toJSON() { return this.#text(undefined); }
    toLocaleString(locales = undefined, options = undefined) {
        if (options !== undefined && options !== null && options.timeZone !== undefined) $ThrowTypeError("a ZonedDateTime has its time zone; use withTimeZone");
        return localeText(this.#day, this.#ns, this.#zone, locales, options, "zoned");
    }
    valueOf() { refuseOrder("ZonedDateTime"); }
}
function zonedAt(day, ns, zone) { return new ZonedDateTime(exactOf(day, ns), zone); }
function offsetOption(o, fallback) { return stringOption(o, "offset", ["prefer", "use", "ignore", "reject"], fallback); }
// The exact time of a local one written with an offset (InterpretISODateTimeOffset).
function instantWith(zone, day, ns, offset, disambiguation, prefer, toTheMinute) {
    checkDay(day);
    if (offset === undefined || prefer === "ignore") return instantFor(zone, day, ns, disambiguation);
    const given = offset === "Z" ? 0 : parseOffset(offset);
    if (offset === "Z" || prefer === "use") {
        const at = shift(day, ns, -given);
        checkInstant(at.day, at.ns);
        return at;
    }
    if (abs(day) > MAX_DAY) $ThrowRangeError("the date is outside Temporal's range");
    const all = instantsOf(zone, day, ns);
    for (let i = 0; i < all.length; i++) {
        const own = offsetAt(zone, all[i].day, all[i].ns);
        if (own === given || toTheMinute && parseOffset(roundedOffset(own)) === given) return all[i];
    }
    if (prefer === "reject") $ThrowRangeError(`${offset} is not the offset of ${zone} on ${dateText(day)}T${timeText(ns, "auto")}`);
    return instantFor(zone, day, ns, disambiguation);
}
function toZoned(v, options) {
    if (isObject(v)) {
        if (isZoned(v)) {
            const o = optionsOf(options);
            disambiguationOption(o);
            offsetOption(o, "reject");
            overflowOption(o);
            return v;
        }
        toCalendar(v.calendar);
        const f = readFields(v, DATE_TIME_ZONE);
        const zone = required(f.timeZone, "timeZone");
        const o = optionsOf(options);
        const disambiguation = disambiguationOption(o), prefer = offsetOption(o, "reject"), overflow = overflowOption(o);
        const day = resolveDate(f, {}, overflow);
        const at = instantWith(zone, day, clockNs(clockIn(f, NO_CLOCK), overflow), f.offset, disambiguation, prefer, false);
        return zonedAt(at.day, at.ns, zone);
    }
    const text = toStringStrict(v, "a zoned date and time");
    const p = parseDateTime(text, "a zoned date and time");
    if (p.zone === undefined) $ThrowRangeError(`'${text}' has no time zone in brackets, as in 2026-01-31T12:00[Europe/Paris]`);
    const zone = namedZone(p.zone);
    checkCalendar(p.calendar);
    const o = optionsOf(options);
    const disambiguation = disambiguationOption(o);
    const prefer = offsetOption(o, "reject");
    overflowOption(o);
    const at = p.ns === undefined ? startOfDay(zone, p.day)
        : instantWith(zone, p.day, p.ns, p.offset, disambiguation, prefer, p.offset === undefined || p.offset.length <= 6);
    return zonedAt(at.day, at.ns, zone);
}
function movedZoned(z, duration, by, options) {
    const f = fieldsOf(toDuration(duration)).map((x) => x * by);
    const overflow = overflowOption(options);
    let at = z;
    if (largestOf(f) <= DAY) {
        const l = localOf(z);
        at = instantFor(z.zone, addToDate(l.day, f[0], f[1], f[2], f[3], overflow), l.ns, "compatible");
    }
    at = addExact(at.day, at.ns, timeSpan(f, HOUR));
    checkInstant(at.day, at.ns);
    return zonedAt(at.day, at.ns, z.zone);
}
function zonedDifference(z, to, options, since) {
    const o = differenceOptions(options, YEAR, NANOSECOND, NANOSECOND, HOUR, since);
    const from = exactOf(z.day, z.ns), end = exactOf(to.day, to.ns);
    let out;
    if (o.largest > DAY) {
        out = fromSpan(span(0, 0, 0, 0, roundBig(end - from, UNIT_NS_BIG[o.smallest] * $BigInt(o.increment), o.mode)), o.largest);
    } else {
        if (z.zone !== to.zone && !$SameZone(z.zone, to.zone)) $ThrowRangeError("days and larger between two time zones have no one length; use withTimeZone first");
        let s = untilZoned(from, end, z.zone, o.largest);
        const l = localOf(z);
        if (from !== end && !isPlainRounding(o)) s = roundSpan(s, end, l.day, l.ns, z.zone, o, false, from);
        out = fromSpan(s, HOUR);
    }
    return since ? out.negated() : out;
}

// ---- Temporal.Now: the clock Date reads ($NowMs), a host's when it sets one

function nowIn(timeZone) {
    const zone = timeZone === undefined ? $DefaultZone() : toZone(timeZone);
    const at = instantOf(fromMilliseconds($NowMs()));
    return { day: at.day, ns: at.ns, zone };
}
const Now = {
    timeZoneId() { return $DefaultZone(); },
    instant() { return fromMilliseconds($NowMs()); },
    zonedDateTimeISO(timeZone = undefined) { const z = nowIn(timeZone); return zonedAt(z.day, z.ns, z.zone); },
    plainDateTimeISO(timeZone = undefined) { const l = localOf(nowIn(timeZone)); return dateTimeAt(l.day, l.ns); },
    plainDateISO(timeZone = undefined) { return dateAt(localOf(nowIn(timeZone)).day); },
    plainTimeISO(timeZone = undefined) { return timeAt(localOf(nowIn(timeZone)).ns); },
};

// ---- text by locale: Date's, given the fields the type has

const DATE_PARTS = ["weekday", "year", "month", "day"], TIME_PARTS = ["hour", "minute", "second"];
function localeText(day, ns, zone, locales, options, kind) {
    const o = options === undefined ? {} : { ...$ToObject(options, "") };
    if (zone !== undefined) o.timeZone = zone;
    const has = (names) => names.some((n) => o[n] !== undefined);
    const dates = kind !== "time", times = kind === "time" || kind === "both" || kind === "zoned";
    if (!dates && (o.dateStyle !== undefined || has(DATE_PARTS) && o.timeStyle === undefined && !has(TIME_PARTS)) ||
        !times && (o.timeStyle !== undefined || has(TIME_PARTS) && o.dateStyle === undefined && !has(DATE_PARTS)))
        $ThrowTypeError(dates ? "a date without a time has none to show" : "a time without a date has none to show");
    if (o.dateStyle === undefined && o.timeStyle === undefined && !has(DATE_PARTS) && !has(TIME_PARTS)) {
        if (dates) {
            if (kind !== "monthDay") o.year = "numeric";
            o.month = "numeric";
            if (kind !== "month") o.day = "numeric";
        }
        if (times) o.hour = o.minute = o.second = "numeric";
        if (kind === "zoned" && o.timeZoneName === undefined) o.timeZoneName = "short";
    }
    return $LocaleDate(day * 86400000 + floorDiv(ns, 1000000), locales, o);
}

function isTemporalWithCalendar(v) { return isDate(v) || isDateTime(v) || isZoned(v) || isYearMonth(v) || isMonthDay(v); }
function isTemporal(v) { return isTemporalWithCalendar(v) || isTime(v) || isInstant(v) || isDuration(v); }

$Provide("Temporal", $Namespace("Temporal", {
    Now: $Namespace("Temporal.Now", Now), Instant, PlainDate, PlainTime, PlainDateTime, PlainYearMonth, PlainMonthDay, Duration, ZonedDateTime,
}));
$Provide("Date.prototype.toTemporalInstant", (ms) => fromMilliseconds(ms));
$Provide("Intl.DateTimeFormat of Temporal", (v) => {
    const at = (day, ns, kind) => [day * 86400000 + floorDiv(ns, 1000000), kind];
    if (isInstant(v)) { const i = instantOf(v); return at(i.day, i.ns, 0); }
    if (isDateTime(v)) { const t = dateTimeOf(v); return at(t.day, t.ns, 1); }
    if (isDate(v)) return at(dayOfDate(v), 0, 2);
    if (isTime(v)) return at(0, nsOfTime(v), 3);
    if (isYearMonth(v)) { const f = firstOf(v); return at(dayOf(f.y, f.m, 1), 0, 4); }
    if (isMonthDay(v)) { const f = monthDayOf(v); return at(dayOf(1972, f.m, f.d), 0, 5); }
    return isZoned(v) ? [0, 6] : undefined;
});

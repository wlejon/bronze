
// ---- the plain types: a date, a time, both, a year's month, a month's day ---

function refuseOrder(name) { $ThrowTypeError(`a Temporal.${name} has no order to compare by; use compare or equals`); }
// with() takes a record, and never one of Temporal's own objects.
function withFields(v) {
    if (!isObject(v) || isTemporal(v)) $ThrowTypeError("with takes an object of the fields to change");
    if (v.calendar !== undefined || v.timeZone !== undefined) $ThrowTypeError("with changes neither calendar nor timeZone");
    return v;
}
function required(v, name) {
    if (v === undefined) $ThrowTypeError(`${name} is required`);
    return v;
}
const CLOCK = ["hour", "minute", "second", "millisecond", "microsecond", "nanosecond"];
const NO_CLOCK = [0, 0, 0, 0, 0, 0];
// The fields a record is read for: always in the order of their names, which
// is the order a program with getters sees.
const CLOCK_FIELDS = ["hour", "microsecond", "millisecond", "minute", "nanosecond", "second"];
const DATE_FIELDS = ["day", "month", "monthCode", "year"];
const MONTH_FIELDS = ["month", "monthCode", "year"];
const DATE_TIME_FIELDS = ["day", "hour", "microsecond", "millisecond", "minute", "month", "monthCode", "nanosecond", "second", "year"];
const DATE_TIME_OFFSET = ["day", "hour", "microsecond", "millisecond", "minute", "month", "monthCode", "nanosecond", "offset", "second", "year"];
const DATE_TIME_ZONE = ["day", "hour", "microsecond", "millisecond", "minute", "month", "monthCode", "nanosecond", "offset", "second", "timeZone", "year"];
const MONTH_CODE = $RegExp("^M(\\d\\d)(L?)$");
function readField(name, v) {
    switch (name) {
        case "day": case "month": return toPositiveInteger(v, name);
        case "monthCode": {
            const text = toText(v, "monthCode");
            if (!MONTH_CODE.test(text) || text === "M00") $ThrowRangeError(`'${text}' is not a monthCode`);
            return text;
        }
        case "offset": {
            const text = toText(v, "offset");
            if (parseOffset(text) === undefined) $ThrowRangeError(`'${text}' is not an offset from UTC`);
            return text;
        }
        case "timeZone": return toZone(v);
    }
    return toInteger(v, name);
}
// Those of `names` that `v` has; `any` says whether there were any.
function readFields(v, names) {
    const f = { any: false };
    for (let i = 0; i < names.length; i++) {
        const x = v[names[i]];
        if (x === undefined) continue;
        f.any = true;
        f[names[i]] = readField(names[i], x);
    }
    return f;
}
// The fields with() is given, at least one of which it knows.
function readChanges(v, names) {
    const f = readFields(withFields(v), names);
    if (!f.any) $ThrowTypeError("with needs at least one of " + names.join(", "));
    return f;
}
// { y, m, d } of fields read, what they lack taken from `base` ({} for none).
function resolveFields(f, base) {
    const y = required(f.year === undefined ? base.y : f.year, "year");
    const d = required(f.day === undefined ? base.d : f.day, "day");
    if (f.monthCode === undefined) return { y, m: required(f.month === undefined ? base.m : f.month, "month"), d };
    const m = +f.monthCode.slice(1, 3);
    if (m > 12 || f.monthCode.length > 3) $ThrowRangeError(`the ISO calendar has no month ${f.monthCode}`);
    if (f.month !== undefined && f.month !== m) $ThrowRangeError(`month ${f.month} and monthCode ${f.monthCode} disagree`);
    return { y, m, d };
}
function resolveDate(f, base, overflow) {
    const r = resolveFields(f, base);
    return regulateDate(r.y, r.m, r.d, overflow);
}
// The six fields of a time, what `f` lacks taken from `base`.
function clockIn(f, base) { return CLOCK.map((name, i) => f[name] === undefined ? base[i] : f[name]); }
function clockOf(ns) { return [4, 5, 6, 7, 8, 9].map((u) => timePart(ns, u)); }
function clockNs(c, overflow) { return regulateTime(c[0], c[1], c[2], c[3], c[4], c[5], overflow); }
// A constructor's time arguments, which are never constrained.
function clockArguments(args) {
    return clockNs(args.map((x, i) => x === undefined ? 0 : toInteger(x, CLOCK[i])), "reject");
}

// ---- Temporal.PlainDate

let isDate, dayOfDate;
class PlainDate {
    #day;
    static {
        isDate = (v) => isObject(v) && #day in v;
        dayOfDate = (d) => d.#day;
    }
    constructor(isoYear, isoMonth, isoDay, calendar = undefined) {
        const y = toInteger(isoYear, "year"), m = toInteger(isoMonth, "month"), d = toInteger(isoDay, "day");
        checkCalendar(calendar);
        this.#day = regulateDate(y, m, d, "reject");
    }
    static from(item, options = undefined) { return dateAt(dayOfDate(toDate(item, options))); }
    static compare(one, two) { return sign(dayOfDate(toDate(one)) - dayOfDate(toDate(two))); }
    get calendarId() { return this.#day === undefined ? undefined : "iso8601"; }
    get era() { return this.#day === undefined ? undefined : undefined; }
    get eraYear() { return this.#day === undefined ? undefined : undefined; }
    get year() { return civil(this.#day).y; }
    get month() { return civil(this.#day).m; }
    get monthCode() { return "M" + pad(civil(this.#day).m, 2); }
    get day() { return civil(this.#day).d; }
    get dayOfWeek() { return dayOfWeek(this.#day); }
    get dayOfYear() { return dayOfYear(this.#day); }
    get weekOfYear() { return weekOf(this.#day).week; }
    get yearOfWeek() { return weekOf(this.#day).year; }
    get daysInWeek() { return this.#day === undefined ? 0 : 7; }
    get daysInMonth() { const c = civil(this.#day); return daysInMonth(c.y, c.m); }
    get daysInYear() { return leap(civil(this.#day).y) ? 366 : 365; }
    get monthsInYear() { return this.#day === undefined ? 0 : 12; }
    get inLeapYear() { return leap(civil(this.#day).y); }
    with(like, options = undefined) {
        const f = readChanges(like, DATE_FIELDS), overflow = overflowOption(options);
        return dateAt(resolveDate(f, civil(this.#day), overflow));
    }
    withCalendar(calendar) { toCalendar(required(calendar, "calendar")); return dateAt(this.#day); }
    add(duration, options = undefined) { return dateAt(movedDate(this.#day, duration, 1, options)); }
    subtract(duration, options = undefined) { return dateAt(movedDate(this.#day, duration, -1, options)); }
    until(other, options = undefined) { return dateDifference(this.#day, dayOfDate(toDate(other)), options, false); }
    since(other, options = undefined) { return dateDifference(this.#day, dayOfDate(toDate(other)), options, true); }
    equals(other) { return this.#day === dayOfDate(toDate(other)); }
    toPlainDateTime(time = undefined) { return dateTimeAt(this.#day, time === undefined ? 0 : nsOfTime(toTime(time))); }
    toPlainYearMonth() { const c = civil(this.#day); return yearMonthAt(c.y, c.m); }
    toPlainMonthDay() { const c = civil(this.#day); return monthDayAt(c.m, c.d); }
    toZonedDateTime(item) {
        let zone = item, time;
        if (isObject(item) && !isZoned(item)) {
            zone = item.timeZone;
            if (zone === undefined) zone = item;
            else time = item.plainTime;
        }
        zone = toZone(zone);
        const at = time === undefined ? startOfDay(zone, this.#day) : instantFor(zone, this.#day, nsOfTime(toTime(time)), "compatible");
        return zonedAt(at.day, at.ns, zone);
    }
    toString(options = undefined) { return dateText(this.#day) + calendarText(optionsOf(options)); }
    toJSON() { return dateText(this.#day); }
    toLocaleString(locales = undefined, options = undefined) { return localeText(this.#day, 0, "UTC", locales, options, "date"); }
    valueOf() { refuseOrder("PlainDate"); }
}
function dateAt(day) {
    const c = civil(day);
    return new PlainDate(c.y, c.m, c.d);
}
function toDate(v, options) {
    if (isObject(v)) {
        let day;
        if (isDate(v)) day = dayOfDate(v);
        else if (isDateTime(v)) day = dateTimeOf(v).day;
        else if (isZoned(v)) day = localOf(zonedOf(v)).day;
        if (day !== undefined) {
            overflowOption(options);
            return dateAt(day);
        }
        toCalendar(v.calendar);
        const f = readFields(v, DATE_FIELDS), overflow = overflowOption(options);
        return dateAt(resolveDate(f, {}, overflow));
    }
    const p = parsePlain(toStringStrict(v, "a date"), "a plain date");
    overflowOption(options);
    return dateAt(checkDay(p.day));
}
function movedDate(day, duration, by, options) {
    const f = fieldsOf(toDuration(duration)).map((x) => x * by);
    const overflow = overflowOption(options);
    return addToDate(day, f[0], f[1], f[2], f[3] + $Number(timeSpan(f, HOUR) / NS_DAY_BIG), overflow);
}
function dateDifference(from, to, options, since) {
    const o = differenceOptions(options, YEAR, DAY, DAY, DAY, since);
    const d = untilDate(from, to, o.largest);
    let s = span(d.years, d.months, d.weeks, d.days, 0n);
    if (from !== to && (o.smallest !== DAY || o.increment !== 1)) s = roundSpan(s, exactOf(to, 0), from, 0, null, o, false);
    const out = fromSpan(s, DAY);
    return since ? out.negated() : out;
}

// ---- Temporal.PlainTime

let isTime, nsOfTime;
class PlainTime {
    #ns;
    static {
        isTime = (v) => isObject(v) && #ns in v;
        nsOfTime = (t) => t.#ns;
    }
    constructor(hour = undefined, minute, second, millisecond, microsecond, nanosecond) {
        this.#ns = clockArguments([hour, minute, second, millisecond, microsecond, nanosecond]);
    }
    static from(item, options = undefined) { return timeAt(nsOfTime(toTime(item, options))); }
    static compare(one, two) { return sign(nsOfTime(toTime(one)) - nsOfTime(toTime(two))); }
    get hour() { return timePart(this.#ns, HOUR); }
    get minute() { return timePart(this.#ns, MINUTE); }
    get second() { return timePart(this.#ns, SECOND); }
    get millisecond() { return timePart(this.#ns, 7); }
    get microsecond() { return timePart(this.#ns, 8); }
    get nanosecond() { return timePart(this.#ns, 9); }
    with(like, options = undefined) {
        const f = readChanges(like, CLOCK_FIELDS), overflow = overflowOption(options);
        return timeAt(clockNs(clockIn(f, clockOf(this.#ns)), overflow));
    }
    add(duration) { return timeAt(movedTime(this.#ns, duration, 1)); }
    subtract(duration) { return timeAt(movedTime(this.#ns, duration, -1)); }
    until(other, options = undefined) { return timeDifference(this.#ns, nsOfTime(toTime(other)), options, false); }
    since(other, options = undefined) { return timeDifference(this.#ns, nsOfTime(toTime(other)), options, true); }
    round(options) {
        const o = roundOptions(options, HOUR);
        return timeAt(roundUp(this.#ns, UNIT_NS[o.smallest] * o.increment, o.mode) % NS_DAY);
    }
    equals(other) { return this.#ns === nsOfTime(toTime(other)); }
    toString(options = undefined) {
        const p = precisionOptions(optionsOf(options));
        return timeText(roundUp(this.#ns, p.increment, p.mode) % NS_DAY, p.digits);
    }
    toJSON() { return timeText(this.#ns, "auto"); }
    toLocaleString(locales = undefined, options = undefined) { return localeText(0, this.#ns, "UTC", locales, options, "time"); }
    valueOf() { refuseOrder("PlainTime"); }
}
function timeAt(ns) {
    const c = clockOf(ns);
    return new PlainTime(c[0], c[1], c[2], c[3], c[4], c[5]);
}
function toTime(v, options) {
    if (isObject(v)) {
        const ns = isTime(v) ? nsOfTime(v) : isDateTime(v) ? dateTimeOf(v).ns : isZoned(v) ? localOf(zonedOf(v)).ns : undefined;
        if (ns !== undefined) {
            overflowOption(options);
            return timeAt(ns);
        }
        const f = readFields(v, CLOCK_FIELDS);
        if (!f.any) $ThrowTypeError("a time needs at least one of " + CLOCK.join(", "));
        const overflow = overflowOption(options);
        return timeAt(clockNs(clockIn(f, NO_CLOCK), overflow));
    }
    const text = toStringStrict(v, "a time");
    const ns = parseTime(text);
    overflowOption(options);
    return timeAt(ns);
}
function parseTime(text) {
    if (TIME_ONLY.test(text)) {
        // What could also be a month and a day, or a year and a month, needs its T.
        const body = bodyOf(text);
        if (body[0] !== "T" && body[0] !== "t" && ($Try(parseYearMonth, body) !== undefined || $Try(parseMonthDay, body) !== undefined))
            $ThrowRangeError(`'${text}' could be a date; put a T before a time`);
        return parseTimeOnly(text).ns;
    }
    const p = parseDateTime(text, "a time");
    if (p.offset === "Z") $ThrowRangeError(`'${text}' is an exact time (Z), not a plain time`);
    if (p.ns === undefined) $ThrowRangeError(`'${text}' has no time`);
    return p.ns;
}
function movedTime(ns, duration, by) {
    return addExact(0, ns, $BigInt(by) * timeSpan(fieldsOf(toDuration(duration)), HOUR)).ns;
}
function timeDifference(from, to, options, since) {
    const o = differenceOptions(options, HOUR, NANOSECOND, NANOSECOND, HOUR, since);
    const t = roundBig($BigInt(to - from), UNIT_NS_BIG[o.smallest] * $BigInt(o.increment), o.mode);
    return fromSpan(span(0, 0, 0, 0, since ? -t : t), o.largest);
}
// round()'s options for a point in time: { smallest, increment, mode }.
function roundOptions(options, first) {
    if (options === undefined) $ThrowTypeError("round needs a smallestUnit");
    const o = typeof options === "string" ? { smallestUnit: options } : optionsOf(options);
    const increment = incrementOption(o);
    const mode = modeOption(o, "halfExpand");
    const smallest = checkUnit(unitOption(o, "smallestUnit"), "smallestUnit", first, NANOSECOND, false);
    if (smallest === NONE) $ThrowRangeError("smallestUnit is required");
    if (smallest === DAY) checkIncrement(increment, 1, true);
    else checkIncrement(increment, UNIT_LIMIT[smallest], false);
    return { smallest, increment, mode };
}

// ---- Temporal.PlainDateTime

let isDateTime, dateTimeOf;
class PlainDateTime {
    #day;
    #ns;
    static {
        isDateTime = (v) => isObject(v) && #ns in v;
        dateTimeOf = (v) => ({ day: v.#day, ns: v.#ns });
    }
    constructor(isoYear, isoMonth, isoDay, hour = undefined, minute, second, millisecond, microsecond, nanosecond, calendar) {
        const y = toInteger(isoYear, "year"), m = toInteger(isoMonth, "month"), d = toInteger(isoDay, "day");
        this.#ns = clockArguments([hour, minute, second, millisecond, microsecond, nanosecond]);
        checkCalendar(calendar);
        this.#day = regulateDate(y, m, d, "reject");
        checkDateTime(this.#day, this.#ns);
    }
    static from(item, options = undefined) { const t = toDateTime(item, options); return dateTimeAt(t.day, t.ns); }
    static compare(one, two) {
        const a = toDateTime(one), b = toDateTime(two);
        return compareExact(a.day, a.ns, b.day, b.ns);
    }
    get calendarId() { return this.#ns === undefined ? undefined : "iso8601"; }
    get era() { return this.#ns === undefined ? undefined : undefined; }
    get eraYear() { return this.#ns === undefined ? undefined : undefined; }
    get year() { return civil(this.#day).y; }
    get month() { return civil(this.#day).m; }
    get monthCode() { return "M" + pad(civil(this.#day).m, 2); }
    get day() { return civil(this.#day).d; }
    get hour() { return timePart(this.#ns, HOUR); }
    get minute() { return timePart(this.#ns, MINUTE); }
    get second() { return timePart(this.#ns, SECOND); }
    get millisecond() { return timePart(this.#ns, 7); }
    get microsecond() { return timePart(this.#ns, 8); }
    get nanosecond() { return timePart(this.#ns, 9); }
    get dayOfWeek() { return dayOfWeek(this.#day); }
    get dayOfYear() { return dayOfYear(this.#day); }
    get weekOfYear() { return weekOf(this.#day).week; }
    get yearOfWeek() { return weekOf(this.#day).year; }
    get daysInWeek() { return this.#ns === undefined ? 0 : 7; }
    get daysInMonth() { const c = civil(this.#day); return daysInMonth(c.y, c.m); }
    get daysInYear() { return leap(civil(this.#day).y) ? 366 : 365; }
    get monthsInYear() { return this.#ns === undefined ? 0 : 12; }
    get inLeapYear() { return leap(civil(this.#day).y); }
    with(like, options = undefined) {
        const f = readChanges(like, DATE_TIME_FIELDS), overflow = overflowOption(options);
        const day = resolveDate(f, civil(this.#day), overflow);
        return dateTimeAt(day, clockNs(clockIn(f, clockOf(this.#ns)), overflow));
    }
    withPlainTime(time = undefined) { return dateTimeAt(this.#day, time === undefined ? 0 : nsOfTime(toTime(time))); }
    withCalendar(calendar) { toCalendar(required(calendar, "calendar")); return dateTimeAt(this.#day, this.#ns); }
    add(duration, options = undefined) { return movedDateTime(this.#day, this.#ns, duration, 1, options); }
    subtract(duration, options = undefined) { return movedDateTime(this.#day, this.#ns, duration, -1, options); }
    until(other, options = undefined) { return dateTimeDifference(this.#day, this.#ns, toDateTime(other), options, false); }
    since(other, options = undefined) { return dateTimeDifference(this.#day, this.#ns, toDateTime(other), options, true); }
    round(options) {
        const o = roundOptions(options, DAY);
        const ns = roundUp(this.#ns, UNIT_NS[o.smallest] * o.increment, o.mode);
        return ns >= NS_DAY ? dateTimeAt(this.#day + 1, 0) : dateTimeAt(this.#day, ns);
    }
    equals(other) { const o = toDateTime(other); return this.#day === o.day && this.#ns === o.ns; }
    toPlainDate() { return dateAt(this.#day); }
    toPlainTime() { return timeAt(this.#ns); }
    toZonedDateTime(timeZone, options = undefined) {
        const zone = toZone(timeZone);
        const at = instantFor(zone, this.#day, this.#ns, disambiguationOption(optionsOf(options)));
        return zonedAt(at.day, at.ns, zone);
    }
    toString(options = undefined) { return this.#text(options); }
    #text(options) {
        const o = optionsOf(options);
        const calendar = calendarText(o);
        const p = precisionOptions(o);
        const ns = roundUp(this.#ns, p.increment, p.mode);
        const at = ns >= NS_DAY ? { day: this.#day + 1, ns: 0 } : { day: this.#day, ns };
        checkDateTime(at.day, at.ns);
        return `${dateText(at.day)}T${timeText(at.ns, p.digits)}${calendar}`;
    }
    toJSON() { return this.#text(undefined); }
    toLocaleString(locales = undefined, options = undefined) { return localeText(this.#day, this.#ns, "UTC", locales, options, "both"); }
    valueOf() { refuseOrder("PlainDateTime"); }
}
function dateTimeAt(day, ns) {
    const c = civil(day), t = clockOf(ns);
    return new PlainDateTime(c.y, c.m, c.d, t[0], t[1], t[2], t[3], t[4], t[5]);
}
// { day, ns } of anything a PlainDateTime can be made from.
function toDateTime(v, options) {
    if (isObject(v)) {
        const at = isDateTime(v) ? dateTimeOf(v) : isZoned(v) ? localOf(zonedOf(v)) : isDate(v) ? { day: dayOfDate(v), ns: 0 } : undefined;
        if (at !== undefined) {
            overflowOption(options);
            return at;
        }
        toCalendar(v.calendar);
        const f = readFields(v, DATE_TIME_FIELDS), overflow = overflowOption(options);
        const day = resolveDate(f, {}, overflow), ns = clockNs(clockIn(f, NO_CLOCK), overflow);
        checkDateTime(day, ns);
        return { day, ns };
    }
    const p = parsePlain(toStringStrict(v, "a date and time"), "a plain date and time");
    overflowOption(options);
    const ns = p.ns === undefined ? 0 : p.ns;
    checkDateTime(p.day, ns);
    return { day: p.day, ns };
}
function movedDateTime(day, ns, duration, by, options) {
    const f = fieldsOf(toDuration(duration)).map((x) => x * by);
    const overflow = overflowOption(options);
    const at = addExact(0, ns, timeSpan(f, HOUR));
    return dateTimeAt(addToDate(day, f[0], f[1], f[2], f[3] + at.day, overflow), at.ns);
}
function dateTimeDifference(day, ns, to, options, since) {
    const o = differenceOptions(options, YEAR, NANOSECOND, NANOSECOND, DAY, since);
    if (day === to.day && ns === to.ns) return makeDuration([0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
    let s = untilDateTime(day, ns, to.day, to.ns, o.largest);
    if (!isPlainRounding(o)) s = roundSpan(s, exactOf(to.day, to.ns), day, ns, null, o, false);
    const out = fromSpan(s, o.largest);
    return since ? out.negated() : out;
}

// ---- Temporal.PlainYearMonth

let isYearMonth, firstOf;
class PlainYearMonth {
    #y;
    #m;
    #d;
    static {
        isYearMonth = (v) => isObject(v) && #m in v;
        firstOf = (v) => ({ y: v.#y, m: v.#m, d: v.#d });
    }
    constructor(isoYear, isoMonth, calendar = undefined, referenceISODay) {
        const y = toInteger(isoYear, "year"), m = toInteger(isoMonth, "month");
        checkCalendar(calendar);
        const d = referenceISODay === undefined ? 1 : toInteger(referenceISODay, "referenceISODay");
        if (m < 1 || m > 12 || d < 1 || d > daysInMonth(y, m)) $ThrowRangeError(`${y}-${m} is not a month`);
        checkMonth({ y, m });
        this.#y = y;
        this.#m = m;
        this.#d = d;
    }
    static from(item, options = undefined) { const f = toYearMonth(item, options); return new PlainYearMonth(f.y, f.m, "iso8601", f.d); }
    static compare(one, two) {
        const a = toYearMonth(one), b = toYearMonth(two);
        return sign((a.y - b.y) * 12 + a.m - b.m) || sign(a.d - b.d);
    }
    get calendarId() { return this.#y === undefined ? undefined : "iso8601"; }
    get era() { return this.#y === undefined ? undefined : undefined; }
    get eraYear() { return this.#y === undefined ? undefined : undefined; }
    get year() { return this.#y; }
    get month() { return this.#m; }
    get monthCode() { return "M" + pad(this.#m, 2); }
    get daysInMonth() { return daysInMonth(this.#y, this.#m); }
    get daysInYear() { return leap(this.#y) ? 366 : 365; }
    get monthsInYear() { return this.#y === undefined ? 0 : 12; }
    get inLeapYear() { return leap(this.#y); }
    with(like, options = undefined) {
        const f = readChanges(like, MONTH_FIELDS), overflow = overflowOption(options);
        const r = resolveFields(f, { y: this.#y, m: this.#m, d: 1 });
        return yearMonthAt(r.y, regulateMonth(r.m, overflow));
    }
    add(duration, options = undefined) { return movedMonth(this.#y, this.#m, duration, 1, options); }
    subtract(duration, options = undefined) { return movedMonth(this.#y, this.#m, duration, -1, options); }
    until(other, options = undefined) { return monthDifference(this.#y, this.#m, toYearMonth(other), options, false); }
    since(other, options = undefined) { return monthDifference(this.#y, this.#m, toYearMonth(other), options, true); }
    equals(other) { const o = toYearMonth(other); return this.#y === o.y && this.#m === o.m && this.#d === o.d; }
    toPlainDate(item) {
        if (!isObject(item)) $ThrowTypeError("toPlainDate takes { day }");
        return dateAt(regulateDate(this.#y, this.#m, toPositiveInteger(required(item.day, "day"), "day"), "constrain"));
    }
    toString(options = undefined) { return this.#text(options); }
    #text(options) {
        const calendar = calendarText(optionsOf(options));
        const s = `${yearText(this.#y)}-${pad(this.#m, 2)}`;
        return calendar === "" ? s : `${s}-${pad(this.#d, 2)}${calendar}`;
    }
    toJSON() { return this.#text(undefined); }
    toLocaleString(locales = undefined, options = undefined) { return localeText(dayOf(this.#y, this.#m, 1), 0, "UTC", locales, options, "month"); }
    valueOf() { refuseOrder("PlainYearMonth"); }
}
function yearMonthAt(y, m) { return new PlainYearMonth(y, m); }
function regulateMonth(m, overflow) {
    if (overflow === "reject" && (m < 1 || m > 12)) $ThrowRangeError(`${m} is not a month`);
    return max(1, min(12, m));
}
function toYearMonth(v, options) {
    if (isObject(v)) {
        if (isYearMonth(v)) {
            overflowOption(options);
            return firstOf(v);
        }
        toCalendar(v.calendar);
        const f = readFields(v, MONTH_FIELDS), overflow = overflowOption(options);
        const r = resolveFields(f, { d: 1 });
        return checkMonth({ y: r.y, m: regulateMonth(r.m, overflow), d: 1 });
    }
    const text = toStringStrict(v, "a year and month");
    let r;
    if (YEAR_MONTH.test(text)) {
        r = parseYearMonth(text);
        checkCalendar(r.calendar);
    } else r = civil(parsePlain(text, "a plain year and month").day);
    overflowOption(options);
    return checkMonth({ y: r.y, m: r.m, d: 1 });
}
// Has a day a PlainDate can be.
function checkMonth(r) {
    if (r.y * 12 + r.m < -271821 * 12 + 4 || r.y * 12 + r.m > 275760 * 12 + 9) $ThrowRangeError("the month is outside Temporal's range");
    return r;
}
function movedMonth(y, m, duration, by, options) {
    const f = fieldsOf(toDuration(duration)).map((x) => x * by);
    overflowOption(options);
    if (f[2] !== 0 || f[3] !== 0 || timeSpan(f, HOUR) !== 0n) $ThrowRangeError("only years and months can be added to a PlainYearMonth");
    checkDay(dayOf(y, m, 1));
    const m0 = (y + f[0]) * 12 + m - 1 + f[1];
    return yearMonthAt(floorDiv(m0, 12), mod(m0, 12) + 1);
}
function monthDifference(y, m, to, options, since) {
    const o = differenceOptions(options, YEAR, MONTH, MONTH, YEAR, since);
    const from = dayOf(y, m, 1), end = dayOf(to.y, to.m, 1);
    if (from === end) return fromSpan(span(0, 0, 0, 0, 0n), DAY);
    checkDay(from);
    checkDay(end);
    const d = untilDate(from, end, o.largest);
    let s = span(d.years, d.months, 0, 0, 0n);
    if (o.smallest !== MONTH || o.increment !== 1) s = roundSpan(s, exactOf(end, 0), from, 0, null, o, false);
    const out = fromSpan(s, DAY);
    return since ? out.negated() : out;
}

// ---- Temporal.PlainMonthDay

let isMonthDay, monthDayOf;
class PlainMonthDay {
    #m;
    #d;
    #y;
    static {
        isMonthDay = (v) => isObject(v) && #d in v;
        monthDayOf = (v) => ({ y: v.#y, m: v.#m, d: v.#d });
    }
    constructor(isoMonth, isoDay, calendar = undefined, referenceISOYear) {
        const m = toInteger(isoMonth, "month"), d = toInteger(isoDay, "day");
        checkCalendar(calendar);
        const y = referenceISOYear === undefined ? 1972 : toInteger(referenceISOYear, "referenceISOYear");
        regulateDate(y, m, d, "reject");
        this.#m = m;
        this.#d = d;
        this.#y = y;
    }
    static from(item, options = undefined) { const f = toMonthDay(item, options); return new PlainMonthDay(f.m, f.d, "iso8601", f.y); }
    get calendarId() { return this.#d === undefined ? undefined : "iso8601"; }
    get monthCode() { return "M" + pad(this.#m, 2); }
    get day() { return this.#d; }
    with(like, options = undefined) {
        const f = readChanges(like, DATE_FIELDS), overflow = overflowOption(options);
        return monthDayIn(resolveFields(f, { y: 1972, m: this.#m, d: this.#d }), overflow);
    }
    equals(other) { const o = toMonthDay(other); return this.#m === o.m && this.#d === o.d && this.#y === o.y; }
    toPlainDate(item) {
        if (!isObject(item)) $ThrowTypeError("toPlainDate takes { year }");
        return dateAt(regulateDate(toInteger(required(item.year, "year"), "year"), this.#m, this.#d, "constrain"));
    }
    toString(options = undefined) { return this.#text(options); }
    #text(options) {
        const calendar = calendarText(optionsOf(options));
        const s = `${pad(this.#m, 2)}-${pad(this.#d, 2)}`;
        return calendar === "" ? s : `${yearText(this.#y)}-${s}${calendar}`;
    }
    toJSON() { return this.#text(undefined); }
    toLocaleString(locales = undefined, options = undefined) { return localeText(dayOf(1972, this.#m, this.#d), 0, "UTC", locales, options, "monthDay"); }
    valueOf() { refuseOrder("PlainMonthDay"); }
}
function monthDayAt(m, d) { return new PlainMonthDay(m, d); }
// The month and day of a record: its year only says whether February has a 29th.
function monthDayIn(f, overflow) {
    const r = regulateMonthDay(f.y, f.m, f.d, overflow);
    return monthDayAt(r.m, r.d);
}
function toMonthDay(v, options) {
    if (isObject(v)) {
        if (isMonthDay(v)) {
            overflowOption(options);
            return monthDayOf(v);
        }
        toCalendar(v.calendar);
        const f = readFields(v, DATE_FIELDS), overflow = overflowOption(options);
        return monthDayOf(monthDayIn(resolveFields(f, { y: 1972 }), overflow));
    }
    const text = toStringStrict(v, "a month and day");
    let r;
    if (MONTH_DAY.test(text)) {
        r = parseMonthDay(text);
        checkCalendar(r.calendar);
    } else r = civil(parsePlain(text, "a plain month and day").day);
    overflowOption(options);
    return { y: 1972, m: r.m, d: r.d };
}

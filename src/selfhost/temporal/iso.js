// Temporal's arithmetic: ISO dates as day numbers, times as nanoseconds of a
// day, spans of time as BigInt nanoseconds, rounding, units, options and the
// ISO 8601 grammar. In the self-host dialect (src/lower/lower_selfhost.cpp).
//
// A date is its days since 1970-01-01 (`day`), a time its nanoseconds since
// midnight (`ns`, under 2^53), and an exact time the pair of them in UTC, `ns`
// always in [0, NS_DAY). Only what has no such bound is a BigInt.
"use strict";

const NS_DAY = 86400000000000;
const NS_DAY_BIG = 86400000000000n;
const MAX_DAY = 100000000;   // an exact time's last day, and its first negated

const UNITS = ["year", "month", "week", "day", "hour", "minute", "second", "millisecond", "microsecond", "nanosecond"];
const FIELDS = ["years", "months", "weeks", "days", "hours", "minutes", "seconds", "milliseconds", "microseconds", "nanoseconds"];
const YEAR = 0, MONTH = 1, WEEK = 2, DAY = 3, HOUR = 4, MINUTE = 5, SECOND = 6, NANOSECOND = 9;
// A unit's nanoseconds, from the day down, by its place in UNITS.
const UNIT_NS = [0, 0, 0, 86400000000000, 3600000000000, 60000000000, 1000000000, 1000000, 1000, 1];
const UNIT_NS_BIG = [0n, 0n, 0n, 86400000000000n, 3600000000000n, 60000000000n, 1000000000n, 1000000n, 1000n, 1n];
// The largest rounding increment a unit takes is under this.
const UNIT_LIMIT = [0, 0, 0, 0, 24, 60, 60, 1000, 1000, 1000];

// ---- numbers

function trunc(x) { return x - x % 1; }
function floorDiv(a, b) {
    const r = a % b;
    const q = (a - r) / b;
    return r !== 0 && r < 0 !== b < 0 ? q - 1 : q;
}
function mod(a, b) { const r = a % b; return r < 0 ? r + b : r + 0; }
function sign(x) { return x > 0 ? 1 : x < 0 ? -1 : 0; }
function abs(x) { return x < 0 ? -x : x; }
function max(a, b) { return a > b ? a : b; }
function min(a, b) { return a < b ? a : b; }
function isObject(v) { return typeof v === "object" && v !== null || typeof v === "function"; }

// ToIntegerWithTruncation.
function toInteger(v, name) {
    const n = +v;
    if (!(n - n === 0)) $ThrowRangeError(`${name} must be a finite number`);
    return trunc(n) + 0;
}
function toPositiveInteger(v, name) {
    const n = toInteger(v, name);
    if (n < 1) $ThrowRangeError(`${name} must be positive`);
    return n;
}
// ToIntegerIfIntegral.
function toIntegral(v, name) {
    const n = +v;
    if (!(n - n === 0) || n % 1 !== 0) $ThrowRangeError(`${name} must be an integer`);
    return n + 0;
}
function toStringStrict(v, what) {
    if (typeof v !== "string") $ThrowTypeError(`${what} must be a string`);
    return v;
}
// ToPrimitive with hint string, which must give one.
function toText(v, what) { return toStringStrict(isObject(v) ? $ToPrimitive(v) : v, what); }
function pad(n, width) {
    let s = `${n}`;
    while (s.length < width) s = "0" + s;
    return s;
}

// ---- dates

function leap(y) { return y % 4 === 0 && (y % 100 !== 0 || y % 400 === 0); }
function daysInMonth(y, m) {
    return m === 2 ? (leap(y) ? 29 : 28) : m === 4 || m === 6 || m === 9 || m === 11 ? 30 : 31;
}
// The day number of a date, its month in 1..12; `d` may be any integer.
function dayOf(y, m, d) {
    const yy = m <= 2 ? y - 1 : y;
    const era = floorDiv(yy, 400);
    const yoe = yy - era * 400;
    const doy = floorDiv(153 * (m > 2 ? m - 3 : m + 9) + 2, 5) + d - 1;
    return era * 146097 + yoe * 365 + floorDiv(yoe, 4) - floorDiv(yoe, 100) + doy - 719468;
}
// { y, m, d } of a day number.
function civil(day) {
    const z = day + 719468;
    const era = floorDiv(z, 146097);
    const doe = z - era * 146097;
    const yoe = floorDiv(doe - floorDiv(doe, 1460) + floorDiv(doe, 36524) - floorDiv(doe, 146096), 365);
    const doy = doe - (365 * yoe + floorDiv(yoe, 4) - floorDiv(yoe, 100));
    const mp = floorDiv(5 * doy + 2, 153);
    const m = mp < 10 ? mp + 3 : mp - 9;
    return { y: yoe + era * 400 + (m <= 2 ? 1 : 0), m, d: doy - floorDiv(153 * mp + 2, 5) + 1 };
}
// RegulateISODate: { m, d }, whatever the year.
function regulateMonthDay(y, m, d, overflow) {
    if (overflow === "reject") {
        if (m < 1 || m > 12 || d < 1 || d > daysInMonth(y, m)) $ThrowRangeError(`${y}-${m}-${d} is not a date`);
        return { m, d };
    }
    m = max(1, min(12, m));
    return { m, d: max(1, min(daysInMonth(y, m), d)) };
}
// The same, answering the day number of a date Temporal can have.
function regulateDate(y, m, d, overflow) {
    const r = regulateMonthDay(y, m, d, overflow);
    if (abs(y) > 280000) $ThrowRangeError("the date is outside Temporal's range");
    return checkDay(dayOf(y, r.m, r.d));
}
// ISODateWithinLimits: a day either side of what an exact time can name.
function checkDay(day) {
    if (!(day >= -MAX_DAY - 1 && day <= MAX_DAY)) $ThrowRangeError("the date is outside Temporal's range");
    return day;
}
// ISODateTimeWithinLimits: less than a day outside the exact times.
function checkDateTime(day, ns) {
    if (!(day >= -MAX_DAY - 1 && day <= MAX_DAY) || day === -MAX_DAY - 1 && ns === 0)
        $ThrowRangeError("the date and time are outside Temporal's range");
}
function checkInstant(day, ns) {
    if (!(day >= -MAX_DAY && (day < MAX_DAY || day === MAX_DAY && ns === 0)))
        $ThrowRangeError("the exact time is outside Temporal's range");
}
// CalendarDateAdd.
function addToDate(day, years, months, weeks, days, overflow) {
    if (years !== 0 || months !== 0) {
        const c = civil(day);
        const m0 = c.m - 1 + months;
        day = regulateDate(c.y + years + floorDiv(m0, 12), mod(m0, 12) + 1, c.d, overflow);
    }
    return checkDay(day + 7 * weeks + days);
}
// CalendarDateUntil: { years, months, weeks, days } from one day to another.
function untilDate(from, to, largest) {
    const out = { years: 0, months: 0, weeks: 0, days: to - from };
    if (largest <= MONTH && from !== to) {
        const a = civil(from), b = civil(to);
        const s = sign(to - from);
        let months = (b.y - a.y) * 12 + b.m - a.m;
        if (s * (a.d - b.d) > 0) months -= s;
        if (largest === YEAR) {
            out.years = trunc(months / 12) + 0;
            months = months % 12 + 0;
        }
        out.months = months;
        out.days = to - addToDate(from, out.years, months, 0, 0, "constrain");
    }
    if (largest === WEEK) {
        out.weeks = trunc(out.days / 7) + 0;
        out.days = out.days % 7 + 0;
    }
    return out;
}
function dayOfWeek(day) { return mod(day + 3, 7) + 1; }
function dayOfYear(day) { return day - dayOf(civil(day).y, 1, 1) + 1; }
// The ISO week the day is in, and the year that week is of.
function weekOf(day) {
    const thursday = day - dayOfWeek(day) + 4;
    const y = civil(thursday).y;
    return { week: floorDiv(thursday - dayOf(y, 1, 1), 7) + 1, year: y };
}

// ---- times

function timeOf(h, mi, s, ms, us, ns) { return ((h * 60 + mi) * 60 + s) * 1000000000 + ms * 1000000 + us * 1000 + ns; }
function regulateTime(h, mi, s, ms, us, ns, overflow) {
    if (overflow === "reject") {
        if (h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 59 || ms < 0 || ms > 999 || us < 0 || us > 999 || ns < 0 || ns > 999)
            $ThrowRangeError("a time field is out of range");
        return timeOf(h, mi, s, ms, us, ns);
    }
    return timeOf(max(0, min(23, h)), max(0, min(59, mi)), max(0, min(59, s)), max(0, min(999, ms)), max(0, min(999, us)), max(0, min(999, ns)));
}
function timePart(ns, unit) { return mod(floorDiv(ns, UNIT_NS[unit]), unit === HOUR ? 24 : UNIT_LIMIT[unit]); }
// An exact time `delta` nanoseconds (a BigInt) from another.
function addExact(day, ns, delta) {
    const total = $BigInt(ns) + delta;
    let days = total / NS_DAY_BIG;
    let rest = total % NS_DAY_BIG;
    if (rest < 0n) {
        rest += NS_DAY_BIG;
        days -= 1n;
    }
    return { day: day + $Number(days), ns: $Number(rest) };
}
// The same with a Number under 2^53, an offset from UTC.
function shift(day, ns, delta) {
    const total = ns + delta;
    return { day: day + floorDiv(total, NS_DAY), ns: mod(total, NS_DAY) };
}
function exactOf(day, ns) { return $BigInt(day) * NS_DAY_BIG + $BigInt(ns); }
function compareExact(d1, n1, d2, n2) { return d1 !== d2 ? sign(d1 - d2) : sign(n1 - n2); }

// ---- rounding

const MODES = ["ceil", "floor", "expand", "trunc", "halfCeil", "halfFloor", "halfExpand", "halfTrunc", "halfEven"];
function negateMode(mode) {
    return mode === "ceil" ? "floor" : mode === "floor" ? "ceil" : mode === "halfCeil" ? "halfFloor" : mode === "halfFloor" ? "halfCeil" : mode;
}
// Whether what is `part`, a positive share, of the way from one multiple to the
// next away from zero goes on to it. `cmp` is part's comparison with a half,
// `odd` whether the nearer multiple is odd.
function goesOut(mode, negative, cmp, odd) {
    switch (mode) {
        case "ceil": return !negative;
        case "floor": return negative;
        case "expand": return true;
        case "trunc": return false;
    }
    if (cmp !== 0) return cmp > 0;
    switch (mode) {
        case "halfCeil": return !negative;
        case "halfFloor": return negative;
        case "halfExpand": return true;
        case "halfTrunc": return false;
    }
    return odd;
}
function roundBig(x, increment, mode) {
    const negative = x < 0n;
    const size = negative ? -x : x;
    const part = size % increment;
    if (part === 0n) return x;
    let steps = size / increment;
    const twice = part * 2n;
    if (goesOut(mode, negative, twice > increment ? 1 : twice < increment ? -1 : 0, steps % 2n === 1n)) steps += 1n;
    return negative ? -(steps * increment) : steps * increment;
}
// Rounding a time of day or an exact time, which are never below zero for a
// rounding mode: "trunc" is always earlier, "expand" always later.
function roundUp(x, increment, mode) {
    const part = x % increment;
    if (part === 0) return x;
    const steps = (x - part) / increment;
    return (goesOut(mode, false, sign(part * 2 - increment), steps % 2 === 1) ? steps + 1 : steps) * increment;
}

// ---- options

function optionsOf(v) {
    if (v === undefined) return {};
    if (!isObject(v)) $ThrowTypeError("options must be an object or undefined");
    return v;
}
function stringOption(options, name, allowed, fallback) {
    const v = options[name];
    if (v === undefined) return fallback;
    const s = `${v}`;
    if (allowed !== null && allowed.indexOf(s) < 0) $ThrowRangeError(`${name} is one of ${allowed.join(", ")}, not '${s}'`);
    return s;
}
function overflowOption(options) { return stringOption(optionsOf(options), "overflow", ["constrain", "reject"], "constrain"); }
function modeOption(options, fallback) { return stringOption(options, "roundingMode", MODES, fallback); }
function incrementOption(options) {
    const v = options.roundingIncrement;
    if (v === undefined) return 1;
    const n = toInteger(v, "roundingIncrement");
    if (n < 1 || n > 1000000000) $ThrowRangeError("roundingIncrement must be from 1 to 1e9");
    return n;
}
// An increment must divide the next larger unit, and be less than it.
function checkIncrement(increment, limit, inclusive) {
    if (increment > (inclusive ? limit : limit - 1) || limit % increment !== 0)
        $ThrowRangeError(`roundingIncrement ${increment} does not divide ${limit} evenly`);
}
// A unit's place in UNITS, of its singular or plural name; `fallback` when the
// option is not there, AUTO for "auto". Whether it is a unit the operation
// takes is checkUnit's to say, once every option has been read.
const AUTO = -1, NONE = -2;
function unitOption(options, name) {
    const v = options[name];
    if (v === undefined) return NONE;
    const s = `${v}`;
    if (s === "auto") return AUTO;
    let i = UNITS.indexOf(s);
    if (i < 0) i = FIELDS.indexOf(s);
    if (i < 0) $ThrowRangeError(`${name} is one of ${UNITS.join(", ")}, not '${s}'`);
    return i;
}
function checkUnit(unit, name, first, last, auto) {
    if (unit === NONE || auto && unit === AUTO) return unit;
    if (unit < first || unit > last) $ThrowRangeError(`${name} is one of ${UNITS.slice(first, last + 1).join(", ")} here`);
    return unit;
}
// until and since: { largest, smallest, increment, mode }.
function differenceOptions(options, first, last, smallestDefault, largestDefault, since) {
    const o = optionsOf(options);
    let largest = unitOption(o, "largestUnit");
    const increment = incrementOption(o);
    let mode = modeOption(o, "trunc");
    let smallest = unitOption(o, "smallestUnit");
    checkUnit(largest, "largestUnit", first, last, true);
    checkUnit(smallest, "smallestUnit", first, last, false);
    if (since) mode = negateMode(mode);
    if (smallest === NONE) smallest = smallestDefault;
    if (largest < 0) largest = min(largestDefault, smallest);
    if (largest > smallest) $ThrowRangeError("largestUnit is smaller than smallestUnit");
    if (smallest >= HOUR) checkIncrement(increment, UNIT_LIMIT[smallest], false);
    return { largest, smallest, increment, mode };
}
// How many digits of a second toString gives. Its options are read in the
// order of their names, others among them, and judged by precisionOf:
// { digits: 0..9 | "auto" | "minute", increment, mode }.
function digitsOption(o) {
    const digits = o.fractionalSecondDigits;
    if (digits === undefined) return "auto";
    if (typeof digits === "number") {
        if (!(digits >= 0 && digits < 10)) $ThrowRangeError("fractionalSecondDigits is 'auto' or from 0 to 9");
        return trunc(digits);
    }
    if (`${digits}` !== "auto") $ThrowRangeError("fractionalSecondDigits is 'auto' or from 0 to 9");
    return "auto";
}
function precisionOf(digits, mode, unit) {
    checkUnit(unit, "smallestUnit", MINUTE, NANOSECOND, false);
    if (unit === MINUTE) return { digits: "minute", increment: UNIT_NS[MINUTE], mode };
    if (unit !== NONE) digits = (unit - SECOND) * 3;
    let increment = 1;
    if (digits !== "auto") for (let i = digits; i < 9; i++) increment *= 10;
    return { digits, increment, mode };
}
function precisionOptions(o) {
    const digits = digitsOption(o), mode = modeOption(o, "trunc");
    return precisionOf(digits, mode, unitOption(o, "smallestUnit"));
}

// ---- text

function yearText(y) { return y >= 0 && y <= 9999 ? pad(y, 4) : (y < 0 ? "-" : "+") + pad(abs(y), 6); }
function dateText(day) {
    const c = civil(day);
    return `${yearText(c.y)}-${pad(c.m, 2)}-${pad(c.d, 2)}`;
}
function fractionText(fraction, digits) {
    if (digits === 0 || digits === "auto" && fraction === 0) return "";
    let s = pad(fraction, 9);
    if (digits !== "auto") return "." + s.slice(0, digits);
    let end = 9;
    while (s[end - 1] === "0") end--;
    return "." + s.slice(0, end);
}
function timeText(ns, digits) {
    const s = `${pad(timePart(ns, HOUR), 2)}:${pad(timePart(ns, MINUTE), 2)}`;
    return digits === "minute" ? s : `${s}:${pad(timePart(ns, SECOND), 2)}${fractionText(ns % 1000000000, digits)}`;
}
function offsetText(ns) {
    const size = abs(ns);
    const s = `${ns < 0 ? "-" : "+"}${pad(floorDiv(size, UNIT_NS[HOUR]), 2)}:${pad(timePart(size, MINUTE), 2)}`;
    return size % UNIT_NS[MINUTE] === 0 ? s : `${s}:${pad(timePart(size, SECOND), 2)}${fractionText(size % 1000000000, "auto")}`;
}
function calendarText(options) {
    const show = stringOption(options, "calendarName", ["auto", "always", "never", "critical"], "auto");
    return show === "always" ? "[u-ca=iso8601]" : show === "critical" ? "[!u-ca=iso8601]" : "";
}

const TIME = "(\\d\\d)(?::?(\\d\\d)(?::?(\\d\\d)(?:[.,](\\d{1,9}))?)?)?";
const OFFSET = "[+-]\\d\\d(?::?\\d\\d(?::?\\d\\d(?:[.,]\\d{1,9})?)?)?";
const NOTES = "((?:\\[[^\\]]*\\])*)";
const DATE_TIME = $RegExp(`^([+-]\\d{6}|\\d{4})(?:-(\\d\\d)-(\\d\\d)|(\\d\\d)(\\d\\d))(?:[Tt ]${TIME}([Zz]|${OFFSET})?)?${NOTES}$`);
const TIME_ONLY = $RegExp(`^[Tt]?${TIME}([Zz]|${OFFSET})?${NOTES}$`);
const YEAR_MONTH = $RegExp(`^([+-]\\d{6}|\\d{4})-?(\\d\\d)${NOTES}$`);
const MONTH_DAY = $RegExp(`^(?:--)?(\\d\\d)-?(\\d\\d)${NOTES}$`);
const OFFSET_ONLY = $RegExp("^([+-])(\\d\\d)(?::?(\\d\\d)(?::?(\\d\\d)(?:[.,](\\d{1,9}))?)?)?$");
const DURATION = $RegExp("^([+-])?[Pp](?:(\\d+)[Yy])?(?:(\\d+)[Mm])?(?:(\\d+)[Ww])?(?:(\\d+)[Dd])?" +
    "(?:[Tt](?:(\\d+)(?:[.,](\\d{1,9}))?[Hh])?(?:(\\d+)(?:[.,](\\d{1,9}))?[Mm])?(?:(\\d+)(?:[.,](\\d{1,9}))?[Ss])?)?$");

function digitsOf(text) { return text === undefined ? 0 : +text; }
function fractionOf(text) {
    if (text === undefined) return 0;
    while (text.length < 9) text += "0";
    return +text;
}
function yearOf(text, whole) {
    if (text === "-000000") $ThrowRangeError(`'${whole}': there is no year -0`);
    return +text;
}
// What of a text comes before its bracketed notes. A time or an offset in it
// has all of its colons or none.
const HALF_COLONS = $RegExp("\\d:\\d{3}|\\d{3}:\\d");
function bodyOf(text) {
    const at = text.indexOf("[");
    const body = at < 0 ? text : text.slice(0, at);
    if (HALF_COLONS.test(body)) $ThrowRangeError(`'${text}': a time has all of its colons or none`);
    return body;
}
const ZONE_NOTE = $RegExp("^(?:[+-]\\d\\d(?::?\\d\\d)?|[A-Za-z._][A-Za-z0-9._+-]*(?:/[A-Za-z._][A-Za-z0-9._+-]*)*)$");
const NOTE = $RegExp("^([a-z_][a-z0-9_-]*)=([A-Za-z0-9]+(?:-[A-Za-z0-9]+)*)$");
// The bracketed notes at a text's end: { zone, calendar }, undefined for what
// there is none of.
function readNotes(notes, whole) {
    let zone, calendar, critical = false, calendars = 0, first = true;
    while (notes.length > 0) {
        const end = notes.indexOf("]");
        let note = notes.slice(1, end);
        notes = notes.slice(end + 1);
        const flagged = note[0] === "!";
        if (flagged) note = note.slice(1);
        if (note.indexOf("=") < 0) {
            if (!first || !ZONE_NOTE.test(note)) $ThrowRangeError(`'${whole}': [${note}] is no time zone, or not where one goes`);
            zone = note;
        } else {
            const m = NOTE.exec(note);
            if (m === null) $ThrowRangeError(`'${whole}': [${note}] is no annotation`);
            if (m[1] === "u-ca") {
                calendars++;
                critical = critical || flagged;
                if (calendar === undefined) calendar = m[2];
            } else if (flagged) $ThrowRangeError(`'${whole}': unknown critical annotation ${note}`);
        }
        first = false;
    }
    if (critical && calendars > 1) $ThrowRangeError(`'${whole}': more than one calendar`);
    return { zone, calendar };
}
function readTime(h, mi, s, f, whole) {
    if (+h > 23 || digitsOf(mi) > 59 || digitsOf(s) > 60) $ThrowRangeError(`'${whole}': the time is out of range`);
    return timeOf(+h, digitsOf(mi), min(59, digitsOf(s)), 0, 0, fractionOf(f));
}
// One that a text has must be one there is.
function checkOffset(offset, whole) {
    if (offset === undefined) return undefined;
    if (offset === "z" || offset === "Z") return "Z";
    if (parseOffset(offset) === undefined) $ThrowRangeError(`'${whole}': ${offset} is not an offset from UTC`);
    return offset;
}
// { day, ns (undefined without a time), offset (text; "Z" for UTC), zone, calendar }.
function parseDateTime(text, what) {
    const m = DATE_TIME.exec(text);
    if (m === null) $ThrowRangeError(`'${text}' is not ${what}`);
    bodyOf(text);
    const y = yearOf(m[1], text), mo = +(m[2] === undefined ? m[4] : m[2]), d = +(m[3] === undefined ? m[5] : m[3]);
    if (mo < 1 || mo > 12 || d < 1 || d > daysInMonth(y, mo)) $ThrowRangeError(`'${text}': there is no such date`);
    const { zone, calendar } = readNotes(m[11], text);
    const ns = m[6] === undefined ? undefined : readTime(m[6], m[7], m[8], m[9], text);
    return { day: dayOf(y, mo, d), ns, offset: checkOffset(m[10], text), zone, calendar };
}
// The same of a text that names a local date, or date and time.
function parsePlain(text, what) {
    const p = parseDateTime(text, what);
    if (p.offset === "Z") $ThrowRangeError(`'${text}' is an exact time (Z), not ${what}`);
    checkCalendar(p.calendar);
    return p;
}
// { ns, calendar } of a text that is a time alone.
function parseTimeOnly(text) {
    const m = TIME_ONLY.exec(text);
    if (m === null) $ThrowRangeError(`'${text}' is not a time`);
    bodyOf(text);
    if (checkOffset(m[5], text) === "Z") $ThrowRangeError(`'${text}' is an exact time (Z), not a plain time`);
    const ns = readTime(m[1], m[2], m[3], m[4], text);
    return { ns, calendar: readNotes(m[6], text).calendar };
}
function parseYearMonth(text) {
    const m = YEAR_MONTH.exec(text);
    if (m === null || !(+m[2] >= 1 && +m[2] <= 12)) $ThrowRangeError(`'${text}' is not a year and month`);
    return { y: yearOf(m[1], text), m: +m[2], calendar: readNotes(m[3], text).calendar };
}
function parseMonthDay(text) {
    const m = MONTH_DAY.exec(text);
    if (m === null || !(+m[1] >= 1 && +m[1] <= 12 && +m[2] >= 1 && +m[2] <= daysInMonth(1972, +m[1]))) $ThrowRangeError(`'${text}' is not a month and day`);
    return { m: +m[1], d: +m[2], calendar: readNotes(m[3], text).calendar };
}
// "+05:30" in nanoseconds; undefined when it is not an offset.
function parseOffset(text) {
    const m = OFFSET_ONLY.exec(text);
    if (m === null || HALF_COLONS.test(text)) return undefined;
    if (+m[2] > 23 || digitsOf(m[3]) > 59 || digitsOf(m[4]) > 59) return undefined;
    const ns = timeOf(+m[2], digitsOf(m[3]), digitsOf(m[4]), 0, 0, fractionOf(m[5]));
    return m[1] === "-" ? -ns + 0 : ns;
}

// ---- calendars: bronze has the ISO one

// Of a calendar's name, as a constructor or an annotation has it.
function checkCalendar(id) {
    if (id !== undefined && toStringStrict(id, "calendar").toLowerCase() !== "iso8601")
        $ThrowRangeError(`calendar '${id}' is not one bronze has (it has iso8601)`);
}
// Of a calendar argument or property, which can also be an object that has
// one or a text that names a date, a time or a part of a date.
function toCalendar(v) {
    if (v === undefined || isObject(v) && isTemporalWithCalendar(v)) return;
    const text = toStringStrict(v, "calendar");
    if (text.toLowerCase() === "iso8601") return;
    const forms = [parseDateTime, parseTimeOnly, parseYearMonth, parseMonthDay];
    for (let i = 0; i < forms.length; i++) {
        const read = $Try(forms[i], text);
        if (read !== undefined) return checkCalendar(read.calendar);
    }
    checkCalendar(text);
}

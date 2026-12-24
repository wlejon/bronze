
// ---- Temporal.Duration, and differences ------------------------------------
//
// The arithmetic is done on { years, months, weeks, days, time }, `time` a
// BigInt of nanoseconds holding everything below a day.

function span(years, months, weeks, days, time) { return { years, months, weeks, days, time }; }
function spanSign(s) { return sign(s.years) || sign(s.months) || sign(s.weeks) || sign(s.days) || (s.time > 0n ? 1 : s.time < 0n ? -1 : 0); }
function signBig(x) { return x > 0n ? 1 : x < 0n ? -1 : 0; }

const MAX_TIME = 9007199254740992000000000n;   // 2^53 seconds
function makeDuration(f) { return new Duration(f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9]); }
// The nanoseconds in a duration's fields from `first` down.
function timeSpan(f, first) {
    let t = 0n;
    for (let i = first; i <= NANOSECOND; i++) if (f[i] !== 0) t += $BigInt(f[i]) * UNIT_NS_BIG[i];
    return t;
}
// A Duration whose time is balanced up to `largest` (an hour for a date unit).
function fromSpan(s, largest) {
    const f = [s.years, s.months, s.weeks, s.days, 0, 0, 0, 0, 0, 0];
    let t = s.time;
    for (let i = max(largest, HOUR); i <= NANOSECOND; i++) {
        f[i] = $Number(t / UNIT_NS_BIG[i]) + 0;
        t %= UNIT_NS_BIG[i];
    }
    return makeDuration(f);
}
function largestOf(f) {
    for (let i = 0; i < 10; i++) if (f[i] !== 0) return i;
    return NANOSECOND;
}

// A record that has some of the plural fields, as an array over them.
function readDurationFields(v, base) {
    const f = base;
    let any = false;
    // In the order the specification reads them, by name.
    const order = [3, 4, 8, 7, 5, 1, 9, 6, 2, 0];
    for (let i = 0; i < 10; i++) {
        const x = v[FIELDS[order[i]]];
        if (x === undefined) continue;
        any = true;
        f[order[i]] = toIntegral(x, FIELDS[order[i]]);
    }
    if (!any) $ThrowTypeError("a duration needs at least one of " + FIELDS.join(", "));
    return f;
}
function parseDuration(text) {
    const m = DURATION.exec(text);
    if (m === null || text[text.length - 1] === "T" || text[text.length - 1] === "t") $ThrowRangeError(`'${text}' is not a duration`);
    let any = false;
    for (let i = 2; i < 12; i++) any = any || m[i] !== undefined;
    if (!any || m[7] !== undefined && (m[8] !== undefined || m[10] !== undefined) || m[9] !== undefined && m[10] !== undefined)
        $ThrowRangeError(`'${text}' is not a duration`);
    // A fraction of an hour or a minute goes into the units below it.
    const rest = fractionOf(m[7]) * 3600 + fractionOf(m[9]) * 60 + fractionOf(m[11]);
    const f = [digitsOf(m[2]), digitsOf(m[3]), digitsOf(m[4]), digitsOf(m[5]), digitsOf(m[6]),
        digitsOf(m[8]) + (m[7] === undefined ? 0 : timePart(rest, MINUTE)), digitsOf(m[10]) + (m[11] === undefined ? timePart(rest, SECOND) : 0),
        timePart(rest, 7), timePart(rest, 8), timePart(rest, 9)];
    if (m[1] === "-") for (let i = 0; i < 10; i++) f[i] = -f[i] + 0;
    return makeDuration(f);
}
function toDuration(v) {
    if (isDuration(v)) return v;
    if (isObject(v)) return makeDuration(readDurationFields(v, [0, 0, 0, 0, 0, 0, 0, 0, 0, 0]));
    return parseDuration(toStringStrict(v, "a duration"));
}

// ---- differences

// From one date and time to another (DifferenceISODateTime).
function untilDateTime(d1, n1, d2, n2, largest) {
    let time = n2 - n1, end = d2;
    if (time !== 0 && sign(time) === sign(d1 - d2)) {
        end += sign(time);
        time -= sign(time) * NS_DAY;
    }
    const s = untilDate(d1, end, min(largest, DAY));
    let t = $BigInt(time);
    if (largest > DAY) {
        t += $BigInt(s.days) * NS_DAY_BIG;
        s.days = 0;
    }
    return span(s.years, s.months, s.weeks, s.days, t);
}
// The exact time of a date and time: in `zone`, or read as UTC without one.
function exactIn(day, ns, zone) {
    if (zone === null) return exactOf(day, ns);
    const at = instantFor(zone, day, ns, "compatible");
    return exactOf(at.day, at.ns);
}
// Rounds the difference `s` between the date and time `day`, `ns` (in `zone`,
// or none) and the exact time `dest` (RoundRelativeDuration). With `total`, it
// answers how many of the unit there are, as a Number. `origin` is the exact
// time that `day`, `ns` stand for in a zone, whose clocks may show them twice.
function roundSpan(s, dest, day, ns, zone, o, total, origin) {
    const exactAt = (x) => {
        const to = addToDate(day, x.years, x.months, x.weeks, x.days, "constrain");
        return zone !== null && to === day ? origin : exactIn(to, ns, zone);
    };
    const dir = spanSign(s) < 0 ? -1 : 1;
    const unit = o.smallest;
    let nudged, expanded, out;
    if (unit <= WEEK || zone !== null && unit === DAY) {
        const inc = o.increment;
        let count = unit === YEAR ? s.years : unit === MONTH ? s.months : unit === WEEK ? s.weeks : s.days;
        if (unit === WEEK) {
            const from = addToDate(day, s.years, s.months, 0, 0, "constrain");
            count += untilDate(from, from + s.days, WEEK).weeks;
        }
        let near = trunc(count / inc) * inc + 0, far = near + inc * dir;
        const at = (n) => unit === YEAR ? span(n, 0, 0, 0, 0n) : unit === MONTH ? span(s.years, n, 0, 0, 0n)
            : unit === WEEK ? span(s.years, s.months, n, 0, 0n) : span(s.years, s.months, s.weeks, n, 0n);
        let start = exactAt(at(near)), end = exactAt(at(far));
        // A month's end may leave the destination past the far side.
        if (dir > 0 ? dest > end : dest < end) {
            near = far;
            far += inc * dir;
            start = end;
            end = exactAt(at(far));
        }
        let gone = dest - start, all = end - start;
        if (dir < 0) {
            gone = -gone;
            all = -all;
        }
        if (total) return $Quotient($BigInt(near) * all + $BigInt(dir * inc) * gone, all);
        const twice = gone * 2n;
        expanded = gone !== 0n && (gone === all || goesOut(o.mode, dir < 0, twice > all ? 1 : twice < all ? -1 : 0, abs(near / inc) % 2 === 1));
        out = at(expanded ? far : near);
        nudged = expanded ? end : start;
    } else if (zone !== null) {
        const start = addToDate(day, s.years, s.months, s.weeks, s.days, "constrain");
        const from = exactAt(s), to = exactIn(start + dir, ns, zone);
        const step = UNIT_NS_BIG[unit] * $BigInt(o.increment);
        let time = roundBig(s.time, step, o.mode);
        const beyond = time - (to - from);
        expanded = signBig(beyond) !== -dir;
        if (expanded) time = roundBig(beyond, step, o.mode);
        nudged = (expanded ? to : from) + time;
        out = span(s.years, s.months, s.weeks, s.days + (expanded ? dir : 0), time);
    } else {
        const time = s.time + $BigInt(s.days) * NS_DAY_BIG;
        if (total) return $Quotient(time, UNIT_NS_BIG[unit]);
        const rounded = roundBig(time, UNIT_NS_BIG[unit] * $BigInt(o.increment), o.mode);
        const days = rounded / NS_DAY_BIG;
        expanded = signBig(days - time / NS_DAY_BIG) === (time < 0n ? -1 : 1);
        nudged = dest + rounded - time;
        out = o.largest <= DAY ? span(s.years, s.months, s.weeks, $Number(days) + 0, rounded % NS_DAY_BIG) : span(s.years, s.months, s.weeks, 0, rounded);
    }
    if (!expanded || unit === WEEK) return out;
    // What was rounded up may fill the unit above it (BubbleRelativeDuration).
    for (let i = min(unit, DAY) - 1; i >= o.largest; i--) {
        if (i === WEEK && o.largest !== WEEK) continue;
        const next = i === YEAR ? span(out.years + dir, 0, 0, 0, 0n) : i === MONTH ? span(out.years, out.months + dir, 0, 0, 0n)
            : span(out.years, out.months, out.weeks + dir, 0, 0n);
        const end = exactAt(next);
        if (signBig(nudged - end) === -dir) break;
        out = next;
    }
    return out;
}
function isPlainRounding(o) { return o.smallest === NANOSECOND && o.increment === 1; }

// A relativeTo: { day, ns, zone, exact }, or null.
function relativeTo(options) {
    const v = options.relativeTo;
    if (v === undefined) return null;
    if (isObject(v)) {
        if (isZoned(v)) return relativeZoned(v);
        if (isDateTime(v)) return { day: dateTimeOf(v).day, ns: 0, zone: null };
        if (isDate(v)) return { day: dayOfDate(v), ns: 0, zone: null };
        toCalendar(v.calendar);
        const f = readFields(v, DATE_TIME_ZONE);
        const day = resolveDate(f, {}, "constrain"), ns = clockNs(clockIn(f, NO_CLOCK), "constrain");
        if (f.timeZone === undefined) return { day, ns: 0, zone: null };
        const at = instantWith(f.timeZone, day, ns, f.offset, "compatible", "reject", false);
        return relativeZoned(zonedAt(at.day, at.ns, f.timeZone));
    }
    const text = toStringStrict(v, "relativeTo");
    const p = parseDateTime(text, "a date");
    if (p.zone !== undefined) return relativeZoned(toZoned(text, undefined));
    return { day: checkDay(parsePlain(text, "a date").day), ns: 0, zone: null };
}
function relativeZoned(z) {
    const at = zonedOf(z), l = localOf(at);
    return { day: l.day, ns: l.ns, zone: at.zone, exact: exactOf(at.day, at.ns) };
}
// Where a duration from `r` ends, exactly.
function endOf(r, f) {
    const day = addToDate(r.day, f[0], f[1], f[2], f[3], "constrain");
    const t = timeSpan(f, HOUR);
    if (r.zone !== null) {
        const from = f[0] === 0 && f[1] === 0 && f[2] === 0 && f[3] === 0 ? r.exact : exactIn(day, r.ns, r.zone);
        return checkExact(from + t);
    }
    return exactOf(day, r.ns) + t;
}
// The duration `f` from `r`: where it ends, or null when that is where it
// starts. Both have to be dates and times Temporal can have, unless they are one.
function reach(r, f) {
    const dest = endOf(r, f);
    if (r.zone !== null) return dest;
    if (dest === exactOf(r.day, r.ns)) return null;
    checkDateTime(r.day, r.ns);
    const end = addExact(0, 0, dest);
    checkDateTime(end.day, end.ns);
    return dest;
}
function checkExact(t) {
    const at = addExact(0, 0, t);
    checkInstant(at.day, at.ns);
    return t;
}
// The difference from `r` to the exact time `dest`, in units up to `largest`.
function untilExact(r, dest, largest) {
    if (r.zone !== null) return largest > DAY ? span(0, 0, 0, 0, dest - r.exact) : untilZoned(r.exact, dest, r.zone, largest);
    const end = addExact(0, 0, dest);
    return untilDateTime(r.day, r.ns, end.day, end.ns, largest);
}

let isDuration, fieldsOf;   // given by the class: what only it can read
class Duration {
    #f;
    static {
        isDuration = (v) => isObject(v) && #f in v;
        fieldsOf = (d) => d.#f;
    }
    constructor(years = undefined, months, weeks, days, hours, minutes, seconds, milliseconds, microseconds, nanoseconds) {
        const f = [years, months, weeks, days, hours, minutes, seconds, milliseconds, microseconds, nanoseconds];
        let s = 0;
        for (let i = 0; i < 10; i++) {
            f[i] = f[i] === undefined ? 0 : toIntegral(f[i], FIELDS[i]);
            if (f[i] === 0) continue;
            if (s !== 0 && s !== sign(f[i])) $ThrowRangeError("a duration's fields must all have one sign");
            s = sign(f[i]);
        }
        if (abs(f[0]) >= 4294967296 || abs(f[1]) >= 4294967296 || abs(f[2]) >= 4294967296) $ThrowRangeError("the duration is too long");
        const t = timeSpan(f, DAY);
        if (t >= MAX_TIME || t <= -MAX_TIME) $ThrowRangeError("the duration is too long");
        this.#f = f;
    }
    static from(item) { return makeDuration(fieldsOf(toDuration(item))); }
    static compare(one, two, options = undefined) {
        const a = toDuration(one).#f, b = toDuration(two).#f;
        const r = relativeTo(optionsOf(options));
        if (a.join() === b.join()) return 0;
        const largest = min(largestOf(a), largestOf(b));
        if (r !== null && r.zone !== null && largest <= DAY) return signBig(endOf(r, a) - endOf(r, b));
        if (largest > WEEK) return signBig(timeSpan(a, DAY) - timeSpan(b, DAY));
        if (r === null) $ThrowRangeError("comparing durations with years, months or weeks needs relativeTo");
        const length = (f) => {
            const t = $BigInt(addToDate(r.day, f[0], f[1], f[2], f[3], "constrain") - r.day) * NS_DAY_BIG + timeSpan(f, HOUR);
            if (t >= MAX_TIME || t <= -MAX_TIME) $ThrowRangeError("the duration is too long");
            return t;
        };
        return signBig(length(a) - length(b));
    }
    get years() { return this.#f[0]; }
    get months() { return this.#f[1]; }
    get weeks() { return this.#f[2]; }
    get days() { return this.#f[3]; }
    get hours() { return this.#f[4]; }
    get minutes() { return this.#f[5]; }
    get seconds() { return this.#f[6]; }
    get milliseconds() { return this.#f[7]; }
    get microseconds() { return this.#f[8]; }
    get nanoseconds() { return this.#f[9]; }
    get sign() {
        for (let i = 0; i < 10; i++) if (this.#f[i] !== 0) return sign(this.#f[i]);
        return 0;
    }
    get blank() { return largestOf(this.#f) === NANOSECOND && this.#f[NANOSECOND] === 0; }
    with(like) {
        if (!isObject(like)) $ThrowTypeError("with takes an object of a duration's fields");
        return makeDuration(readDurationFields(like, this.#f.slice()));
    }
    negated() { return makeDuration(this.#f.map((x) => -x + 0)); }
    abs() { return makeDuration(this.#f.map((x) => abs(x))); }
    add(other) { return addDurations(this.#f, toDuration(other).#f, 1); }
    subtract(other) { return addDurations(this.#f, toDuration(other).#f, -1); }
    round(options) {
        const f = this.#f;
        if (options === undefined) $ThrowTypeError("round needs a smallestUnit or a largestUnit");
        const o = typeof options === "string" ? { smallestUnit: options } : optionsOf(options);
        let largest = unitOption(o, "largestUnit");
        const r = relativeTo(o);
        const increment = incrementOption(o);
        const mode = modeOption(o, "halfExpand");
        let smallest = checkUnit(unitOption(o, "smallestUnit"), "smallestUnit", YEAR, NANOSECOND, false);
        if (largest === NONE && smallest === NONE) $ThrowRangeError("round needs a smallestUnit or a largestUnit");
        if (smallest === NONE) smallest = NANOSECOND;
        const own = largestOf(f);
        if (largest < 0) largest = min(own, smallest);
        if (largest > smallest) $ThrowRangeError("largestUnit is smaller than smallestUnit");
        if (smallest >= HOUR) checkIncrement(increment, UNIT_LIMIT[smallest], false);
        if (increment > 1 && smallest <= DAY && largest !== smallest) $ThrowRangeError("an increment above 1 of a day or more needs largestUnit the same");
        const opts = { largest, smallest, increment, mode };
        if (r === null) {
            if (own <= WEEK || largest <= WEEK) $ThrowRangeError("rounding years, months or weeks needs relativeTo");
            return fromSpan(roundSpan(span(0, 0, 0, 0, timeSpan(f, DAY)), 0n, 0, 0, null, opts, false), largest);
        }
        const dest = reach(r, f);
        if (dest === null) return new Duration();
        const s = untilExact(r, dest, largest);
        return fromSpan(isPlainRounding(opts) ? s : roundSpan(s, dest, r.day, r.ns, r.zone !== null && largest <= DAY ? r.zone : null, opts, false, r.exact), largest);
    }
    total(options) {
        const f = this.#f;
        if (options === undefined) $ThrowTypeError("total needs a unit");
        const o = typeof options === "string" ? { unit: options } : optionsOf(options);
        const r = relativeTo(o);
        const unit = checkUnit(unitOption(o, "unit"), "unit", YEAR, NANOSECOND, false);
        if (unit === NONE) $ThrowRangeError("unit is required");
        if (r === null) {
            if (largestOf(f) <= WEEK || unit <= WEEK) $ThrowRangeError("a total of years, months or weeks needs relativeTo");
            return $Quotient(timeSpan(f, DAY), UNIT_NS_BIG[unit]);
        }
        const dest = reach(r, f);
        if (dest === null) return 0;
        if (unit > DAY) return $Quotient(dest - (r.zone !== null ? r.exact : exactOf(r.day, r.ns)), UNIT_NS_BIG[unit]);
        return roundSpan(untilExact(r, dest, unit), dest, r.day, r.ns, r.zone, { largest: unit, smallest: unit, increment: 1, mode: "trunc" }, true, r.exact);
    }
    toString(options = undefined) { return this.#text(options); }
    #text(options) {
        const p = precisionOptions(optionsOf(options));
        if (p.digits === "minute") $ThrowRangeError("a duration's smallestUnit is a second or less");
        let f = this.#f;
        if (p.increment !== 1) {
            const t = roundBig(timeSpan(f, HOUR), $BigInt(p.increment), p.mode);
            const largest = largestOf(f);
            const s = span(f[0], f[1], f[2], f[3], t);
            if (largest <= DAY) {
                s.days += $Number(t / NS_DAY_BIG);
                s.time = t % NS_DAY_BIG;
            }
            f = fromSpan(s, min(largest, SECOND)).#f;
        }
        const a = f.map((x) => abs(x));
        const date = (a[0] ? `${$BigInt(a[0])}Y` : "") + (a[1] ? `${$BigInt(a[1])}M` : "") + (a[2] ? `${$BigInt(a[2])}W` : "") + (a[3] ? `${$BigInt(a[3])}D` : "");
        let time = (a[4] ? `${$BigInt(a[4])}H` : "") + (a[5] ? `${$BigInt(a[5])}M` : "");
        const seconds = timeSpan(a, SECOND);
        if (seconds !== 0n || date === "" && time === "" || p.digits !== "auto")
            time += `${seconds / 1000000000n}${fractionText($Number(seconds % 1000000000n), p.digits)}S`;
        return `${f.some((x) => x < 0) ? "-" : ""}P${date}${time === "" ? "" : "T" + time}`;
    }
    toJSON() { return this.#text(undefined); }
    toLocaleString() { return this.#text(undefined); }
    valueOf() { $ThrowTypeError("a Temporal.Duration has no order; use Temporal.Duration.compare"); }
}
function addDurations(a, b, by) {
    const largest = min(largestOf(a), largestOf(b));
    if (largest <= WEEK) $ThrowRangeError("adding years, months or weeks needs a date to add them to");
    const time = timeSpan(a, DAY) + $BigInt(by) * timeSpan(b, DAY);
    return fromSpan(largest === DAY ? span(0, 0, 0, $Number(time / NS_DAY_BIG) + 0, time % NS_DAY_BIG) : span(0, 0, 0, 0, time), largest);
}

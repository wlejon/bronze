// Intl.Segmenter (ECMA-402 18), in the self-host dialect
// (src/lower/lower_selfhost.cpp). Where text breaks is runtime/text_segments.h's.
"use strict";

const KINDS = ["grapheme", "word", "sentence"];

function isObject(v) { return typeof v === "object" && v !== null || typeof v === "function"; }
function option(options, name, allowed) {
    const v = options[name];
    if (v === undefined) return allowed[0];
    const s = `${v}`;
    if (allowed.indexOf(s) < 0) $ThrowRangeError(`${name} is one of ${allowed.join(", ")}, not '${s}'`);
    return s;
}

class Segmenter {
    #locale;
    #kind;
    constructor(locales = undefined, options = undefined) {
        this.#locale = $Locale(locales);
        if (options !== undefined && !isObject(options)) $ThrowTypeError("options must be an object or undefined");
        const o = options === undefined ? {} : options;
        option(o, "localeMatcher", ["best fit", "lookup"]);
        this.#kind = KINDS.indexOf(option(o, "granularity", KINDS));
    }
    static supportedLocalesOf(locales, options = undefined) {
        const list = $Locales(locales);
        if (options !== undefined) option($ToObject(options, "supportedLocalesOf"), "localeMatcher", ["best fit", "lookup"]);
        return list;
    }

    segment(input) { return new Segments(this.#kind, `${input}`); }
    resolvedOptions() { return { locale: this.#locale, granularity: KINDS[this.#kind] }; }
}

// The record of the segment from `start` to `end`.
function dataOf(kind, input, start, end) {
    const segment = input.slice(start, end);
    return kind === 1 ? { segment, index: start, input, isWordLike: $WordLike(segment) } : { segment, index: start, input };
}

class Segments {
    #kind;
    #input;
    constructor(kind, input) {
        this.#kind = kind;
        this.#input = input;
    }
    containing(index) {
        const input = this.#input, kind = this.#kind;
        let n = +index;
        n = n === n ? n - n % 1 : 0;
        if (!(n >= 0 && n < input.length)) return undefined;
        let start = $LineStart(input, n), end = $NextBreak(input, start, kind);
        while (end <= n) {
            start = end;
            end = $NextBreak(input, start, kind);
        }
        return dataOf(kind, input, start, end);
    }
    [$Symbol("iterator")]() { return new SegmentIterator(this.#kind, this.#input); }
}

class SegmentIterator {
    #kind;
    #input;
    #at = 0;
    constructor(kind, input) {
        this.#kind = kind;
        this.#input = input;
    }
    next() {
        const start = this.#at, input = this.#input;
        if (start >= input.length) return { value: undefined, done: true };
        this.#at = $NextBreak(input, start, this.#kind);
        return { value: dataOf(this.#kind, input, start, this.#at), done: false };
    }
    [$Symbol("iterator")]() { return this; }
    get [$Symbol("toStringTag")]() { return "Segmenter String Iterator"; }
}

// Reached only from what segment() gives, so frozen by name.
$Freeze(Segments);
$Freeze(SegmentIterator);
$Provide("Intl.Segmenter", $Class("Intl.Segmenter", Segmenter));

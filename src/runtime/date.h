#pragma once

#include <string>
#include <string_view>
#include <vector>

// The PURE half of ECMA-262 §21.4: the calendar arithmetic every Date method is
// written in terms of, the local-time bridge, the pinned text formats, and the
// parser that reads them back. Nothing here touches the heap, allocates a JS
// value, or can raise — so every one of these is directly unit-testable
// (tests/runtime/date_math_test.cpp) without standing the runtime up.
//
// The JS surface — the constructor, the prototype object, the receiver checks —
// is builtin_date.cpp, and it is the only caller that knows what a Value is.
//
// Everything is a `double` holding milliseconds since the epoch, exactly as
// 21.4.1.1 defines a time value. That is not laziness about integers: NaN is a
// legal time value (an invalid Date) and has to propagate through every
// operation, and the range runs to ±8.64e15, which no 32-bit anything holds.
// An int64 shortcut would break the first and truncate the second.

namespace bronze::runtime::datetime {

inline constexpr double kMsPerSecond = 1000.0;
inline constexpr double kMsPerMinute = 60000.0;
inline constexpr double kMsPerHour = 3600000.0;
inline constexpr double kMsPerDay = 86400000.0;

// 21.4.1.1: the largest magnitude a time value may have — 100,000,000 days
// either side of the epoch. TimeClip turns anything beyond it into NaN.
inline constexpr double kMaxTimeValue = 8.64e15;

// 5.2.5 modulo: the result takes the sign of the DIVISOR, so `modulo(-1, 7)` is
// 6 and not -1. Every field extraction below leans on it, and it is the whole
// reason a pre-1970 date reports the right day of the week: C's `%` and a plain
// integer division truncate toward zero, which is off by one for every negative
// time value that is not an exact multiple.
double modulo(double x, double y);

// 21.4.1.2-21.4.1.12, in the specification's own names so a reader can check
// them against the clause without a translation step.
double day(double t);
double timeWithinDay(double t);
double daysInYear(double y);
double dayFromYear(double y);
double timeFromYear(double y);
double yearFromTime(double t);
bool inLeapYear(double t);
double dayWithinYear(double t);
double monthFromTime(double t);
double dateFromTime(double t);
double weekDay(double t);
double hourFromTime(double t);
double minFromTime(double t);
double secFromTime(double t);
double msFromTime(double t);

// 21.4.1.27-21.4.1.31. Each returns NaN when any input is non-finite, which is
// how an invalid Date stays invalid through a chain of them.
double makeTime(double hour, double min, double sec, double ms);
double makeDay(double year, double month, double date);
double makeDate(double day, double time);
double timeClip(double t);

// 21.4.1.32 MakeFullYear: the two-digit year mapping. 0-99 means 1900+y, and
// only after truncation — so `new Date(99.9, 0)` is 1999 and `new Date(100, 0)`
// is the year 100, not 2000.
double makeFullYear(double year);

// ---- the local-time bridge -------------------------------------------------
//
// 21.4.1.24 LocalTime / 21.4.1.25 UTC. The offset comes from the OS through the
// C library's `localtime`/`gmtime` pair, which reads the platform's zone
// database (Windows: the registry's dynamic DST rules) — so a DST transition is
// the OS's answer and not a rule hand-rolled here.
//
// One deliberate approximation, and it is here rather than in a document: the
// offset is queried at an instant CLAMPED into the window the C library
// accepts (1970-01-01 through roughly the year 3000). A date outside that
// window is given the offset in force at the nearest edge, so a program asking
// for the local fields of a Roman-era date gets today's rule for that zone
// rather than a crash or a garbage offset. Nothing in the range real programs
// use is affected, and the alternative — a full historic zone database — is not
// something bronze is going to carry.

// The milliseconds to ADD to a UTC time value to get the local one, at that
// instant. 0 for a non-finite input.
double localOffsetMs(double tUtc);
double localTime(double tUtc);

// The inverse. A local time value does not determine a UTC one uniquely across
// a DST transition, so this does what every engine does: guess with the offset
// read at the local instant, then re-read the offset at the guessed UTC instant
// and use that. 21.4.1.25 leaves the ambiguous hour implementation-defined.
double utcFromLocal(double tLocal);

// ---- the pinned text formats (date_text.cpp) --------------------------------

// 21.4.4.36 toISOString's bytes. False for a NaN time value, which is the
// RangeError the caller raises — the format has no spelling for one.
bool isoString(double t, std::string& out);

// 21.4.4.41 Date.prototype.toString, .35 toDateString, .42 toTimeString,
// .43 toUTCString. "Invalid Date" for NaN, which is what all four answer.
//
// 21.4.4.41.3 TimeZoneString ends with an implementation-defined zone name,
// which is timeZoneLongName in brackets, as in browsers: "GMT-0500 (Central
// Daylight Time)". It is English on every machine.
std::string dateTimeString(double t);
std::string dateOnlyString(double t);
std::string timeOnlyString(double t);
std::string utcString(double t);
std::string localeDateTimeString(double t, std::string_view canonicalZone = {});
std::string localeDateString(double t, std::string_view canonicalZone = {});
std::string localeTimeString(double t, std::string_view canonicalZone = {});

// ---- IANA / offset timeZone resolution and formatting (date_text.cpp) -------

// Validates and canonicalizes an ECMA-402 `timeZone` identifier:
// - `'UTC'`, `'GMT'`, `'Etc/UTC'`, `'Etc/GMT'`, `'Z'` (case-insensitive) -> `"UTC"`
// - `'Etc/GMT+N'` / `'Etc/GMT-N'` (`1 <= N <= 14`, POSIX sign inversion) -> `"Etc/GMT+N"` / `"Etc/GMT-N"`
// - Explicit ISO 8601 offsets (`+HH:MM`, `-HH:MM`, `+HHMM`, `-HHMM`, `+HH`, `-HH`) -> `"[+-]HH:MM"`
// - IANA timezone names (e.g. `'Asia/Tokyo'`, `'America/New_York'`, `'Europe/London'`, `'Australia/Sydney'`)
// Returns false when `input` is not a valid timezone identifier.
bool resolveTimeZone(std::string_view input, std::string& canonicalOut);

// The host system's canonical IANA timezone name (or `"UTC"` if unavailable).
std::string defaultTimeZone();

// Milliseconds to ADD to a UTC time value to obtain wall-clock time in
// `canonicalZone` (or local time when `canonicalZone` is empty).
double timeZoneOffsetMs(double tUtc, std::string_view canonicalZone);
// The short name of the time a zone's clocks show then: the database's letters
// ("EST", "CEST"), else the offset ("GMT+3", "GMT+5:30"); "UTC" for UTC.
std::string timeZoneAbbreviation(double tUtc, std::string_view canonicalZone);
// The long English name of it ("Central Daylight Time"), else the offset
// ("GMT+03:00"). An empty zone is the system's (time_zone_names.cpp).
std::string timeZoneLongName(double tUtc, std::string_view canonicalZone);
double zonedTime(double tUtc, std::string_view canonicalZone = {});

struct DateTimeFormatOptions {
    std::string locale = "en-US";
    std::string timeZone;       // Canonicalized zone name; empty means system local time.
    std::string weekday;        // "", "narrow", "short", "long"
    std::string year;           // "", "numeric", "2-digit"
    std::string month;          // "", "numeric", "2-digit", "narrow", "short", "long"
    std::string day;            // "", "numeric", "2-digit"
    std::string hour;           // "", "numeric", "2-digit"
    std::string minute;         // "", "numeric", "2-digit"
    std::string second;         // "", "numeric", "2-digit"
    std::string timeZoneName;   // "", "short", "long", "shortOffset", "longOffset"
    std::string dateStyle;      // "", "full", "long", "medium", "short"
    std::string timeStyle;      // "", "full", "long", "medium", "short"
    bool hour12 = true;
    bool hasHour12 = false;
    std::string hourCycle;      // "", "h11", "h12", "h23", "h24"
};

struct DateTimePart {
    std::string type;
    std::string value;
};

void applyDateTimeDefaults(DateTimeFormatOptions& opts, bool defaultDate, bool defaultTime);
bool formatDateTimeParts(double tUtc, const DateTimeFormatOptions& opts,
                         std::vector<DateTimePart>& out);
bool formatDateTime(double tUtc, const DateTimeFormatOptions& opts, std::string& out);

// What console.log prints for a Date: node's form, which is the ISO string
// bare (no quotes, no braces), and "Invalid Date" for NaN. Never allocates a JS
// value, because the inspect walk may not move the heap.
std::string inspectString(double t);

// ---- Date.parse (date_parse.cpp) -------------------------------------------

// 21.4.3.2: the time value the text names, or NaN when it names none. The
// grammar is 21.4.1.15's date-time string format first and, for everything
// else, V8's legacy heuristics carried over step for step (date_parse.cpp says
// why and how) — so "Jan 1 2020", "1/2/2020 10:00 PM", "Wed, 01 Jan 2020
// 00:00:00 GMT" and the rest of what node accepts answer what node answers,
// including the corners nobody would design on purpose.
//
// A date-only ISO form with no offset is UTC; a date-time form with no offset
// is LOCAL. That split is 21.4.1.15's and is the one part of the grammar that
// surprises everybody. A legacy-form date with no zone is local.
double parse(std::string_view text);

}  // namespace bronze::runtime::datetime

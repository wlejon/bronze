#pragma once

// Time zones, and Temporal's objects and text segmentation, for a host that
// has an `Intl` of its own: what bronze's own `Intl` uses.

#include <string>
#include <string_view>

#include "embed/embed.h"

namespace bronze::embed {

/// The machine's time zone ("Europe/Paris"; "UTC" when it cannot be told).
BRONZE_EMBED_API std::string defaultTimeZone();

/// The name of the zone an `Intl` option's `timeZone` gives, matched without
/// regard to case: one of the time zone database's, or an offset ("+05:30").
/// False when there is no such zone, for which `Intl` throws a RangeError.
BRONZE_EMBED_API bool resolveTimeZone(std::string_view input, std::string& name);

/// What to add to the UTC time `ms` (since 1970) for the time on the clocks of
/// `zone`, a name resolveTimeZone or defaultTimeZone gave.
BRONZE_EMBED_API double timeZoneOffsetMs(double ms, std::string_view zone);

/// The short name of the time `zone` has at `ms`: "EST", or "GMT+3" and
/// "GMT+5:30" where the zone's times have no letters. "UTC" for UTC.
BRONZE_EMBED_API std::string timeZoneAbbreviation(double ms, std::string_view zone);

/// The long English name of it: "Central Daylight Time", or "GMT+03:00" for a
/// time that has no name.
BRONZE_EMBED_API std::string timeZoneLongName(double ms, std::string_view zone);

/// A Temporal object as a DateTimeFormat shows it.
struct TemporalParts {
    double ms = 0;     // since 1970, in UTC
    bool year = false, month = false, day = false, time = false;  // what it has
    bool exact = false;  // an Instant, shown in the format's zone; else as it is, in UTC
};
/// False when `v` is no Temporal object. Throws a TypeError for a
/// ZonedDateTime, which a DateTimeFormat does not take (its zone is its own).
BRONZE_EMBED_API bool temporalParts(Value v, TemporalParts& out);

/// `Intl.Segmenter`, made the first time a thread asks for it.
BRONZE_EMBED_API Value intlSegmenter();

}  // namespace bronze::embed

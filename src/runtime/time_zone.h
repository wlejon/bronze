#pragma once

// The system's time zone database: the names it has, the offset a zone had or
// will have at an instant, and the machine's own zone.
//
// On Linux and macOS it is read from the zoneinfo files (RFC 9636) by
// time_zone.cpp itself, since one of their standard libraries has no
// std::chrono::locate_zone; on Windows it is std::chrono's, which the system
// keeps. A machine that has no database answers false, and date_text.cpp falls
// back on its own short table of standard offsets.

#include <string>
#include <string_view>

namespace bronze::runtime::datetime {

// The database's spelling of `input`, matched without regard to case. A name
// that is a link to another ("US/Pacific") is answered as itself.
bool systemZoneName(std::string_view input, std::string& name);

// The zone that `name`, one systemZoneName answered, is a link to: "US/Pacific"
// is "America/Los_Angeles". `name` itself when it is none.
std::string systemZoneTarget(const std::string& name);

// What to add to the UTC time value `tUtc` (in ms, finite) for the time on the
// clocks of `zone`, a name systemZoneName answered. Before a zone's first
// recorded change it is its local mean time. `letters`, when given, is what the
// database calls that time ("EST"; "-03" where it has no letters for it).
bool systemZoneOffset(std::string_view zone, double tUtc, double& offsetMs, std::string* letters = nullptr);

// The machine's zone, `TZ` first; empty when it cannot be told.
std::string systemDefaultZone();

}  // namespace bronze::runtime::datetime

#pragma once

// Builtin OBJECTS written in JavaScript, beside selfhost.h's functions:
// `Temporal` (src/selfhost/temporal) and `Intl.Segmenter`
// (src/selfhost/segmenter.js).
//
// Each is a library of its own, compiled ahead of time as builtins.js is and
// entered by a thread the first time it asks for what the library provides, so
// a program that does not use one pays for neither. Its top level hands its
// objects over with `$Provide(name, value)`, which freezes them as lockdown.h
// freezes the other intrinsics: they are the thread's, shared by its realms.
//
// Unlike builtins.js these are ordinary programs in the dialect: classes, and
// top-level bindings their functions read. Their functions belong to no realm
// (RealmlessScope), as a C++ builtin's do.

#include "runtime/value.h"

namespace bronze::runtime {

enum class SelfHostedObject : uint8_t {
    Temporal,
    // (ms) => the Temporal.Instant, for Date.prototype.toTemporalInstant.
    TemporalInstantOf,
    // (value) => [ms, kind] of a Temporal object, undefined of anything else:
    // rtTemporalParts.
    TemporalToFormat,
    IntlSegmenter,
    Count,
};

// The object on this thread, entering its library first if it has not been.
Value rtSelfHostedObject(SelfHostedObject id);
// Whether it has been entered already.
bool rtSelfHostedObjectMade(SelfHostedObject id);

// A Temporal object as a DateTimeFormat shows it (ECMA-402's
// HandleDateTimeValue): the fields it has, and their time value in UTC.
struct TemporalParts {
    double ms = 0;
    bool year = false, month = false, day = false, time = false;
    bool exact = false;  // an Instant, which is shown in the format's zone
};
// False for what is no Temporal object. A ZonedDateTime is a TypeError.
bool rtTemporalParts(Value v, TemporalParts& out);

}  // namespace bronze::runtime

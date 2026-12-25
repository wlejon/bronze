#pragma once

// What a host answers for the web builtins' events (embed_events.h): the clock
// their timeStamp is read from, where an uncaught exception goes, the current
// event (`window.event`) and the path of an event the host itself dispatches.
// Per thread. A hook left null keeps the runtime's own answer: its steady
// clock, stderr, no current event, and the event's one target.

#include "runtime/value.h"

namespace bronze::runtime {

struct EventHooks {
    // Milliseconds, on performance.now()'s time origin.
    double (*now)() = nullptr;
    // An exception nothing caught: a listener's, a microtask's. False when the
    // host has no taker for it.
    bool (*report)(Value thrown) = nullptr;
    // Makes `event` the current event (undefined for none) and answers the
    // one it replaces.
    Value (*swapCurrent)(Value event) = nullptr;
    // An event's path as an array, or undefined for an event the host is not
    // dispatching.
    Value (*composedPath)(Value event) = nullptr;
};

EventHooks& rtEventHooks() noexcept;

// The report hook, or false.
bool rtReportUncaught(Value thrown);

}  // namespace bronze::runtime

#pragma once

// The runtime's `Event` for a host with event targets of its own (a DOM): the
// host builds events on any interface's prototype, runs its dispatch over its
// own tree, and keeps the event's state where `Event.prototype` reads it, so
// one event object serves the whole dispatch and `preventDefault()`,
// `stopPropagation()`, `returnValue` and the rest are the runtime's own.
//
// A companion of embed.h; the same moving-heap contract holds. Only makeEvent
// allocates.

#include <cstdint>
#include <string>
#include <string_view>

#include "embed/embed.h"

namespace bronze::embed {

// An event's flags, as eventFlags answers them. setEventFlags writes the ones
// a dispatch changes: all but Bubbles, Cancelable and Composed.
namespace EventFlag {
enum : uint32_t {
    Passive = 1u << 0,         // in a passive listener: preventDefault does nothing
    Trusted = 1u << 1,         // isTrusted
    Dispatching = 1u << 2,     // init*Event does nothing, dispatchEvent throws
    Uninitialized = 1u << 3,   // document.createEvent's, before init*Event
    Bubbles = 1u << 4,
    Cancelable = 1u << 5,
    Composed = 1u << 6,
    Canceled = 1u << 7,        // defaultPrevented
    Stopped = 1u << 8,         // stopPropagation
    StoppedNow = 1u << 9,      // stopImmediatePropagation
};
}

// By brand: an instance of Event or of any class over it. Allocates nothing.
BRONZE_EMBED_API bool isEvent(Value v) noexcept;

// An event whose prototype is `proto` (Event.prototype when it is no object),
// with the Bubbles, Cancelable, Composed, Trusted and Uninitialized flags.
// Runs no JavaScript. ALLOCATES.
BRONZE_EMBED_API Value makeEvent(Value proto, std::string_view type, uint32_t flags);

// The rest take an event (isEvent).
BRONZE_EMBED_API uint32_t eventFlags(Value ev) noexcept;
BRONZE_EMBED_API void setEventFlags(Value ev, uint32_t flags, bool on) noexcept;
BRONZE_EMBED_API std::string eventType(Value ev);
// target, currentTarget (null for none) and eventPhase, before each listener
// and after the dispatch.
BRONZE_EMBED_API void setEventStep(Value ev, Value target, Value currentTarget, int phase) noexcept;

// What the host answers for every event of the calling thread, the ones the
// runtime dispatches itself (EventTarget, AbortSignal, MessagePort) included.
// Null keeps the runtime's own answer.
struct EventHostHooks {
    // Milliseconds on performance.now()'s origin: `timeStamp`.
    double (*now)() = nullptr;
    // An exception nothing caught, out of a listener or a microtask. False
    // when the host has nobody to tell: it goes to stderr.
    bool (*report)(Value thrown) = nullptr;
    // Makes `event` the current event (`window.event`; undefined for none)
    // and answers the one it replaces.
    Value (*swapCurrent)(Value event) = nullptr;
    // composedPath() as an array, or undefined for an event the host is not
    // dispatching.
    Value (*composedPath)(Value event) = nullptr;
};
BRONZE_EMBED_API void setEventHostHooks(const EventHostHooks& hooks);

}  // namespace bronze::embed

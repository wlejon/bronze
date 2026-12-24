#pragma once

// Options a host function was given and never looked at.
//
// A program that writes `{ colour: 'red' }` where a function takes `color` is
// told nothing: the function reads the names it knows and runs on its
// defaults. embed_options.h has a function declare its names and refuse the
// others; this finds the rest without being told anything. While a host
// function runs, the names it reads (getProperty) from the plain objects it
// was passed, and from the plain objects in those and their arrays, are noted, and when it
// returns, a name that is there and was not read is reported.
//
// Reported only where the function reads options at all: an object none of
// whose keys it read, or whose keys it listed, is a value it takes whole. A
// call that threw is not looked at. Each function's first calls are watched
// (kWatchedCalls) and no more, so what runs many times pays nothing.

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "embed/embed.h"

namespace bronze::embed {

/// One object the function was given, and what in it was not read.
struct UnreadOptions {
    std::string function;               // the function's name, "" when it has none
    std::string path;                   // "" for an argument, "material." or "parts[]." for one in it
    std::vector<std::string> unread;    // the names the object has and the function did not read
    std::vector<std::string> read;      // the names it read, set or not
};

using UnreadOptionHandler = std::function<void(const UnreadOptions&)>;

/// Watch host functions from here on, on every thread, and hand what is found
/// to `handler`, on the thread that made the call and before it returns: once
/// for a function and the names it left. An empty handler stops it.
BRONZE_EMBED_API void setUnreadOptionHandler(UnreadOptionHandler handler);

/// A property a script put on a host's object that its class does not have
/// (`el.innerHtml = '...'`): told of once for a shape and name, after it is set.
using NewHostPropertyHandler = void (*)(Value object, std::string_view name);
BRONZE_EMBED_API void setNewHostPropertyHandler(NewHostPropertyHandler handler);

/// The object is read by a way getProperty does not see (its keys listed, or
/// kept to be read later): none of it is reported. An object handed on to a
/// script function (call, construct) is noted so by itself.
BRONZE_EMBED_API void noteOptionsTaken(Value obj);

}  // namespace bronze::embed

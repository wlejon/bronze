#pragma once

// A property a program puts on a host's object (a handle, native_handle.h)
// that the object's class does not have: `el.innerHtml = '...'` makes one, and
// the host never hears of it. ObjectHeader::setProp tells of each here, once
// for a shape and key (after that generated code's cached store makes them),
// and only while something listens.

#include <atomic>

#include "runtime/rt_roots.h"

namespace bronze::runtime {

/// `object` holds the property already. Runs on the thread that made it.
using HostPropertyWatch = void (*)(Rooted<Value>& object, Rooted<Value>& key);

extern std::atomic<HostPropertyWatch> g_hostPropertyWatch;

}  // namespace bronze::runtime

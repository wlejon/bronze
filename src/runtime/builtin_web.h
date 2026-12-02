#pragma once

#include <string>

#include "runtime/value.h"

namespace bronze::runtime {

// Standalone WinterCG / Web globals (`Blob`, `Response`, `TextEncoder`,
// `TextDecoder`, `btoa`, `atob`, `queueMicrotask`, `DOMException`,
// `AbortController`, `AbortSignal`, `structuredClone`, `ReadableStream`,
// `URL`, `URLSearchParams`, `Event`, `CustomEvent`, `EventTarget`, `Headers`,
// `crypto`). Every name here is listed in `rtHostShadowsBuiltin`
// (host_globals.h), so an embedding host such as bro overrides them cleanly
// with its full browser implementations.
Value rtWebBuiltin(const std::string& name);

}  // namespace bronze::runtime

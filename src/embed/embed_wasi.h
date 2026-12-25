#pragma once

// WASI for a host that offers it to a program: no realm has it by itself,
// since it reaches files.

#include "embed/embed.h"

namespace bronze::embed {

// The current realm's `WASI` constructor, node:wasi's class for preview 1. What
// an object of it reaches is what its options give it: the standard streams,
// the clocks, random bytes and the `preopens` folders. ALLOCATES.
BRONZE_EMBED_API Value wasiConstructor();

}  // namespace bronze::embed

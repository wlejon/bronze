#pragma once

// What makes two runs of one program differ, in the host's hands: the
// numbers Math.random gives, and the time Date reads.

#include <cstdint>

#include "embed/embed.h"

namespace bronze::embed {

/// Math.random of the calling thread starts again from `seed`: the same seed,
/// the same numbers. A thread that is given none takes its own from the OS.
/// (crypto's are always the OS's.)
BRONZE_EMBED_API void setRandomSeed(uint64_t seed);

/// 64 bits of the calling thread's Math.random generator: for a host's own
/// generator to start from, so that it repeats when Math.random does.
BRONZE_EMBED_API uint64_t randomBits();

/// What Date and Intl take for the time, in milliseconds since 1970, on every
/// thread; null for the system's clock again.
BRONZE_EMBED_API void setWallClock(double (*nowMs)());

/// That time: what a host's own dates take, to agree with the program's.
BRONZE_EMBED_API double wallClockMs();

}  // namespace bronze::embed

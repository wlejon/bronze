#pragma once

#include <cstdint>

namespace bronze::runtime {

/// The time in whole milliseconds since 1970, as Date reads it: the system's,
/// or the clock a host has set (embed_repeatable.h).
double rtWallClockMs();
void rtSetWallClock(double (*nowMs)());

/// The calling thread's Math.random generator (builtin_math.cpp).
void rtSeedRandom(uint64_t seed);
uint64_t rtRandomBits();

}  // namespace bronze::runtime

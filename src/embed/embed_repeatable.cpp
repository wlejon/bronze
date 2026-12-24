#include "embed/embed_repeatable.h"

#include "runtime/wall_clock.h"

namespace bronze::embed {

void setRandomSeed(uint64_t seed) { runtime::rtSeedRandom(seed); }
uint64_t randomBits() { return runtime::rtRandomBits(); }
void setWallClock(double (*nowMs)()) { runtime::rtSetWallClock(nowMs); }
double wallClockMs() { return runtime::rtWallClockMs(); }

}  // namespace bronze::embed

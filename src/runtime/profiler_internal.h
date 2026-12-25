#pragma once

// What profiler.cpp (the sampler thread) hands profiler_report.cpp (the
// aggregation at stop): the raw log and the symbols its frames were resolved
// to while their code was still installed.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "runtime/profiler.h"

namespace bronze::runtime::profiler_detail {

enum class SymKind : uint8_t { Native, Jit, Aot, Interp };

struct Sym {
    SymKind kind = SymKind::Native;
    std::string name;
    std::string tier;
    std::string module;
    std::string file;
    uint32_t line = 0;
    // Jit and Interp: the function's MIR name, to ask at stop whether the
    // baseline tier rejected it.
    std::string mirName;
    // Native: the pc to symbolize at stop (functions merge by their start).
    uint64_t pc = 0;
};

// One sample in the log:
//   header  (relMs << 32) | (threadIndex << 16) | (nativeCount << 8) | interpCount
//   moment  (tag << 32) | microseconds past relMs
//   nativeCount x (sp, sym)      innermost first
//   interpCount x (address, sym) innermost first
// A frame's sym word has the source line it is at in its upper half: an index
// into Collected::sites, 0 for none.
inline uint64_t packHeader(uint64_t relMs, uint32_t thread, uint32_t nNative, uint32_t nInterp) {
    return (relMs << 32) | (uint64_t(thread & 0xFFFF) << 16) | (uint64_t(nNative & 0xFF) << 8) | (nInterp & 0xFF);
}
inline uint32_t headerThread(uint64_t h) { return uint32_t(h >> 16) & 0xFFFF; }
inline uint32_t headerNative(uint64_t h) { return uint32_t(h >> 8) & 0xFF; }
inline uint32_t headerInterp(uint64_t h) { return uint32_t(h) & 0xFF; }
inline uint64_t packMoment(double relMs, uint32_t tag) {
    return (uint64_t(tag) << 32) | uint32_t((relMs - double(uint64_t(relMs))) * 1000.0);
}
inline double momentMs(uint64_t header, uint64_t moment) {
    return double(header >> 32) + double(uint32_t(moment)) / 1000.0;
}
inline uint32_t momentTag(uint64_t moment) { return uint32_t(moment >> 32); }

struct Site {
    std::string file;
    uint32_t line = 0;
};

struct Collected {
    uint32_t hz = 0;
    double durationMs = 0;
    uint64_t passes = 0;
    uint64_t otherPasses = 0;
    bool truncated = false;
    std::vector<uint64_t> log;
    std::vector<Sym> syms;
    std::vector<Site> sites{Site{}};
    std::vector<ProfilerThread> threads;
};

// Aggregates `c` into `out` (profiler_report.cpp).
void aggregate(Collected& c, const ProfilerStopOptions& options, ProfilerResult& out);

// What setMirNameDescriber and setInterpretedLine were given (profiler_names.cpp).
MirNameDescriber mirNameDescriber() noexcept;
InterpretedLine interpretedLine() noexcept;

}  // namespace bronze::runtime::profiler_detail

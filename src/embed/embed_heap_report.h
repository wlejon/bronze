#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

#include "embed/embed.h"

// What is on the calling thread's heap, by kind of object, and what keeps it
// there. Two looks at the heap with work in between show what the work left
// behind (heapReport's `since`).
//
// Each look is a full collection, and is subject to the GC contract above
// collectGarbage.
namespace bronze::embed {

// The heap at one moment. Holds nothing alive.
struct HeapCensus {
    struct Count {
        uint64_t count = 0;
        uint64_t bytes = 0;
    };
    std::map<std::string, Count> groups;
    // Where the objects were, for telling a new one from an old one: a hint,
    // since the collector moves young objects.
    std::unordered_set<uint64_t> addresses;
    uint64_t objects = 0;
    uint64_t bytes = 0;
};

// One reference on the way from a root to an object.
struct HeapPathStep {
    std::string via;   // ".cache", "[3]", "captured by handler", "" when not known
    std::string what;  // the object it leads to
};

struct HeapGroup {
    // A class, `Obj{a,b}` for plain objects by their first keys, a closure or
    // function by name, `Array`, `String`, a buffer's type.
    std::string name;
    uint64_t count = 0;
    uint64_t bytes = 0;  // an object's slots and an array's elements included
    int64_t addedCount = 0;
    int64_t addedBytes = 0;
    // The shortest way to one of them (to a new one, for a group that grew),
    // from a global, a module or the host if there is one, else from the stack.
    std::vector<HeapPathStep> path;
};

// An object, by what would be freed with it.
struct HeapHolder {
    std::string name;
    uint64_t retainedBytes = 0;
    std::vector<HeapPathStep> path;
};

struct HeapReport {
    uint64_t objects = 0;
    uint64_t bytes = 0;
    int64_t addedObjects = 0;
    int64_t addedBytes = 0;
    // By bytes; with `since`, only what grew, by how much.
    std::vector<HeapGroup> groups;
    // By retained bytes. Empty with `since`.
    std::vector<HeapHolder> largest;
};

BRONZE_EMBED_API HeapCensus heapCensus();
// At most `limit` groups and holders.
BRONZE_EMBED_API HeapReport heapReport(const HeapCensus* since = nullptr, size_t limit = 20);

BRONZE_EMBED_API std::string formatHeapPath(const std::vector<HeapPathStep>& path);
// For a terminal; `compared` as the report was made.
BRONZE_EMBED_API std::string formatHeapReport(const HeapReport& report, bool compared);

}  // namespace bronze::embed

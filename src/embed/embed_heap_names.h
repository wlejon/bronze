#pragma once

#include <cstdint>
#include <unordered_map>

#include "embed/embed_gc.h"

namespace bronze::embed {

// The places in `HeapSnapshot::edges` by their ends, `from << 32 | to`.
using HeapEdgePlaces = std::unordered_map<uint64_t, uint32_t>;

inline uint64_t heapEdgeKey(uint32_t from, uint32_t to) { return (uint64_t{from} << 32) | to; }

// Says of each reference of a snapshot just taken what holds it: a property,
// an element, a Map's entry. It reads the objects at the snapshot's addresses,
// so nothing may have been allocated on the JS heap since.
void nameHeapReferences(HeapSnapshot& snapshot, const std::unordered_map<uintptr_t, uint32_t>& nodeAt,
                        const HeapEdgePlaces& edgeAt);

}  // namespace bronze::embed

#pragma once

// WHAT AN INSTRUCTION INVALIDATES: the pass's one memory model.
//
// il::effectsOf says which abstract location classes (il::Loc) an
// instruction reads and writes. That is enough to be correct and too coarse
// to be useful for the speculation forms: every `slot.store` writes `Slots`,
// yet a store to slot 3 cannot change what a load of slot 5 reads. So an
// access here is the effect table's LocSet PLUS, for the handful of keyed
// accesses, the precise place it touches, read off the instruction's own
// operands and immediates (effects.h invites exactly this refinement). An
// access without a place touches "anywhere in its LocSet".
//
// THE INVALIDATION RULE (writeKillsRead), which every job uses:
//   1. A read of an initialized immutable binding (`env.get` with
//      `envImmutable`) is killed by nothing: the slot is never written again.
//   2. A write whose LocSet does not meet the read's LocSet kills nothing.
//   3. If either side has no place, it kills (the LocSets met), unless the read
//      is of a fresh unescaped object (`objectPlace`) or a depth-0 slot of a
//      local unescaped env record (`isLocalUnescapedEnv`), which an unknown
//      or unplaced write cannot reach.
//   4. Both have places of the same kind:
//        slot     same slot number AND the two objects may alias;
//        element  the arrays may alias AND the indices are not two
//                 different constants;
//        env      same slot index AND NOT (same record value at different
//                 depths, which are different records of one chain); a
//                 depth-0 access to a local unescaped env only meets another
//                 depth-0 access to the same SSA value;
//        module   always (one location).
//        array    the arrays may alias (the header words of one array:
//                 its length, kind and element block pointer);
//   5. Places of different kinds: kills, unless both name an object (slot,
//      element, shape, array) and the two objects cannot alias.
// `callsUnknown` arrives as a write of every location (effects.h) and so kills
// everything but rule 1.
//
// ALIASING (AliasInfo): two different SSA values may name the same object,
// except when
//   - one of them is a FRESH, NON-ESCAPING allocation: the result of an
//     allocating op (location.cpp) whose every use is the object operand of
//     a non-capturing access or the state of a `leave` / `resume.call`.
//     Nothing else can hold such an object, so no other value names it. A
//     way out of S hands the object to G, but no instruction of S runs after
//     it (a `resume.call` is followed by its `leave`), so it is not an
//     escape for S. Flow-insensitive otherwise: an object that escapes
//     anywhere (an edge argument, a call, a store of it as a value) may alias
//     everywhere;
//   - or one of them is an allocation A and the other's definition comes
//     strictly before A's on every path (its block strictly dominates A's,
//     or it is earlier in A's block): wherever both are available, the other
//     was last evaluated before A last made its object, so it cannot hold
//     that object. (A path reaching a use of both through a later
//     evaluation of the other without passing A again would make A not
//     dominate the use.)
// Environment records are never treated as fresh: a record is reachable
// through its children's parent links, which the depth of an access walks.

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "il/effects.h"
#include "il/il.h"
#include "opt/core/cfg.h"

namespace bronze::opt {
class FactEnv;
}

namespace bronze::opt::redundancy {

enum class Place : uint8_t {
    None,       // anywhere in the access's LocSet
    Slot,       // named-property slot `a` of object `base`
    Elem,       // element `index` of array `base`
    TypedElem,  // element `index` of typed-array view `base`
    Env,        // slot `b` of the record `a` parent hops above `base`
    ModuleEnv,  // the module scope's record pointer
    Shape,      // the shape word of object `base`
    Array,      // the header words of array `base`: length, kind, element block
    MemberCell, // module member cell / closure slot `a`
};

struct Location {
    Place place = Place::None;
    ValueId base = kNoValue;
    ValueId index = kNoValue;
    int64_t a = 0;
    int64_t b = 0;

    bool operator==(const Location&) const = default;
};

struct Access {
    il::LocSet locs;
    Location where;
    // Rule 1 above; only ever set on a read.
    bool immutable = false;

    bool empty() const { return locs.empty(); }
};

// Module-wide alias facts computed once before runRedundancyModule:
// which functions always return a fresh allocation, which module-scope
// env slots (envDepth == 0 of the single ModuleEnvSet record) are initialized
// once from a single-use fresh allocation and never written elsewhere, and
// which module-scope env slots only ever hold interned string literals or
// identity-only values (`undefined`, `null`, `bool`, functions, fresh allocs).
class ModuleAliasInfo {
public:
    explicit ModuleAliasInfo(const il::Module& module);

    bool isDistinctSlot(uint32_t envIndex) const;
    bool isHeapUnescapedSlot(uint32_t envIndex) const;
    bool returnsFreshAlloc(uint32_t calleeIndex) const;
    bool isInternedStringOrUndefSlot(uint32_t envIndex, bool readIsImmutable) const;
    bool isIdentityOnlySlot(uint32_t envIndex, bool readIsImmutable) const;
    bool isPinnedTypedArrayCtorKey(uint32_t keyIndex) const;

private:
    std::vector<uint8_t> distinctSlots_;
    std::vector<uint8_t> heapUnescapedSlots_;
    std::vector<uint8_t> freshReturns_;
    std::vector<uint32_t> canonical_;
    std::vector<uint8_t> strModSlots_;
    std::vector<uint8_t> strDepthBad_;
    std::vector<uint8_t> idModSlots_;
    std::vector<uint8_t> idDepthBad_;
    std::vector<uint8_t> typedArrayCtorKeys_;
};

// Which values are fresh non-escaping allocations, and which hold an i32
// constant. Built from the function as it stands; a snapshot like a Cfg.
class AliasInfo {
public:
    // `dom` (of `fn` as it stands) enables the ordering rule; without it only
    // fresh allocations are told apart.
    explicit AliasInfo(const il::Function& fn, const DomTree* dom = nullptr,
                       const ModuleAliasInfo* moduleAlias = nullptr);

    // Whether `a` and `b` may name the same object. A value always may alias
    // itself. When `facts` is given, objects with disjoint proven shapes (or
    // array vs typed-array tags) cannot alias.
    bool mayAlias(ValueId a, ValueId b, const FactEnv* facts = nullptr) const;
    bool mayAlias(ValueId a, ValueId b) const;
    // Whether two TypedArray views may share a backing ArrayBuffer. Distinct
    // view objects (e.g. Float64Array and Uint32Array over the same buffer)
    // still alias in memory unless one is a fresh unshared numeric-length
    // TypedArray that has not escaped or was allocated after the other existed.
    bool mayShareBuffer(ValueId a, ValueId b) const;
    bool isFreshUnescaped(ValueId v) const { return v < fresh_.size() && fresh_[v] != 0; }
    bool isLocalUnescapedEnv(ValueId v) const { return v < localEnv_.size() && localEnv_[v] != 0; }
    std::optional<int32_t> constI32(ValueId v) const;

private:
    // Whether `v`'s definition comes strictly before allocation `a`'s.
    bool definedBefore(ValueId v, ValueId a) const;

    const DomTree* dom_ = nullptr;
    std::vector<uint8_t> fresh_;
    std::vector<uint8_t> localEnv_;
    std::vector<uint8_t> alloc_;
    std::vector<uint32_t> moduleSlot_;
    std::vector<uint8_t> heapUnescapedModSlot_;
    std::vector<uint8_t> fromHeapLoad_;
    // Each value's defining block and position in it (-1 for a block
    // parameter; function parameters have block kNoBlock: before everything).
    std::vector<BlockId> defBlock_;
    std::vector<int32_t> defPos_;
    std::vector<uint8_t> isConst_;
    std::vector<int32_t> constValue_;
};

// The read and write an instruction makes, from its effects (pass
// `il::effectsOf(inst)`). A `callsUnknown` instruction reads and writes every
// location, without a place.
Access readOf(const il::Instruction& inst, const il::Effects& effects);
Access writeOf(const il::Instruction& inst, const il::Effects& effects);

// The rule above: whether `write` may change what `read` reads.
bool writeKillsRead(const Access& write, const Access& read, const AliasInfo& alias,
                    const FactEnv* facts = nullptr);
// Whether two accesses may touch the same memory at all, immutability ignored
// (a read of an immutable binding still OBSERVES the store that initialized
// it). Used by dead store elimination.
bool mayOverlap(const Access& x, const Access& y, const AliasInfo& alias,
                const FactEnv* facts = nullptr);
// Whether two places are certainly the same memory: same kind, same base
// value, same slot / depth / index.
bool sameLocation(const Location& x, const Location& y, const AliasInfo& alias);

// The value a keyed store writes (`slot.store`, `elem.store`, `env.set`,
// `module.env.set`), or kNoValue for every other instruction —
// `env.init.tdz` included: it writes the uninitialized marker, which no
// read may be handed.
ValueId storedValue(const il::Instruction& inst);

// A union of writes: the coarse part (locations written with no known place)
// and up to kMaxPrecise keyed writes, past which they fold into the coarse
// part. Used for what a region of blocks writes: the paths between a
// dominator and a join, or a loop body.
class WriteSet {
public:
    static constexpr size_t kMaxPrecise = 64;

    void add(const Access& write);
    void addAll(const WriteSet& other);
    // Whether some write in the set kills `read` (writeKillsRead).
    bool kills(const Access& read, const AliasInfo& alias, const FactEnv* facts = nullptr) const;
    // Every location class written, places dropped: what FactEnv kills by.
    il::LocSet allLocs() const;
    bool empty() const { return coarse_.empty() && precise_.empty(); }

private:
    il::LocSet coarse_;
    std::vector<Access> precise_;
    bool directEnvOverflow_ = false;
};

// The writes of each block's instructions.
std::vector<WriteSet> blockWriteSets(const il::Function& fn);

// Whether operand `slot` of `inst` uses its value without capturing it, and
// whether `op` constructs a fresh heap allocation. Shared by AliasInfo and
// ModuleAliasInfo.
bool nonCapturingUse(const il::Instruction& inst, size_t slot);
bool isAllocation(il::Op op);

// What every path from `from` (exclusive) to `to` (inclusive when a path
// loops back through it) writes, for `from` dominating `to`: the precise
// counterpart of opt::writesBetween, walked the same way.
// `deadEdge(p, b)`, when given, says the edge p -> b is known never taken (a
// branch the walk has folded); paths through it do not count.
WriteSet regionWrites(const Cfg& cfg, const std::vector<WriteSet>& writes, BlockId from, BlockId to,
                      const std::function<bool(BlockId, BlockId)>* deadEdge = nullptr);

}  // namespace bronze::opt::redundancy

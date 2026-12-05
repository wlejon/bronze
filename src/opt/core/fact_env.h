#pragma once

// The facts that hold at a point, kept over a walk of the dominator tree.
//
// Entering a block pushes a scope and adds what its entry edge proves;
// walking its instructions kills, at each one, the memory facts its effects
// write; leaving its subtree pops the scope, which undoes both the additions
// AND the kills — a kill in one subtree says nothing about a sibling, whose
// paths never passed the killing instruction.
//
// `walkWithFacts` does all of that for a pass, including the part a plain
// dominator walk gets wrong: at a JOIN (a block with more than one incoming
// edge, a loop header among them) the facts of its immediate dominator only
// hold if nothing on any path from that dominator to the join writes what
// they depend on, so the walker kills by the writes of every block on those
// paths, loop bodies included, before the pass sees the block.

#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/edge_facts.h"
#include "opt/core/uses.h"

namespace bronze::opt {

// The most specific tag a value is known to have.
enum class ValueTag : uint8_t {
    Unknown,
    I32,      // a Number holding an int32
    Number,   // in the double box
    Object,   // a heap object
    Nullish,  // null or undefined
};

class FactEnv {
public:
    // Scopes. Every push is matched by a pop, innermost first.
    void push();
    void pop();
    size_t depth() const { return scopes_.size(); }

    void add(const Fact& fact);
    void addAll(const std::vector<Fact>& facts);
    // Drops every live fact that depends on a location `effects` writes.
    void killBy(const il::Effects& effects);
    void killLocs(il::LocSet writes);
    // Shorthand for killBy(effectsOf(inst)), for walking a block.
    void stepOver(const il::Instruction& inst);

    // Whether a fact of `kind` about `v` (with `imm`, and for InBounds/PtrEq
    // `other`) is known to hold (true), known not to (false), or unknown.
    // The newest matching fact answers.
    std::optional<bool> known(FactKind kind, ValueId v, int64_t imm = 0,
                              ValueId other = kNoValue) const;

    std::optional<bool> boolValue(ValueId v) const;
    ValueTag tagOf(ValueId v) const;
    bool isI32(ValueId v) const { return known(FactKind::I32, v) == true; }
    bool isNumber(ValueId v) const { return known(FactKind::Number, v) == true; }
    // An object test, or any fact only an object can satisfy (a shape, an
    // array kind, a callee).
    bool isObject(ValueId v) const;
    bool isNotHole(ValueId v) const { return known(FactKind::Hole, v) == false; }
    // The layout cell `v`'s shape is known to be, if any. `v` is an object or
    // a shape word (edge_facts.h Shape).
    std::optional<uint32_t> shapeOf(ValueId v) const;
    // The cells `v`'s shape is known to be one of (ascending), when the live
    // Shape and ShapeSet facts bound it: their intersection less the cells
    // failed tests ruled out. Empty only on a path that cannot run.
    std::optional<std::vector<uint32_t>> shapeSet(ValueId v) const;
    // Live `member.cell` indices whose pointer matched shape Ptr `v`.
    std::vector<uint32_t> memberCells(ValueId v) const;
    // The module function `v` is known to be the code of, if any.
    std::optional<uint32_t> calleeOf(ValueId v) const;
    // A dense-array fact covering index `index`: `is.dense_array v, k` held
    // for some k >= index.
    bool isDenseArray(ValueId v, int32_t index = 0) const;
    // Whether any live holding `is.dense_array` fact proves the array-index hazard is clear.
    bool hasAnyDenseArray() const { return liveDenseHolding_ > 0; }
    // An Array: `is.array`, dense or plain.
    bool isArray(ValueId v) const;
    // Whether a holding `is.typed_array` fact (of any kind) is known of `v`.
    bool isTypedArray(ValueId v) const;
    // Whether a holding `is.typed_array` fact for exact element kind `kind` holds of `v`.
    bool isTypedArrayKind(ValueId v, int32_t kind) const;
    // Whether live `FactKind::HasOwn` facts decide `shape.has_own v, keyIndex, mode`.
    std::optional<bool> knownHasOwn(ValueId v, uint32_t keyIndex, int32_t mode) const;
    bool isString(ValueId v) const { return known(FactKind::String, v) == true; }
    bool inBounds(ValueId index, ValueId length) const {
        return known(FactKind::InBounds, index, 0, length) == true;
    }
    // Whether a holding InRange fact puts base + c in [0, length) for every
    // c in lo..hi (any length when `length` is kNoValue).
    bool inRange(ValueId base, ValueId length, int32_t lo, int32_t hi) const;
    // Whether a holding InRange fact about `base` (offsets lo..hi below its
    // length, an int32) has lo <= k <= hi + 1: then base + k is an int32 at
    // least zero, since base + k <= base + hi + 1 <= length <= INT32_MAX.
    bool sumFits(ValueId base, int32_t k) const;
    // Whether non-negative constant index `maxIndex` is known < length.
    bool constInBounds(ValueId length, int32_t maxIndex) const;

    // Distinct upper limits `other` from live holding `InBounds` / `InRange(lo == 0)` facts on `v`.
    std::vector<ValueId> inBoundsLimits(ValueId v) const;
    // Tightest non-negative upper bound on `v` implied by an `InBounds` / `InRange` against a `ConstI32` length.
    std::optional<int32_t> constUpperBound(
        ValueId v, const std::function<const il::Instruction*(ValueId)>& defOf) const;
    bool isNonNeg(ValueId v, const std::function<const il::Instruction*(ValueId)>& defOf) const;
    bool affineSpanFits(ValueId base, ValueId limit, ValueId len,
                        const std::function<const il::Instruction*(ValueId)>& defOf) const;
    bool affineSubSpanFits(ValueId base, ValueId inv, ValueId limit, ValueId len,
                           const std::function<const il::Instruction*(ValueId)>& defOf) const;

    // Every live fact, oldest first (for dumps and tests).
    std::vector<Fact> live() const;

private:
    struct LogEntry {
        uint32_t fact;
        bool added;  // false: a kill
    };
    void indexFact(uint32_t i);
    // shapeSet's work: the bound (nullopt: none), and the cells ruled out.
    std::optional<std::vector<uint32_t>> shapeBound(ValueId v, std::vector<uint32_t>* excluded) const;
    void unindexFact(uint32_t i);

    std::vector<Fact> facts_;
    std::vector<uint8_t> alive_;
    std::vector<uint32_t> dependent_;  // indices of facts with a non-empty dependsOn
    std::unordered_map<ValueId, std::vector<uint32_t>> byValue_;
    std::vector<LogEntry> log_;
    std::vector<size_t> scopes_;
    uint32_t liveDenseHolding_ = 0;
};

// The union of the writes of every instruction in each block.
std::vector<il::LocSet> blockWrites(const il::Function& fn);

// The writes on every path from `from` (exclusive: its own instructions are
// the caller's to have accounted for) to `to` (inclusive, when a path loops
// back through it), where `from` dominates `to`. Paths through a throw edge
// count the whole throwing block.
il::LocSet writesBetween(const Cfg& cfg, const std::vector<il::LocSet>& writes, BlockId from,
                         BlockId to);

// Walks every reachable block in dominator-tree preorder (children
// ascending), calling `visit(b, env)` with `env` holding exactly the facts
// known on entry to `b`. `visit` walks the block's instructions itself,
// querying `env` and calling `env.stepOver(inst)` after each one it keeps, so
// its children see the facts as the block leaves them. `visit` may add facts
// of its own; they are scoped to the block's subtree. `visit` must not edit
// the CFG.
void walkWithFacts(const il::Function& fn, const Cfg& cfg, const DomTree& dom, const DefUse& defs,
                   FactEnv& env, const std::function<void(BlockId, FactEnv&)>& visit);

}  // namespace bronze::opt

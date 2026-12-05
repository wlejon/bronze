#pragma once

// What a branch edge proves.
//
// A speculated function's guards are ordinary `br`s, so everything it knows
// it knows from edges: the true edge of `br (is.i32 %x)` proves %x holds an
// int32, the false edge that it does not. `branchFacts` reads a `br`'s
// condition back to the test that made it and answers the facts each edge
// carries; fact_env.h holds them over a dominator-tree walk.
//
// A fact about a VALUE (its tag, which function it is, `i < len` between two
// SSA values) holds for as long as the value does. A fact about an object's
// MEMORY (its shape, its array kind) holds only until something writes that
// memory, so it carries the LocSet it depends on and dies at the first
// instruction whose effects write any of it (FactEnv::killBy). Such a fact is
// only derived when its test sits in the branch's own block with no write of
// those locations between the test and the branch; otherwise the edge proves
// it about a moment that has passed.

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "il/effects.h"
#include "il/il.h"
#include "opt/core/cfg.h"
#include "opt/core/uses.h"

namespace bronze::opt {

enum class FactKind : uint8_t {
    BoolValue,   // value (bool) is `imm` (0 or 1)
    I32,         // value is a Number holding an int32 (`is.i32`)
    Number,      // value is in the double box (`is.number`)
    Object,      // value is a heap object (`is.object`)
    Nullish,     // value is null or undefined (`is.nullish`)
    Hole,        // value is the array hole (`is.hole`)
    // value has the shape of layout cell `imm`. About an object (Dynamic) it
    // depends on Shapes; about a shape word (a Ptr `load.shape` result) it is
    // a fact about the value and never ends.
    Shape,
    // value's shape is one of the layout cells `cells` (`shape.in`); about an
    // object or a shape word as Shape is.
    ShapeSet,
    DenseArray,  // value passes `is.dense_array value, imm`; depends on Shapes, ArrayLen, Elements
    PlainArray,    // value passes `is.plain_array`; depends on Shapes
    PlainFunction, // value passes `is.plain_function`; depends on Shapes
    TypedArray,  // value passes `is.typed_array value, imm`; with the pristine bit depends on Shapes, Heap
    Array,       // value is an Array (`is.array`): about the value, it never ends
    Callee,      // value is a function whose code is module function `imm` (`fn.code_is`)
    FnConstructs, // value passes `fn.constructs`; depends on FnFields
    MemberCell,  // shape Ptr `value` matched `member.cell imm`; depends on Protos
    InBounds,    // (uint32)value < (uint32)other (`in.bounds`)
    // value + c is in [0, other) for every c from imm's low half to its high
    // half (packRange), exactly: a widened `in.bounds x, n, +span` with x the
    // i32 `add` of value and a non-negative constant (offsetForm).
    InRange,
    // (uint32)imm < (uint32)value: non-negative constant index proven < length `value`.
    ConstBound,
    PtrEq,       // ptr value == ptr other (a `ptr.eq` that is not a shape test)
    String,      // value is a string primitive (`typeof.is value, string`)
    NoOvf,       // i32 op (imm: 0=Add, 1=Sub, 2=Mul) on (value, other) does not overflow i32 (nor -0 for Mul)
    NonNeg,      // i32 value >= 0
    Le,          // i32 value <= i32 other
    // Shape Ptr or object value satisfies `shape.has_own` with imm = packHasOwn(keyIndex, mode).
    HasOwn,
};

inline int64_t packHasOwn(uint32_t keyIndex, int32_t mode) {
    return static_cast<int64_t>((static_cast<uint64_t>(keyIndex) << 32) | static_cast<uint32_t>(mode));
}
inline uint32_t hasOwnKey(int64_t imm) { return static_cast<uint32_t>(static_cast<uint64_t>(imm) >> 32); }
inline int32_t hasOwnMode(int64_t imm) { return static_cast<int32_t>(static_cast<uint32_t>(imm)); }

const char* factKindName(FactKind kind);

// An InRange fact's immediate: offsets lo..hi (both non-negative).
inline int64_t packRange(int32_t lo, int32_t hi) {
    return static_cast<int64_t>((static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 32) | static_cast<uint32_t>(lo));
}
inline int32_t rangeLo(int64_t imm) { return static_cast<int32_t>(static_cast<uint32_t>(imm)); }
inline int32_t rangeHi(int64_t imm) { return static_cast<int32_t>(static_cast<uint64_t>(imm) >> 32); }

// `v` as base + c: unwraps up to 16 chained i32 `add`s with non-negative
// `const.i32` operands (either side) accumulating `total <= INT32_MAX`.
// `defOf(v)` is v's defining instruction or null.
template <typename DefOf>
std::pair<ValueId, int32_t> offsetForm(ValueId v, const DefOf& defOf) {
    ValueId cur = v;
    int64_t total = 0;
    for (int depth = 0; depth < 16; ++depth) {
        const il::Instruction* d = defOf(cur);
        if (d == nullptr || d->op != il::Op::Add || d->type != il::Type::I32 || d->operands.size() != 2) break;
        bool matched = false;
        for (int side = 0; side < 2; ++side) {
            const il::Instruction* k = defOf(d->operands[side]);
            if (k != nullptr && k->op == il::Op::ConstI32 && k->immI32 >= 0 &&
                total + k->immI32 <= INT32_MAX) {
                total += k->immI32;
                cur = d->operands[1 - side];
                matched = true;
                break;
            }
        }
        if (!matched) break;
    }
    return {cur, static_cast<int32_t>(total)};
}

struct Fact {
    FactKind kind = FactKind::BoolValue;
    // False: the NEGATION is what is known (the false edge of a test).
    bool holds = true;
    ValueId value = kNoValue;
    ValueId other = kNoValue;  // InBounds: the length; PtrEq: the second pointer
    int64_t imm = 0;
    // The locations whose write kills this fact; empty for a fact about a value.
    il::LocSet dependsOn;
    // ShapeSet: the cells, ascending.
    std::vector<uint32_t> cells;

    bool operator==(const Fact&) const = default;
};

struct EdgeFacts {
    std::vector<Fact> onTrue;   // hold on the `br`'s then-edge
    std::vector<Fact> onFalse;  // hold on its else-edge
};

// The facts each edge of block `b`'s terminating `br` proves. Empty when the
// block does not end in a `br`. Always includes the condition's own value
// (BoolValue) on each edge.
EdgeFacts branchFacts(const il::Function& fn, const DefUse& defs, BlockId b, const Cfg* cfg = nullptr);

// The facts that hold on ENTRY to `b` because of the edge into it: the
// branch facts of that edge when `b` has exactly one incoming edge and it is
// a branch arm; nothing otherwise (a join, a jump, a throw edge, the entry).
std::vector<Fact> entryFacts(const il::Function& fn, const Cfg& cfg, const DefUse& defs, BlockId b);

}  // namespace bronze::opt

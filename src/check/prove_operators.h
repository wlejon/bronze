#pragma once

#include "check/operator_world.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace brass {
class Function;
}

namespace bronze::check {

// The equality, relational, arithmetic, bitwise and update operators against
// ECMA-262, for every pair of values.
//
// Two proofs meet at the same transcription of the standard (OperatorWorld's
// isLooselyEqual, relational, applyBinary and the rest, step for step):
//   - the runtime's: the source the operator runs (runtime/loose_eq.h,
//     runtime/relational.h, runtime/arithmetic.h) is executed beside the
//     standard's steps on symbolic values, and on every path the two give one
//     answer, or both raise, and convert the same objects in the same order
//     with the same hint;
//   - the compiler's: the machine IR a function with the operator in it
//     compiles to, its inline tests and stubs included, returns what the
//     standard says, with a call of the runtime standing for what the first
//     proof established.
//
// Taken as given are the conversions and compares themselves (rtToNumber,
// rtStringToBigInt, the BigInt compares, StringHeader::equals and lessThan),
// the facts of a String's and a BigInt's header that operandFacts states, and
// that no hole reaches an operator. rtToPrimitive has a proof of its own
// (check/prove_to_primitive.h).

struct OperatorProof {
    bool proven = false;
    PathExplorer::Stats stats;
    // Not proven: two operands that show it, or what could not be decided.
    std::string failure;

    void add(const PathExplorer::Stats& s);
    // With what a part of it, proven apart, found.
    void join(const OperatorProof& part) {
        add(part.stats);
        if (failure.empty()) failure = part.failure;
    }
};

// What an operator answers: a value, or a truth to be one.
struct OperatorAnswer {
    OperatorAnswer(bool b) : truth(b) {}
    OperatorAnswer(SymBool b) : truth(b) {}
    OperatorAnswer(SymValue v) : value(v), isValue(true) {}
    PathExplorer::Node bits(brass::verify::BVContext& ctx) const;

    SymValue value;
    bool truth = false;
    bool isValue = false;
};

// What the standard makes of some operands, asked through the world. For a
// compiled function, the strings its source spells follow the operands, in the
// order the code first reads them.
using OperatorMeaning = std::function<OperatorAnswer(OperatorWorld&, const std::vector<SymValue>&)>;

// An implementation of an operator over OperatorWorld against its meaning; a
// unary one takes no notice of its second operand. `raw` builds the queries
// without the solver's own rewrites.
using OperatorBody = std::function<OperatorAnswer(OperatorWorld&, SymValue, SymValue)>;
OperatorProof proveOperator(const OperatorBody& body, const OperatorMeaning& meaning, bool raw = false);

// The runtime's own.
bool runtimeLooselyEqual(OperatorWorld& w, SymValue a, SymValue b);
bool runtimeRelational(runtime::RelOp op, OperatorWorld& w, SymValue a, SymValue b);
SymValue runtimeArithmetic(runtime::ArithOp op, OperatorWorld& w, SymValue a, SymValue b);

// A compiled function of `paramCount` untyped parameters, against what the
// standard makes of it, for every value of each. Where that converts Objects,
// each way every conversion can end (it throws, or answers a primitive of one
// shape or another) is a case of its own.
OperatorProof proveCompiledOperator(const brass::Function& mir, size_t firstSourceParam, size_t paramCount,
                                    const OperatorMeaning& meaning);

// The stub two BigInts are ordered by (-1, 0 or 1), for every two of up to
// `maxLimbs` limbs of 64 bits.
OperatorProof proveCompiledBigIntOrder(const brass::Function& stub, uint32_t maxLimbs);

}  // namespace bronze::check

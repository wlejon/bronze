#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "check/limb_world.h"

// That the algorithms of support/limbs.h, by which BigInts are added,
// subtracted, multiplied and divided, answer what arithmetic says: each is run
// over limbs that may be anything (limb_world.h), and what it leaves, read as
// one number, is shown to be the sum, the difference, the product, or the
// quotient and remainder, on every way through it.
namespace bronze::check {

struct LimbProof {
    bool proven = false;
    std::string failure;
    size_t ways = 0;
};

using LimbArray = Integers::Limb*;
using ConstLimbArray = const Integers::Limb*;

// The algorithms a proof runs. A test puts wrong ones in their place.
struct LimbAlgorithms {
    std::function<int(Integers&, ConstLimbArray, size_t, ConstLimbArray, size_t)> compare;
    std::function<size_t(Integers&, ConstLimbArray, size_t)> trimmed;
    std::function<void(Integers&, ConstLimbArray, size_t, ConstLimbArray, size_t, LimbArray)> add, subtract, multiply;
    std::function<Integers::Limb(Integers&, LimbArray, size_t, const Integers::Limb&, const Integers::Limb&)> multiplyAdd;
    std::function<Integers::Limb(Integers&, LimbArray, Integers::Limb, ConstLimbArray, size_t)> subtractProduct;
    std::function<void(Integers&, LimbArray, ConstLimbArray, size_t)> addBack;
    std::function<Integers::Limb(Integers&, LimbArray, ConstLimbArray, size_t)> quotientDigit;
    std::function<void(Integers&, ConstLimbArray, size_t, ConstLimbArray, size_t, LimbArray, LimbArray, LimbArray)>
        longDivide;
    std::function<Integers::Limb(Integers&, ConstLimbArray, size_t, Integers::Limb, LimbArray)> divideByLimb;
    std::function<void(Integers&, ConstLimbArray, size_t, ConstLimbArray, size_t, ConstLimbArray, LimbArray, LimbArray)>
        barrettGuess;
    std::function<void(Integers&, LimbArray, ConstLimbArray, size_t)> takeWhole;
    std::function<void(Integers&, ConstLimbArray, size_t, Integers::Limb, LimbArray)> modulo256, modulo255;

    // Of runtime/signed_limbs.h.
    std::function<size_t(Integers&, ConstLimbArray, size_t, bool, ConstLimbArray, size_t, bool, LimbArray, bool&)>
        addSigned;
    std::function<size_t(Integers&, runtime::limbs::BitOp, ConstLimbArray, size_t, bool, ConstLimbArray, size_t, bool,
                         LimbArray, bool&)>
        bitwise;
    std::function<size_t(Integers&, ConstLimbArray, size_t, size_t, const Integers::Places*, LimbArray)> shiftLeft;
    std::function<size_t(Integers&, ConstLimbArray, size_t, bool, size_t, const Integers::Places*, LimbArray)>
        shiftRight;

    static LimbAlgorithms runtime();
};

// Each for operands of up to `most` limbs.
LimbProof proveCompare(const LimbAlgorithms& run, size_t most);
LimbProof proveTrimmed(const LimbAlgorithms& run, size_t most);
LimbProof proveAdd(const LimbAlgorithms& run, size_t most);
LimbProof proveSubtract(const LimbAlgorithms& run, size_t most);
LimbProof proveMultiply(const LimbAlgorithms& run, size_t most);
LimbProof proveMultiplyAdd(const LimbAlgorithms& run, size_t most);
LimbProof proveSubtractProduct(const LimbAlgorithms& run, size_t most);
LimbProof proveAddBack(const LimbAlgorithms& run, size_t most);
// Given what is proven of those two.
LimbProof proveQuotientDigit(const LimbAlgorithms& run, size_t most);
// Given what is proven of `quotientDigit`.
LimbProof proveLongDivide(const LimbAlgorithms& run, size_t most);
LimbProof proveDivideByLimb(const LimbAlgorithms& run, size_t most);
// Of a divisor of up to four limbs and a dividend of up to twice as many.
LimbProof proveBarrettGuess(const LimbAlgorithms& run);
// Of what is less than three times the divisor.
LimbProof proveTakeWhole(const LimbAlgorithms& run);
LimbProof proveModulo256(const LimbAlgorithms& run);
LimbProof proveModulo255(const LimbAlgorithms& run);

// With every sign. That the operands of a bitwise operator are read as their
// two's complements, from the lowest limb to one that is all sign, that what
// comes of those limbs is again a two's complement, and the answer its number.
LimbProof proveAddSigned(const LimbAlgorithms& run, size_t most);
LimbProof proveBitwise(const LimbAlgorithms& run, size_t most);
// a * 2^s, and floor(a / 2^s).
LimbProof proveShiftLeft(const LimbAlgorithms& run, size_t most);
LimbProof proveShiftRight(const LimbAlgorithms& run, size_t most);

}  // namespace bronze::check

#pragma once

#include "check/path_explorer.h"
#include "check/prove_operators.h"
#include "support/number_bits.h"

#include <brass/runtime/pow_cases.hpp>

#include <cstdint>
#include <functional>
#include <vector>

namespace bronze::check {

// A word of 64 bits that may be any.
struct BitWord {
    PathExplorer* explorer = nullptr;
    PathExplorer::Node node = 0;
};
BitWord operator&(BitWord a, BitWord b);
BitWord operator|(BitWord a, BitWord b);
BitWord operator+(BitWord a, BitWord b);
BitWord operator-(BitWord a, BitWord b);
BitWord operator<<(BitWord a, BitWord by);
BitWord operator>>(BitWord a, BitWord by);
SymBool operator==(BitWord a, BitWord b);
SymBool operator!=(BitWord a, BitWord b);
SymBool operator<(BitWord a, BitWord b);
SymBool operator>(BitWord a, BitWord b);
SymBool operator<=(BitWord a, BitWord b);
SymBool operator>=(BitWord a, BitWord b);
// With a constant.
BitWord constantLike(BitWord a, uint64_t c);
#define BRONZE_BIT_WORD_WITH(result, op) \
    inline result operator op(BitWord a, uint64_t b) { return a op constantLike(a, b); }
BRONZE_BIT_WORD_WITH(BitWord, &)
BRONZE_BIT_WORD_WITH(BitWord, |)
BRONZE_BIT_WORD_WITH(BitWord, +)
BRONZE_BIT_WORD_WITH(BitWord, -)
BRONZE_BIT_WORD_WITH(SymBool, ==)
BRONZE_BIT_WORD_WITH(SymBool, !=)
BRONZE_BIT_WORD_WITH(SymBool, <)
BRONZE_BIT_WORD_WITH(SymBool, >)
BRONZE_BIT_WORD_WITH(SymBool, <=)
BRONZE_BIT_WORD_WITH(SymBool, >=)
#undef BRONZE_BIT_WORD_WITH
BitWord operator<<(BitWord a, int by);
BitWord operator>>(BitWord a, int by);

// The world of support/number_bits.h over such words.
class NumberWorld {
public:
    using Word = BitWord;
    // A rest that was taken: of `of` * 2^by, by the divisor.
    struct Rest {
        Word of, divisor, rest;
        int by;
    };

    explicit NumberWorld(PathExplorer& explorer) : explorer_(explorer), ctx_(explorer.context()) {}

    Word word(uint64_t c) { return {&explorer_, ctx_.make_const(c, 64)}; }
    int leadingZeros(Word a);
    // Thrown there for a rest, where a case is only of the steps to it.
    struct AtRest {};
    void stopAtRest() { stop_ = true; }
    // What the case says a count may be.
    void expect(int64_t count) { counts_.push_back(count); }
    int64_t count(Word a);
    SymBool either(SymBool a, SymBool b) { return {&explorer_, ctx_.make_binary(brass::verify::BVOp::Or, a.node, b.node, 1)}; }
    Word rest(Word a, Word m) { return shiftedRest(a, 0, m); }
    Word shiftedRest(Word r, int by, Word m);

    const std::vector<Rest>& rests() const { return rests_; }
    Word any(const std::string& name, uint32_t bits = 64);
    SymBool truth(const std::string& name) { return {&explorer_, ctx_.make_var(name, 1)}; }
    void given(SymBool fact) { explorer_.assume(fact.node); }

private:
    PathExplorer& explorer_;
    brass::verify::BVContext& ctx_;
    std::vector<int64_t> counts_;
    std::vector<Rest> rests_;
    bool stop_ = false;
};

struct NumberAlgorithms {
    using W = NumberWorld;
    using Word = BitWord;
    // An answer, or that it is worked out from the base without its sign.
    using Power = brass::math::PowCase<BitWord>;
    using Leading = LeadingBits<W, SymBool>;
    std::function<Word(W&, Word)> toInt32Far;
    std::function<Word(W&, Word, SymBool, int64_t)> nearest;
    std::function<void(W&, Leading&, Word, int)> takeDigit;
    std::function<WholeNumber<W>(W&, Word)> wholeOf;
    std::function<int(W&, uint32_t, Word, SymBool, Word, const std::function<int()>&)> orderWithNumber;
    std::function<Word(W&, Word, Word)> remainder;
    std::function<Power(W&, Word, Word)> power;
    static NumberAlgorithms runtime();
};

// Each for every Number there is: the exponents in turn, any mantissa.
OperatorProof proveToInt32Far(const NumberAlgorithms& run);
// (Or a part of so many of it, by its cases.)
OperatorProof proveNearest(const NumberAlgorithms& run, uint32_t part = 0, uint32_t parts = 1);
OperatorProof proveTakeDigit(const NumberAlgorithms& run);
OperatorProof proveWholeOf(const NumberAlgorithms& run);
OperatorProof proveOrderWithNumber(const NumberAlgorithms& run);
OperatorProof proveRemainder(const NumberAlgorithms& run, uint32_t part = 0, uint32_t parts = 1);
OperatorProof provePowerCases(const NumberAlgorithms& run);

}  // namespace bronze::check

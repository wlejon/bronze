#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "check/integer_facts.h"
#include "check/prove_limbs.h"

// That the powers, the digits and the wrapping of BigInts (runtime/bigint_steps.h)
// are what they should be, given that products, quotients and differences are
// (prove_limbs.h): the same source is run over integers that may be any.
namespace bronze::check {

class WholeWorld {
public:
    using Integer = Poly;
    using Small = Poly;
    using Emit = std::function<void(const Poly&)>;

    // Runs `body` once for each way its questions can be answered.
    static size_t everyWay(const std::function<void(WholeWorld&)>& body);

    Integer nothing() { return Poly(); }
    Small noSmall() { return Poly(); }
    Integer product(const Integer& a, const Integer& b) { return a * b; }
    Integer difference(const Integer& a, const Integer& b) { return a - b; }
    bool isZero(const Integer& a) { return isNothing(a); }
    bool isNothing(const Small& s);
    bool isLess(const Integer& a, const Integer& b);
    Small quotient(Integer& a, const Small& d);
    void timesPlus(Integer& a, const Small& m, const Small& s) { a = a * m + s; }
    Small smallTimes(const Small& s, const Small& r, const Small& d) { return s * r + d; }
    Small smallRest(Small& s, const Small& r);

    Poly unknown();
    // A number of more limbs than this is not gone through.
    void allow(size_t limbs) { limbs_ = limbs; }
    void given(const Poly& notNegative) { facts_.push_back(notNegative); }
    // Not negative, by what is known and `also`.
    bool shown(const Poly& p, std::vector<Poly> also = {}) const;
    // That it is 0, for else what it is a part of would be more than it is.
    // No more digits are taken of a limb: what is left of it is 0, if it must be.
    void endLimb();
    bool mustBeNothing(const Small& s) const;
    // With every number that was divided as its divisor so many times and the rest.
    Poly settled(Poly p) const;

private:
    bool ask();
    Poly divided(Poly& a, const Poly& d);
    std::vector<Poly> facts_;
    std::vector<std::pair<uint32_t, Poly>> found_;
    // The radix as often as the limb at hand was divided, and what that left,
    // each rest times its place.
    Poly place_ = Poly(1);
    Poly left_;
    std::vector<Poly> rests_;
    uint32_t unknowns_ = 0;
    size_t limbs_ = SIZE_MAX;
    std::vector<bool>* script_ = nullptr;
    size_t at_ = 0;
};

struct BigIntSteps {
    using W = WholeWorld;
    std::function<Poly(W&, const Poly&, uint64_t)> power;
    std::function<Poly(W&, const std::function<Poly(size_t)>&, size_t, const Poly&, uint32_t)> readDigits;
    std::function<void(W&, const Poly&, const Poly&, const Poly&, uint32_t, const W::Emit&)> writeDigits;
    std::function<Poly(W&, bool, const Poly&, const Poly&)> wrapUnsigned;
    std::function<Poly(W&, bool, const Poly&, const Poly&, const Poly&, bool&)> wrapSigned;
    static BigIntSteps runtime();
};

LimbProof provePower(const BigIntSteps& run, uint64_t most);
// In any radix, of up to so many digits; and of numbers of up to so many limbs of digits.
LimbProof proveReadDigits(const BigIntSteps& run, size_t most);
LimbProof proveWriteDigits(const BigIntSteps& run, size_t most);
LimbProof proveWrap(const BigIntSteps& run);

}  // namespace bronze::check

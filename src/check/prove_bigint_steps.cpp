#include "check/prove_bigint_steps.h"

#include "check/limb_cases.h"
#include "runtime/bigint_steps.h"

namespace bronze::check {

using W = WholeWorld;
using Refuted = Integers::Refuted;

namespace {
// Where what is known contradicts itself, there is nothing to show.
struct NoWay {};
void claim(bool holds, const char* what) {
    if (!holds) throw Refuted{std::string("not shown: ") + what};
}
}  // namespace

size_t W::everyWay(const std::function<void(W&)>& body) {
    std::vector<bool> script;
    size_t ways = 0;
    for (;;) {
        W w;
        w.script_ = &script;
        try {
            body(w);
        } catch (const NoWay&) {
        }
        if (++ways > 4096) throw Refuted{"too many ways"};
        script.resize(w.at_);
        while (!script.empty() && script.back()) script.pop_back();
        if (script.empty()) return ways;
        script.back() = true;
    }
}

bool W::ask() {
    if (at_ == script_->size()) script_->push_back(false);
    return (*script_)[at_++];
}

Poly W::unknown() {
    const Poly p = Poly::unknown(unknowns_++);
    given(p);
    return p;
}

bool W::shown(const Poly& p, std::vector<Poly> also) const {
    std::vector<Poly> known;
    for (const Poly& f : facts_) known.push_back(settled(f));
    for (const Poly& f : also) known.push_back(settled(f));
    known.push_back(Poly(-1) - settled(p));
    return impossibleTogether(known);
}

Poly W::settled(Poly p) const {
    for (const auto& [id, value] : found_) p = p.with(id, value);
    return p;
}

bool W::mustBeNothing(const Small& s) const {
    const Poly some = settled(s) - Poly(1);
    std::vector<Poly> known = rests_;
    for (const Poly& f : facts_) known.push_back(f);
    for (Poly& f : known) f = settled(f);
    known.push_back(some);
    known.push_back(some * place_);
    return impossibleTogether(known);
}

bool W::isNothing(const Small& s) {
    const Poly now = settled(s);
    if (const auto c = now.constant()) return *c == 0;
    if (shown(now - Poly(1))) return false;
    if (shown(Poly() - now) || mustBeNothing(now) || ask()) {
        // Then it is 0 wherever it is named.
        if (now.terms().size() == 1 && now.degree() == 1) found_.push_back({now.terms().begin()->first[0], Poly()});
        given(Poly() - now);
        return true;
    }
    given(now - Poly(1));
    return false;
}

bool W::isLess(const Integer& a, const Integer& b) {
    if (shown(b - a - Poly(1))) return true;
    if (shown(a - b)) return false;
    const bool less = ask();
    given(less ? b - a - Poly(1) : a - b);
    return less;
}

Poly W::divided(Poly& a, const Poly& d) {
    // a = q * d + r, 0 <= r < d.
    const Poly q = unknown(), r = unknown(), now = settled(a);
    given(d - Poly(1) - r);
    if (now.terms().size() != 1 || now.degree() != 1) throw Refuted{"divides what has no name"};
    found_.push_back({now.terms().begin()->first[0], q * d + r});
    a = q;
    return r;
}

void W::endLimb() {
    if (!settled(left_).isZero() && mustBeNothing(left_)) (void)isNothing(left_);
    place_ = Poly(1);
    rests_.clear();
    left_ = Poly();
}

Poly W::quotient(Integer& a, const Small& d) {
    endLimb();
    if (limbs_-- == 0) throw NoWay{};
    return divided(a, d);
}

Poly W::smallRest(Small& s, const Small& r) {
    if (settled(s).isZero()) return Poly();
    const Poly rest = divided(s, r);
    rests_.push_back(rest * place_);
    place_ = place_ * r;
    left_ = s;
    return rest;
}

BigIntSteps BigIntSteps::runtime() {
    namespace r = bronze::runtime;
    return {[](W& w, const Poly& b, uint64_t e) { return r::wholePower(w, b, e); },
            [](W& w, const std::function<Poly(size_t)>& digit, size_t n, const Poly& radix, uint32_t per) {
                return r::readDigits(w, digit, n, radix, per);
            },
            [](W& w, const Poly& n, const Poly& radix, const Poly& power, uint32_t per, const W::Emit& emit) {
                r::writeDigits(w, n, radix, power, per, emit);
            },
            [](W& w, bool negative, const Poly& low, const Poly& whole) { return r::wrapUnsigned(w, negative, low, whole); },
            [](W& w, bool negative, const Poly& low, const Poly& half, const Poly& whole, bool& below) {
                return r::wrapSigned(w, negative, low, half, whole, below);
            }};
}

// 6.1.6.2.3: the mathematical value of base raised to the power exponent.
LimbProof provePower(const BigIntSteps& run, uint64_t most) {
    return prove([&](LimbProof& proof) {
        Poly power(1);
        for (uint64_t e = 1; e <= most; ++e) {
            proof.ways += W::everyWay([&](W& w) {
                const Poly base = w.unknown();
                power = power * base;
                claim(run.power(w, base, e) == power, "the power is so many of the base");
            });
        }
    });
}

LimbProof proveReadDigits(const BigIntSteps& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t n = 1; n <= most; ++n) {
            for (const uint32_t perLimb : {1, 2, 3, 12, 19, 63}) {
                proof.ways += W::everyWay([&](W& w) {
                    const Poly radix = w.unknown();
                    std::vector<Poly> digits;
                    Poly value;
                    for (size_t i = 0; i < n; ++i) {
                        digits.push_back(w.unknown());
                        value = value * radix + digits[i];
                    }
                    const Poly read = run.readDigits(w, [&](size_t i) { return digits.at(i); }, n, radix, perLimb);
                    claim(read == value, "the number is that of its digits");
                });
            }
        }
    });
}

LimbProof proveWriteDigits(const BigIntSteps& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (const uint32_t perLimb : {1, 2, 3, 5}) {
            proof.ways += W::everyWay([&](W& w) {
                const Poly radix = w.unknown(), number = w.unknown();
                w.given(radix - Poly(2));
                w.given(number - Poly(1));
                std::vector<Poly> places(perLimb + 1, Poly(1));
                for (uint32_t i = 1; i <= perLimb; ++i) places[i] = places[i - 1] * radix;
                std::vector<Poly> digits;
                w.allow(most);
                run.writeDigits(w, number, radix, places[perLimb], perLimb, [&](const Poly& d) {
                    digits.push_back(d);
                });
                // Of each limb but the last nothing is left once its digits are
                // out: a rest less than radix^perLimb of which q * radix^perLimb
                // were left would have a q of 0.
                Poly value, place(1);
                for (const Poly& d : digits) {
                    claim(w.shown(d) && w.shown(radix - Poly(1) - d), "a digit is less than the radix");
                    value += d * place;
                    place = place * radix;
                }
                w.endLimb();
                claim(w.settled(number) == w.settled(value), "the digits are the number");
                claim(w.shown(digits.back() - Poly(1)), "the first digit is not 0");
            });
        }
    });
}

// 21.2.2.1 BigInt.asIntN and 21.2.2.2 BigInt.asUintN: modulo 2^bits, and that
// less 2^bits from 2^(bits - 1) up.
LimbProof proveWrap(const BigIntSteps& run) {
    return prove([&](LimbProof& proof) {
        for (const bool negative : {false, true}) {
            proof.ways += W::everyWay([&](W& w) {
                // The number is `times` * whole + low, or that negated.
                const Poly half = w.unknown(), whole = half + half, low = w.unknown();
                w.given(half - Poly(1));
                w.given(whole - Poly(1) - low);
                const auto check = [&](const Poly& answer, const Poly& from, const Poly& to) {
                    // number - answer is a multiple of `whole`.
                    const Poly off = w.settled(negative ? Poly() - low - answer : low - answer);
                    claim(off.isZero() || off == Poly() - whole || off == whole || off == Poly() - whole - whole,
                          "the answer differs by a multiple of 2^bits");
                    claim(w.shown(answer - from) && w.shown(to - Poly(1) - answer), "the answer has so many bits");
                };
                check(run.wrapUnsigned(w, negative, low, whole), Poly(), whole);
                bool below = false;
                const Poly magnitude = run.wrapSigned(w, negative, low, half, whole, below);
                check(below ? Poly() - magnitude : magnitude, Poly() - half, half);
            });
        }
    });
}

}  // namespace bronze::check

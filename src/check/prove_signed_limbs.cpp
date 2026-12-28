#include "check/limb_cases.h"

namespace bronze::check {

namespace {

using Limb = Integers::Limb;
using runtime::limbs::BitOp;

Poly withSign(const Poly& p, bool negative) { return negative ? Poly() - p : p; }

std::string signs(bool aneg, bool bneg) { return std::string(aneg ? ", -" : ", +") + (bneg ? "-" : "+"); }

// A magnitude as a BigInt has it: no zero at the top.
Limbs magnitude(Integers& w, size_t n) {
    Limbs a = w.number(n);
    if (n) w.given(a[n - 1].p - Poly(1));
    return a;
}

}  // namespace

LimbProof proveAddSigned(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 0; an <= most; ++an) {
            for (size_t bn = 0; bn <= most; ++bn) {
                // Numbers of one length may have zeros at the top.
                for (const bool aneg : {false, true}) {
                    for (const bool bneg : {false, true}) {
                        theCase(proof, sizes(an, bn) + signs(aneg, bneg), [&](Integers& w) {
                            w.lookUpTo(std::max(an, bn));
                            const Limbs a = an == bn ? w.number(an) : magnitude(w, an);
                            const Limbs b = an == bn ? w.number(bn) : magnitude(w, bn);
                            Limbs out(std::max(an, bn) + 1);
                            bool neg = false;
                            const size_t n = run.addSigned(w, a.data(), an, aneg, b.data(), bn, bneg, out.data(), neg);
                            const Poly sum = withSign(w.value(a, 0, an), aneg) + withSign(w.value(b, 0, bn), bneg);
                            claimSame(w, out, n, withSign(sum, neg), "the sum", {});
                        });
                    }
                }
            }
        }
    });
}

LimbProof proveBitwise(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (const BitOp op : {BitOp::And, BitOp::Or, BitOp::Xor}) {
            for (size_t an = 0; an <= most; ++an) {
                for (size_t bn = 0; bn <= most; ++bn) {
                    for (int sign = 0; sign < 4; ++sign) {
                        const bool aneg = sign & 1, bneg = sign & 2;
                        if ((aneg && an == 0) || (bneg && bn == 0)) continue;
                        theCase(proof, sizes(an, bn) + signs(aneg, bneg), [&](Integers& w) {
                            w.lookUpTo(std::max(an, bn) + 1);
                            w.followCarries();
                            const Limbs a = magnitude(w, an), b = magnitude(w, bn);
                            Limbs out(std::max(an, bn) + 1);
                            bool neg = false;
                            const size_t n = run.bitwise(w, op, a.data(), an, aneg, b.data(), bn, bneg, out.data(), neg);
                            const auto& asked = w.asked();
                            if (asked.size() != n) throw Integers::Refuted{"not one question for each limb"};
                            Limbs x, y, r;
                            for (const auto& q : asked) {
                                if (q.op != op) throw Integers::Refuted{"another operator is asked"};
                                x.push_back(q.a);
                                y.push_back(q.b);
                                r.push_back(q.answer);
                            }
                            // The operands' two's complements, and nothing but their signs past them.
                            const auto isComplement = [&](const Limbs& digits, const Limbs& of, size_t count, bool minus) {
                                const Poly value = w.value(of, 0, count);
                                claimSame(w, digits, n, minus ? w.power(n) - value : value, "an operand's two's complement", {});
                            };
                            isComplement(x, a, an, aneg);
                            isComplement(y, b, bn, bneg);
                            using Sign = Integers::Sign;
                            const bool allAbove = n >= an && n >= bn;
                            const bool top = n > 0 && asked[n - 1].signA == (aneg ? Sign::Minus : Sign::Plus) &&
                                             asked[n - 1].signB == (bneg ? Sign::Minus : Sign::Plus);
                            if (!allAbove || ((aneg || bneg) && !top)) {
                                throw Integers::Refuted{"not shown: the limbs left out are all sign"};
                            }
                            // The answer's sign is what comes of the operands'.
                            const bool wanted = op == BitOp::And ? aneg && bneg : op == BitOp::Or ? aneg || bneg : aneg != bneg;
                            if (neg != wanted) throw Integers::Refuted{"not the sign of the answer"};
                            const Poly value = w.value(r, 0, n);
                            claimSame(w, out, n, neg ? w.power(n) - value : value, "the answer's magnitude", {});
                        });
                    }
                }
            }
        }
    });
}

LimbProof proveShiftLeft(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 1; an <= most; ++an) {
            for (size_t whole = 0; whole <= most; ++whole) {
                for (const bool parts : {false, true}) {
                    theCase(proof, sizes(an, whole) + (parts ? " and places" : ""), [&](Integers& w) {
                        const Integers::Places k = w.places();
                        const Limbs a = w.number(an);
                        Limbs out(whole + an + 1);
                        const size_t n = run.shiftLeft(w, a.data(), an, whole, parts ? &k : nullptr, out.data());
                        w.claimEqual(w.value(out, 0, n), w.value(a, 0, an) * w.power(whole) * (parts ? k.up : Poly(1)),
                                     "the number times the power of two");
                    });
                }
            }
        }
    });
}

LimbProof proveShiftRight(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 1; an <= most; ++an) {
            for (size_t whole = 0; whole < an; ++whole) {
                for (int kind = 0; kind < 4; ++kind) {
                    const bool parts = kind & 1, neg = kind & 2;
                    theCase(proof, sizes(an, whole) + (parts ? " and places" : "") + (neg ? ", -" : ", +"), [&](Integers& w) {
                        const Integers::Places k = w.places();
                        w.followCarries();
                        const Limbs a = w.number(an);
                        Limbs out(an - whole + 1);
                        const size_t n = run.shiftRight(w, a.data(), an, neg, whole, parts ? &k : nullptr, out.data());
                        const Poly by = w.power(whole) * (parts ? k.up : Poly(1));
                        // 0 <= a - floor(a / by) * by < by, each with its sign.
                        const Poly lost = withSign(w.value(a, 0, an) - w.value(out, 0, n) * by, neg);
                        Hints also;
                        bounds(w, a, whole, also);
                        for (const Poly& f : Hints(w.facts())) {
                            for (size_t i = 1; i <= whole; ++i) also.push_back(f * w.power(i));
                            if (whole) also.push_back(f * w.power(whole - 1) * k.up);
                        }
                        w.claim(lost, "the floor is not too large", also, {k.down});
                        w.claim(by - Poly(1) - lost, "the floor is not too small", also, {k.down});
                    });
                }
            }
        }
    });
}

}  // namespace bronze::check

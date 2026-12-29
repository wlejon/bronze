#include "check/limb_cases.h"

namespace bronze::check {

using Limb = Integers::Limb;

LimbAlgorithms LimbAlgorithms::runtime() {
    namespace l = runtime::limbs;
    LimbAlgorithms run;
    run.compare = [](auto& w, auto... a) { return l::compare(w, a...); };
    run.trimmed = [](auto& w, auto... a) { return l::trimmed(w, a...); };
    run.add = [](auto& w, auto... a) { l::add(w, a...); };
    run.subtract = [](auto& w, auto... a) { l::subtract(w, a...); };
    run.multiply = [](auto& w, auto... a) { l::multiply(w, a...); };
    run.multiplyAdd = [](auto& w, auto... a) { return l::multiplyAdd(w, a...); };
    run.subtractProduct = [](auto& w, auto... a) { return l::subtractProduct(w, a...); };
    run.addBack = [](auto& w, auto... a) { l::addBack(w, a...); };
    run.quotientDigit = [](auto& w, auto... a) { return l::quotientDigit(w, a...); };
    run.longDivide = [](auto& w, auto... a) { l::longDivide(w, a...); };
    run.divideByLimb = [](auto& w, auto... a) { return l::divideByLimb(w, a...); };
    run.barrettGuess = [](auto& w, auto... a) { l::barrettGuess(w, a...); };
    run.takeWhole = [](auto& w, auto... a) { l::takeWhole(w, a...); };
    run.modulo256 = [](auto& w, auto... a) { l::modulo256(w, a...); };
    run.modulo255 = [](auto& w, auto... a) { l::modulo255(w, a...); };
    run.addSigned = [](auto& w, auto&&... a) { return l::addSigned(w, a...); };
    run.bitwise = [](auto& w, auto&&... a) { return l::bitwise(w, a...); };
    run.shiftLeft = [](auto& w, auto... a) { return l::shiftLeft(w, a...); };
    run.shiftRight = [](auto& w, auto... a) { return l::shiftRight(w, a...); };
    return run;
}

LimbProof proveCompare(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 0; an <= most; ++an) {
            for (size_t bn = 0; bn <= most; ++bn) {
                theCase(proof, sizes(an, bn), [&](Integers& w) {
                    w.lookUpTo(std::max(an, bn));
                    const Limbs a = w.number(an), b = w.number(bn);
                    if (an) w.given(a[an - 1].p - Poly(1));
                    if (bn) w.given(b[bn - 1].p - Poly(1));
                    const int order = run.compare(w, a.data(), an, b.data(), bn);
                    const Poly more = w.value(a, 0, an) - w.value(b, 0, bn);
                    if (order > 0) w.claim(more - Poly(1), "the first is more");
                    else if (order < 0) w.claim(Poly(-1) - more, "the first is less");
                    else {
                        w.claim(more, "they are equal");
                        w.claim(Poly() - more, "they are equal");
                    }
                });
            }
        }
    });
}

LimbProof proveTrimmed(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t n = 0; n <= most; ++n) {
            theCase(proof, std::to_string(n) + " limbs", [&](Integers& w) {
                const Limbs a = w.number(n);
                const size_t left = run.trimmed(w, a.data(), n);
                for (size_t i = left; i < n; ++i) w.claim(Poly() - a[i].p, "what is dropped is zero");
                if (left) w.claim(a[left - 1].p - Poly(1), "the top is not zero");
            });
        }
    });
}

LimbProof proveAdd(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 1; an <= most; ++an) {
            for (size_t bn = 0; bn <= an; ++bn) {
                theCase(proof, sizes(an, bn), [&](Integers& w) {
                    const Limbs a = w.number(an), b = w.number(bn);
                    Limbs out(an + 1);
                    run.add(w, a.data(), an, b.data(), bn, out.data());
                    claimSame(w, out, an + 1, w.value(a, 0, an) + w.value(b, 0, bn), "the sum", {});
                });
            }
        }
    });
}

LimbProof proveSubtract(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 1; an <= most; ++an) {
            for (size_t bn = 0; bn <= an; ++bn) {
                theCase(proof, sizes(an, bn), [&](Integers& w) {
                    const Limbs a = w.number(an), b = w.number(bn);
                    const Poly difference = w.value(a, 0, an) - w.value(b, 0, bn);
                    w.given(difference);
                    Limbs out(an);
                    run.subtract(w, a.data(), an, b.data(), bn, out.data());
                    claimSame(w, out, an, difference, "the difference", {});
                });
            }
        }
    });
}

LimbProof proveMultiply(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 1; an <= most; ++an) {
            for (size_t bn = 1; bn <= most; ++bn) {
                theCase(proof, sizes(an, bn), [&](Integers& w) {
                    const Limbs a = w.number(an), b = w.number(bn);
                    Limbs out(an + bn);
                    run.multiply(w, a.data(), an, b.data(), bn, out.data());
                    w.claimEqual(w.value(out, 0, an + bn), w.value(a, 0, an) * w.value(b, 0, bn), "the product");
                });
            }
        }
    });
}

LimbProof proveMultiplyAdd(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t n = 0; n <= most; ++n) {
            theCase(proof, std::to_string(n) + " limbs", [&](Integers& w) {
                Limbs a = w.number(n);
                const Limbs by = w.number(2);
                const Poly answer = w.value(a, 0, n) * by[0].p + by[1].p;
                const Limb top = run.multiplyAdd(w, a.data(), n, by[0], by[1]);
                w.claimEqual(w.value(a, 0, n) + top.p * w.power(n), answer, "the product and the sum");
            });
        }
    });
}

LimbProof proveSubtractProduct(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t n = 1; n <= most; ++n) {
            theCase(proof, std::to_string(n) + " limbs", [&](Integers& w) {
                Limbs u = w.number(n + 1);
                const Limbs v = w.number(n), q = w.number(1);
                const Poly left = w.value(u, 0, n + 1) - q[0].p * w.value(v, 0, n);
                const Limb borrow = run.subtractProduct(w, u.data(), q[0], v.data(), n);
                w.claimEqual(w.value(u, 0, n + 1) - borrow.p * w.power(n + 1), left, "what is left, and the borrow");
            });
        }
    });
}

LimbProof proveAddBack(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t n = 1; n <= most; ++n) {
            theCase(proof, std::to_string(n) + " limbs", [&](Integers& w) {
                Limbs u = w.number(n + 1);
                const Limbs v = w.number(n);
                const Poly sum = w.value(u, 0, n + 1) + w.value(v, 0, n);
                run.addBack(w, u.data(), v.data(), n);
                // Less than B^(n+1), and short of the sum by a multiple of it.
                (void)over(sum - w.value(u, 0, n + 1), w, n + 1);
            });
        }
    });
}

LimbProof proveQuotientDigit(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t n = 2; n <= most; ++n) {
            theCase(proof, std::to_string(n) + " limbs", [&](Integers& w) {
                const Poly B = w.base(), one(1);
                Limbs u = w.number(n + 1);
                const Limbs v = w.number(n);
                const Poly before = w.value(u, 0, n + 1), divisor = w.value(v, 0, n);
                // The top bit of v is set, and the digit is a limb.
                w.given(v[n - 1].p + v[n - 1].p - B);
                w.given(divisor * B - before - one);
                // The parts below the limbs the guess looks at, as one number each.
                const Poly tailU = w.value(u, 0, n - 2), tailV = w.value(v, 0, n - 2), place = w.power(n - 2);
                Hints tails;
                bounds(w, u, n - 2, tails);
                bounds(w, v, n - 2, tails);
                // The digit is a limb, so the top limb of u is at most v's.
                {
                    Hints also = tails;
                    also.push_back((v[n - 2].p) * place);
                    also.push_back((B - one - v[n - 2].p) * place * B);
                    for (const size_t i : {n - 2, n - 1}) also.push_back(u[i].p * w.power(i));
                    for (const Poly& t : Hints(tails)) also.push_back(t * B);
                    w.claim(v[n - 1].p - u[n].p, "the top limb is at most the divisor's", also, {w.power(n)});
                    w.given(v[n - 1].p - u[n].p);
                }
                w.given(before);
                w.scaleBy(divisor);
                const Limb q = run.quotientDigit(w, u.data(), v.data(), n);
                const Poly after = w.value(u, 0, n + 1), left = before - q.p * divisor;
                Hints also = {tailU,          place - one - tailU,         tailV, place - one - tailV,
                              q.p * tailV,    q.p * (place - one - tailV), (B - one - q.p) * tailV,
                              (B - one - q.p) * (place - one - tailV),     q.p * v[n - 2].p * place,
                              (B - one - q.p) * v[n - 2].p * place,        (B - one - q.p) * (B - one - v[n - 2].p) * place,
                              q.p * (B - one - v[n - 2].p) * place,        after, w.power(n + 1) - one - after};
                // What was found out about the top limbs, in their place.
                const Hints known = w.facts();
                for (const Poly& f : known) {
                    if (f.terms().size() > 12) continue;
                    also.push_back(f * place);
                    also.push_back(f * place * B);
                    also.push_back(f * w.power(n));
                    also.push_back(f * w.power(n + 1));
                }
                w.claim(left, "the digit is not too large", also);
                w.claim(divisor - one - left, "the digit is not too small", also);
                claimSame(w, u, n + 1, left, "what is left is u - q * v",
                          {left, w.power(n) - one - divisor, divisor - one - left, w.power(n + 1) - w.power(n)});
            });
        }
    });
}

LimbProof proveLongDivide(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 2; an <= most; ++an) {
            for (size_t bn = 2; bn <= an; ++bn) {
                theCase(proof, sizes(an, bn), [&](Integers& w) {
                    (void)w.places();
                    const Limbs a = w.number(an), b = w.number(bn);
                    w.given(b[bn - 1].p - Poly(1));
                    Limbs u(an + 1), v(bn + 1), q(an + 1 - bn);
                    run.longDivide(w, a.data(), an, b.data(), bn, u.data(), v.data(), q.data());
                    const Poly rest = w.value(u, 0, bn);
                    // Shifted back, the remainder could only have lost a part of a unit.
                    const Poly lost = w.value(a, 0, an) - w.value(q, 0, q.size()) * w.value(b, 0, bn) - rest;
                    for (const Poly& p : {lost, Poly() - lost}) {
                        w.claim(p, "the dividend is quotient times divisor and the remainder", {}, {w.places().up});
                    }
                    w.claim(w.value(b, 0, bn) - Poly(1) - rest, "the remainder is less than the divisor", {},
                            {w.places().up});
                });
            }
        }
    });
}

LimbProof proveDivideByLimb(const LimbAlgorithms& run, size_t most) {
    return prove([&](LimbProof& proof) {
        for (size_t an = 1; an <= most; ++an) {
            theCase(proof, std::to_string(an) + " limbs", [&](Integers& w) {
                const Limbs a = w.number(an), d = w.number(1);
                w.given(d[0].p - Poly(1));
                Limbs q(an);
                const Limb rem = run.divideByLimb(w, a.data(), an, d[0], q.data());
                w.claimEqual(w.value(a, 0, an), w.value(q, 0, an) * d[0].p + rem.p,
                             "the dividend is quotient times divisor and the remainder");
                w.claim(d[0].p - Poly(1) - rem.p, "the remainder is less than the divisor");
            });
        }
    });
}

LimbProof proveBarrettGuess(const LimbAlgorithms& run) {
    return prove([&](LimbProof& proof) {
        for (size_t k = 2; k <= 4; ++k) {
            for (size_t an = k; an <= 2 * k; ++an) {
                theCase(proof, sizes(an, k), [&](Integers& w) {
                    const Poly one(1);
                    const Limbs a = w.number(an), b = w.number(k), mu = w.number(k + 1);
                    const Poly dividend = w.value(a, 0, an), divisor = w.value(b, 0, k);
                    // mu * b + missing = B^(2k), and `missing` is less than b.
                    const Poly inverse = w.value(mu, 0, k + 1), missing = w.power(2 * k) - inverse * divisor;
                    w.given(missing);
                    w.given(divisor - one - missing);
                    w.given(divisor - w.power(k - 1));
                    Limbs product(an + 2), r(k + 1);
                    run.barrettGuess(w, a.data(), an, b.data(), k, mu.data(), product.data(), r.data());
                    // The three floors, and what each drops.
                    const Poly place = w.power(k + 1), high = w.value(a, k - 1, an + 1 - k);
                    const Poly q = w.value(product, k + 1, an + 1 - k), dropped = w.value(product, 0, k + 1);
                    w.claimEqual(q * place + dropped, high * inverse, "the product with the inverse");
                    const Poly below = w.value(a, 0, k - 1), rest = dividend - q * divisor;
                    Hints also;
                    const auto range = [&](const Limbs& n, size_t from, size_t count, const Poly& times) {
                        also.push_back(w.value(n, from, count) * times);
                        also.push_back((w.power(count) - one - w.value(n, from, count)) * times);
                    };
                    range(a, 0, k - 1, place);
                    range(a, k - 1, an + 1 - k, divisor);
                    range(product, 0, k + 1, divisor);
                    also.push_back(high * missing);
                    also.push_back(high * (divisor - one - missing));
                    also.push_back((divisor - w.power(k - 1)) * place);
                    also.push_back(high);
                    also.push_back(divisor);
                    also.push_back((w.power(k + 1) - w.power(an + 1 - k)) * divisor);
                    also.push_back(place - one);
                    w.claim(rest, "the guess is not too large", also, {place});
                    w.claim(divisor * Poly(3) - one - rest, "the guess is at most two too small", also, {place});
                    claimSame(w, r, k + 1, rest, "what is left is a - q * b",
                              {rest, divisor * Poly(3) - one - rest, w.power(k) - one - divisor,
                               w.power(k + 1) - w.power(k) * Poly(4)});
                });
            }
        }
    });
}

LimbProof proveTakeWhole(const LimbAlgorithms& run) {
    return prove([&](LimbProof& proof) {
        for (size_t k = 2; k <= 4; ++k) {
            theCase(proof, std::to_string(k) + " limbs", [&](Integers& w) {
                w.lookUpTo(k);
                Limbs r = w.number(k + 1);
                const Limbs b = w.number(k);
                const Poly before = w.value(r, 0, k + 1), divisor = w.value(b, 0, k);
                w.given(b[k - 1].p - Poly(1));
                w.given(divisor * Poly(3) - Poly(1) - before);
                run.takeWhole(w, r.data(), b.data(), k);
                const Poly rest = w.value(r, 0, k + 1);
                w.claim(Poly() - r[k].p, "the remainder has the divisor's length");
                w.claim(divisor - Poly(1) - rest, "the remainder is less than the divisor");
                const Poly taken = before - rest;
                if (taken.isZero() || taken == divisor || taken == divisor * Poly(2)) return;
                throw Integers::Refuted{"not shown: whole divisors are taken away"};
            });
        }
    });
}

namespace {

// c is what the divisor is short of `round`.
template <class Run>
void proveNearPower(LimbProof& proof, const Run& run, bool halves) {
    for (size_t an = 4; an <= 8; ++an) {
        theCase(proof, std::to_string(an) + " limbs", [&](Integers& w) {
            if (halves) w.halves();
            w.lookUpTo(4);
            const Limbs a = w.number(an);
            const Poly round = halves ? w.half() * w.power(3) : w.power(4);
            const uint32_t id = w.name();
            const Poly c = Poly::unknown(id), divisor = round - c;
            w.given(c - Poly(1));
            w.given(halves ? w.half() - Poly(1) - c - c : w.base() - Poly(1) - c);
            if (halves) {
                w.cap(c, 2, w.half() - Poly(1));
                w.cap(c + c, 1, w.half() - Poly(1));
            }
            Limbs r(4);
            run(w, a.data(), an, Limb{c}, r.data());
            const Poly rest = w.value(r, 0, 4), taken = w.settled(w.value(a, 0, an) - rest);
            // A polynomial that is 0 where the divisor is, is a multiple of it.
            if (!taken.with(id, round).isZero()) throw Integers::Refuted{"not shown: a multiple of the divisor is taken away"};
            w.claim(divisor - Poly(1) - rest, "the remainder is less than the divisor");
        });
    }
}

}  // namespace

LimbProof proveModulo256(const LimbAlgorithms& run) {
    return prove([&](LimbProof& proof) { proveNearPower(proof, run.modulo256, false); });
}

LimbProof proveModulo255(const LimbAlgorithms& run) {
    return prove([&](LimbProof& proof) { proveNearPower(proof, run.modulo255, true); });
}

}  // namespace bronze::check

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "check/prove_limbs.h"
#include "support/limbs.h"

namespace {

using namespace bronze::check;
namespace limbs = bronze::runtime::limbs;
using Word = Integers::Limb;

constexpr size_t kMost = 17;

void shown(const char* what, const LimbProof& p) {
    CHECK_MESSAGE(p.proven, what << ": " << p.failure);
    MESSAGE(std::string(what) << ": " << p.ways << " ways");
}

// That `prove` does not hold for the runtime's algorithms with `change` made.
void refuted(const char* what, const std::function<void(LimbAlgorithms&)>& change,
             const std::function<LimbProof(const LimbAlgorithms&)>& prove) {
    LimbAlgorithms run = LimbAlgorithms::runtime();
    change(run);
    const LimbProof p = prove(run);
    CHECK_MESSAGE(!p.proven, what);
    MESSAGE(std::string(what) << ": " << p.failure);
}

}  // namespace

TEST_CASE("limb proof: BigInt arithmetic is arithmetic") {
    const LimbAlgorithms run = LimbAlgorithms::runtime();
    shown("compare", proveCompare(run, kMost));
    shown("trimmed", proveTrimmed(run, kMost));
    shown("add", proveAdd(run, kMost));
    shown("subtract", proveSubtract(run, kMost));
    shown("multiply", proveMultiply(run, kMost));
    shown("multiplyAdd", proveMultiplyAdd(run, kMost));
    shown("subtractProduct", proveSubtractProduct(run, kMost));
    shown("addBack", proveAddBack(run, kMost));
    shown("divideByLimb", proveDivideByLimb(run, kMost));
}

TEST_CASE("limb proof: BigInt division is division") {
    const LimbAlgorithms run = LimbAlgorithms::runtime();
    shown("quotientDigit", proveQuotientDigit(run, kMost));
    shown("longDivide", proveLongDivide(run, kMost));
    shown("barrettGuess", proveBarrettGuess(run));
    shown("takeWhole", proveTakeWhole(run));
    shown("modulo256", proveModulo256(run));
    shown("modulo255", proveModulo255(run));
}

TEST_CASE("limb proof: wrong BigInt arithmetic is refuted") {
    using W = Integers;
    using C = ConstLimbArray;
    using A = LimbArray;
    const LimbAlgorithms right = LimbAlgorithms::runtime();

    refuted("a comparison from the lowest limb", [](auto& r) {
        r.compare = [](W& w, C a, size_t an, C b, size_t bn) {
            if (an != bn) return an < bn ? -1 : 1;
            for (size_t i = 0; i < an; ++i) {
                if (!w.equal(a[i], b[i])) return w.less(a[i], b[i]) ? -1 : 1;
            }
            return 0;
        };
    }, [](auto& r) { return proveCompare(r, 3); });
    refuted("a sum without its last carry", [&](auto& r) {
        r.add = [&](W& w, C a, size_t an, C b, size_t bn, A out) {
            right.add(w, a, an, b, bn, out);
            out[an] = w.of(0);
        };
    }, [](auto& r) { return proveAdd(r, 3); });
    refuted("a sum that forgets the carry past the shorter", [](auto& r) {
        r.add = [](W& w, C a, size_t an, C b, size_t bn, A out) {
            Word carry = w.of(0);
            for (size_t i = 0; i < bn; ++i) out[i] = w.addCarry(a[i], b[i], carry);
            for (size_t i = bn; i < an; ++i) out[i] = a[i];
            out[an] = carry;
        };
    }, [](auto& r) { return proveAdd(r, 3); });
    refuted("a difference the wrong way round", [&](auto& r) {
        r.subtract = [&](W& w, C a, size_t an, C b, size_t bn, A out) {
            if (an == bn) right.subtract(w, b, bn, a, an, out);
            else right.subtract(w, a, an, b, bn, out);
        };
    }, [](auto& r) { return proveSubtract(r, 3); });
    refuted("a product that starts each row at 0", [](auto& r) {
        r.multiply = [](W& w, C a, size_t an, C b, size_t bn, A out) {
            for (size_t i = 0; i < an; ++i) {
                Word carry = w.of(0);
                for (size_t j = 0; j < bn; ++j) out[i + j] = w.mulAdd(a[i], b[j], w.of(0), carry, carry);
                out[i + bn] = carry;
            }
        };
    }, [](auto& r) { return proveMultiply(r, 3); });
    refuted("a remainder that starts from 1", [](auto& r) {
        r.divideByLimb = [](W& w, C a, size_t an, Word d, A q) {
            Word rem = w.of(1);
            for (size_t i = an; i-- > 0;) q[i] = w.divide(rem, a[i], d, rem);
            return rem;
        };
    }, [](auto& r) { return proveDivideByLimb(r, 3); });

    // The digit of a long division: `checks` against the second limb, whether
    // it stops once `rest` is no limb, and whether it is put right at the end.
    const auto digit = [](size_t checks, bool strict, bool putsRight) {
        return [=](W& w, A u, C v, size_t n) {
            Word q = w.of(UINT64_MAX), rest = w.of(0), over = w.of(0);
            if (w.less(u[n], v[n - 1])) q = w.divide(u[n], u[n - 1], v[n - 1], rest);
            else rest = w.addCarry(u[n - 1], v[n - 1], over);
            for (size_t i = 0; i < checks && w.isZero(over); ++i) {
                Word high = w.of(0);
                const Word low = w.mulAdd(q, v[n - 2], w.of(0), w.of(0), high);
                if (w.less(high, rest)) break;
                if (w.equal(high, rest) && (strict ? w.less(low, u[n - 2]) : !w.less(u[n - 2], low))) break;
                q = w.minus(q, w.of(1));
                rest = w.addCarry(rest, v[n - 1], over);
            }
            if (!w.isZero(w.subtractProduct(u, q, v, n)) && putsRight) {
                q = w.minus(q, w.of(1));
                w.addBack(u, v, n);
            }
            return q;
        };
    };
    const auto digits = [](auto& r) { return proveQuotientDigit(r, 3); };
    refuted("a digit guessed from the top limbs alone", [&](auto& r) { r.quotientDigit = digit(0, false, true); }, digits);
    // Lowered once at most it is right as well: the guess is at most two too
    // large, and the last one is put right.
    {
        LimbAlgorithms run = right;
        run.quotientDigit = digit(1, false, true);
        shown("a digit lowered once at most", proveQuotientDigit(run, 3));
    }
    refuted("a digit lowered where the guess is exact", [&](auto& r) { r.quotientDigit = digit(9, true, true); }, digits);
    refuted("a digit that is not put right", [&](auto& r) { r.quotientDigit = digit(9, false, false); }, digits);

    // The divisor's lowest limb is lost, as a write past the end of the buffer
    // before it once did.
    refuted("a division by what a stray write left", [](auto& r) {
        r.longDivide = [](W& w, C a, size_t an, C b, size_t bn, A u, A v, A q) {
            Integers::Places k;
            const bool shifted = w.toTop(b[bn - 1], k);
            for (size_t i = 0; i < bn; ++i) v[i] = b[i];
            for (size_t i = 0; i < an; ++i) u[i] = a[i];
            u[an] = w.of(0);
            if (shifted) {
                limbs::shiftUp(w, b, bn, k, v);
                limbs::shiftUp(w, a, an, k, u);
            }
            v[0] = w.of(0);
            limbs::divide(w, u, an + 1, v, bn, q);
            if (shifted) limbs::shiftDown(w, u, bn, k, u);
        };
    }, [](auto& r) { return proveLongDivide(r, 3); });
    refuted("a division whose remainder is not shifted back", [](auto& r) {
        r.longDivide = [](W& w, C a, size_t an, C b, size_t bn, A u, A v, A q) {
            Integers::Places k;
            const bool shifted = w.toTop(b[bn - 1], k);
            for (size_t i = 0; i < an; ++i) u[i] = a[i];
            u[an] = w.of(0);
            if (shifted) {
                limbs::shiftUp(w, b, bn, k, v);
                limbs::shiftUp(w, a, an, k, u);
            }
            limbs::divide(w, u, an + 1, shifted ? v : b, bn, q);
        };
    }, [](auto& r) { return proveLongDivide(r, 3); });
    refuted("a remainder from which the divisor is taken once at most", [](auto& r) {
        r.takeWhole = [](W& w, A rest, C b, size_t k) {
            if (!w.isZero(rest[k]) || w.compare(rest, k, b, k) >= 0) w.subtract(rest, k + 1, b, k, rest);
        };
    }, [](auto& r) { return proveTakeWhole(r); });
    refuted("a remainder that may be the divisor", [](auto& r) {
        r.takeWhole = [](W& w, A rest, C b, size_t k) {
            while (!w.isZero(rest[k]) || w.compare(rest, k, b, k) > 0) w.subtract(rest, k + 1, b, k, rest);
        };
    }, [](auto& r) { return proveTakeWhole(r); });
    refuted("a guess with an inverse one place off", [&](auto& r) {
        r.barrettGuess = [&](W& w, C a, size_t an, C b, size_t k, C mu, A product, A rest) {
            right.barrettGuess(w, a, an, b, k, mu, product, rest);
            product[k + 1] = product[k];
        };
    }, [](auto& r) { return proveBarrettGuess(r); });
    refuted("2^256 - c that folds once", [](auto& r) {
        r.modulo256 = [](W& w, C a, size_t an, Word c, A rest) {
            const Word over = limbs::fold4(w, a, an, c, rest);
            if (!w.isZero(over)) (void)limbs::addProduct4(w, over, c, rest);
        };
    }, [](auto& r) { return proveModulo256(r); });
    refuted("2^255 - c that folds c, not 2 * c", [](auto& r) {
        r.modulo255 = [](W& w, C a, size_t an, Word c, A rest) {
            Word over = limbs::fold4(w, a, an, c, rest);
            for (;;) {
                const Word top = w.plus(w.plus(over, over), w.takeTop(rest[3]));
                if (w.isZero(top)) break;
                over = limbs::addProduct4(w, top, c, rest);
            }
        };
    }, [](auto& r) { return proveModulo255(r); });
}

// What limbs.h says a machine word's operations promise, against the same
// worked out digit by digit in base 2^16.
TEST_CASE("limb proof: a machine word does what is promised") {
    using M = limbs::Machine;
    using Digits = std::vector<uint32_t>;
    const auto digitsOf = [](uint64_t low, uint64_t high) {
        Digits d;
        for (const uint64_t part : {low, high}) {
            for (int i = 0; i < 4; ++i) d.push_back(static_cast<uint32_t>(part >> (16 * i)) & 0xFFFF);
        }
        return d;
    };
    // x * y + c + d.
    const auto worked = [&](uint64_t x, uint64_t y, uint64_t c, uint64_t d) {
        const Digits a = digitsOf(x, 0), b = digitsOf(y, 0), e = digitsOf(c, 0), f = digitsOf(d, 0);
        std::vector<uint64_t> sum(9, 0);
        for (size_t i = 0; i < 4; ++i) {
            sum[i] += uint64_t{e[i]} + f[i];
            for (size_t j = 0; j < 4; ++j) sum[i + j] += uint64_t{a[i]} * b[j];
        }
        Digits out;
        uint64_t carry = 0;
        for (size_t i = 0; i < 8; ++i) {
            carry += sum[i];
            out.push_back(static_cast<uint32_t>(carry & 0xFFFF));
            carry >>= 16;
        }
        CHECK(carry == 0);
        return out;
    };
    std::vector<uint64_t> words = {0, 1, 2, 3, 0x7FFF, 0xFFFF, 0x10000, 0xFFFFFFFF, 0x100000000, 0x100000001,
                                   UINT64_MAX >> 1, (UINT64_MAX >> 1) + 1, UINT64_MAX - 1, UINT64_MAX};
    uint64_t x = 0x9E3779B97F4A7C15;
    for (int i = 0; i < 14; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        words.push_back(x >> (i % 3 * 20));
    }
    size_t wrong = 0;
    for (const uint64_t a : words) {
        for (const uint64_t b : words) {
            for (const uint64_t c : words) {
                uint64_t high = 0;
                const uint64_t low = M::mulAdd(a, b, c, ~a, high);
                wrong += digitsOf(low, high) != worked(a, b, c, ~a);
                if (a < c) {
                    uint64_t rem = 0;
                    const uint64_t q = M::divide(a, b, c, rem);
                    wrong += rem >= c || worked(q, c, rem, 0) != digitsOf(b, a);
                }
            }
            for (uint64_t bit : {0, 1}) {
                uint64_t carry = bit, borrow = bit;
                const uint64_t sum = M::addCarry(a, b, carry), rest = M::subBorrow(a, b, borrow);
                wrong += digitsOf(sum, carry) != worked(a, 1, b, bit);
                // rest + b + bit = a + B * borrow
                wrong += digitsOf(a, borrow) != worked(rest, 1, b, bit);
            }
            for (const uint32_t k : {1u, 13u, 32u, 63u}) {
                uint64_t high = 0;
                const uint64_t in = b & ((uint64_t{1} << k) - 1), low = M::shiftUp(a, k, in, high);
                wrong += digitsOf(low, high) != worked(a, uint64_t{1} << k, in, 0);
                // 2^k * down is what is left of the two without the lowest k bits.
                const uint64_t down = M::shiftDown(b, a, k), lost = a & ((uint64_t{1} << k) - 1);
                wrong += digitsOf(a, b & ((uint64_t{1} << k) - 1)) != worked(down, uint64_t{1} << k, lost, 0);
            }
        }
        uint64_t left = a;
        const uint64_t top = M::takeTop(left);
        wrong += digitsOf(a, 0) != worked(top, uint64_t{1} << 63, left, 0) || left >> 63;
        if (a == 0) continue;
        uint32_t k = 0;
        const bool shifts = M::toTop(a, k);
        wrong += shifts == (a >> 63 != 0) || (shifts && (a << k >> 63 == 0 || a << k >> k != a));
    }
    CHECK(wrong == 0);
}

TEST_CASE("limb proof: BigInt signs, bits and shifts are the standard's") {
    const LimbAlgorithms run = LimbAlgorithms::runtime();
    shown("addSigned", proveAddSigned(run, 5));
    shown("bitwise", proveBitwise(run, 4));
    shown("shiftLeft", proveShiftLeft(run, 5));
    shown("shiftRight", proveShiftRight(run, 5));
}

TEST_CASE("limb proof: wrong BigInt signs, bits and shifts are refuted") {
    using W = Integers;
    using C = ConstLimbArray;
    using A = LimbArray;
    using limbs::BitOp;
    using Places = Integers::Places;
    const LimbAlgorithms right = LimbAlgorithms::runtime();
    const auto sum = [](auto& r) { return proveAddSigned(r, 2); };
    const auto bits = [](auto& r) { return proveBitwise(r, 2); };
    const auto up = [](auto& r) { return proveShiftLeft(r, 2); };
    const auto down = [](auto& r) { return proveShiftRight(r, 3); };

    refuted("a sum with the first operand's sign", [&](auto& r) {
        r.addSigned = [&](W& w, C a, size_t an, bool aneg, C b, size_t bn, bool bneg, A out, bool& neg) {
            const size_t n = right.addSigned(w, a, an, aneg, b, bn, bneg, out, neg);
            neg = aneg;
            return n;
        };
    }, sum);
    refuted("a sum that takes the second from the first always", [&](auto& r) {
        r.addSigned = [&](W& w, C a, size_t an, bool aneg, C b, size_t bn, bool bneg, A out, bool& neg) {
            if (aneg == bneg || an != bn) return right.addSigned(w, a, an, aneg, b, bn, bneg, out, neg);
            neg = aneg;
            limbs::subtract(w, a, an, b, bn, out);
            return an;
        };
    }, sum);

    // `past`: a limb that is all sign; `one`: what the complement adds at first.
    const auto bitwise = [](bool past, uint64_t one, bool turnsBack) {
        return [=](W& w, BitOp op, C a, size_t an, bool aneg, C b, size_t bn, bool bneg, A out, bool& neg) {
            neg = op == BitOp::And ? aneg && bneg : op == BitOp::Or ? aneg || bneg : aneg != bneg;
            const size_t n = std::max(an, bn) + (past && (aneg || bneg) ? 1 : 0);
            auto carryA = w.of(one), carryB = w.of(one), carry = w.of(1);
            for (size_t i = 0; i < n; ++i) {
                const auto x = limbs::twosComplementLimb(w, a, an, aneg, i, carryA);
                const auto y = limbs::twosComplementLimb(w, b, bn, bneg, i, carryB);
                const auto r = w.bits(op, x, y);
                out[i] = neg && turnsBack ? w.addCarry(w.invert(r), w.of(0), carry) : r;
            }
            return n;
        };
    };
    refuted("bits without a limb for the sign", [&](auto& r) { r.bitwise = bitwise(false, 1, true); }, bits);
    refuted("bits of the one's complement", [&](auto& r) { r.bitwise = bitwise(true, 0, true); }, bits);
    refuted("bits left as a two's complement", [&](auto& r) { r.bitwise = bitwise(true, 1, false); }, bits);
    refuted("a negative & with the sign of |", [&](auto& r) {
        r.bitwise = [&](W& w, BitOp op, C a, size_t an, bool aneg, C b, size_t bn, bool bneg, A out, bool& neg) {
            const size_t n = right.bitwise(w, op, a, an, aneg, b, bn, bneg, out, neg);
            if (op == BitOp::And) neg = aneg || bneg;
            return n;
        };
    }, bits);

    refuted("a shift up that drops its top limb", [&](auto& r) {
        r.shiftLeft = [&](W& w, C a, size_t an, size_t whole, const Places* k, A out) {
            const size_t n = right.shiftLeft(w, a, an, whole, k, out);
            return k ? n - 1 : n;
        };
    }, up);
    refuted("a shift down that goes to 0", [&](auto& r) {
        r.shiftRight = [&](W& w, C a, size_t an, bool, size_t whole, const Places* k, A out) {
            return right.shiftRight(w, a, an, false, whole, k, out);
        };
    }, down);
    refuted("a shift down that sees only whole limbs lost", [&](auto& r) {
        r.shiftRight = [](W& w, C a, size_t an, bool aneg, size_t whole, const Places* k, A out) {
            const size_t n = an - whole;
            bool lost = false;
            for (size_t i = 0; aneg && i < whole && !lost; ++i) lost = !w.isZero(a[i]);
            if (k) limbs::shiftDown(w, a + whole, n, *k, out);
            else for (size_t i = 0; i < n; ++i) out[i] = a[whole + i];
            if (!lost) return n;
            auto carry = w.of(1);
            for (size_t i = 0; i < n; ++i) out[i] = w.addCarry(out[i], w.of(0), carry);
            out[n] = carry;
            return n + 1;
        };
    }, down);
    refuted("a shift down that always goes away from 0", [&](auto& r) {
        r.shiftRight = [&](W& w, C a, size_t an, bool aneg, size_t whole, const Places* k, A out) {
            const size_t n = right.shiftRight(w, a, an, false, whole, k, out);
            if (!aneg) return n;
            auto carry = w.of(1);
            for (size_t i = 0; i < n; ++i) out[i] = w.addCarry(out[i], w.of(0), carry);
            out[n] = carry;
            return n + 1;
        };
    }, down);
}

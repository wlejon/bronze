#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>

#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

// The arithmetic of BigInts on magnitudes: little-endian arrays of 64-bit
// limbs. Each algorithm is a template over the world that supplies the limbs.
// `Machine` is the runtime's, whose limbs are machine words; the proof
// (check/prove_limbs.h) runs the same source over integers it knows only by
// what each operation promises, and shows that the answer is the standard's:
// the sum, the difference, the product, the quotient or the remainder.
//
// A world's operations, where B is 2^64 and `carry` and `borrow` hold 0 or 1:
//   addCarry(a, b, carry)      a + b + carry        = result + B * carry
//   subBorrow(a, b, borrow)    a - b - borrow       = result - B * borrow
//   mulAdd(a, b, c, d, high)   a * b + c + d        = result + B * high
//   divide(high, low, d, rem)  high * B + low       = result * d + rem, rem < d;
//                              asked only where high < d
//   shiftUp(a, k, low, high)   a * 2^k + low        = result + B * high,
//                              0 < k < 64 and low < 2^k
//   shiftDown(high, low, k)    high * B + low       = 2^k * (result + B * more) + lost
//   plus(a, b), minus(a, b)    a + b, a - b; asked only where that is a limb
//   takeTop(a)                 a = 2^63 * result + what is left in `a`
//   toTop(a, k)                whether a's top bit is clear, and then the k for
//                              which it is the top bit of a * 2^k; a is not 0
//   less, equal, isZero
namespace bronze::runtime::limbs {

enum class BitOp : uint8_t { And, Or, Xor };

struct Machine {
    using Limb = uint64_t;
    using Places = uint32_t;

    static constexpr Limb of(uint64_t v) noexcept { return v; }

    static Limb addCarry(Limb a, Limb b, Limb& carry) noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
        unsigned long long out;
        carry = _addcarry_u64(static_cast<unsigned char>(carry), a, b, &out);
        return out;
#else
        const Limb s = a + b;
        const Limb out = s + carry;
        carry = static_cast<Limb>(s < a) | static_cast<Limb>(out < s);
        return out;
#endif
    }

    static Limb subBorrow(Limb a, Limb b, Limb& borrow) noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
        unsigned long long out;
        borrow = _subborrow_u64(static_cast<unsigned char>(borrow), a, b, &out);
        return out;
#else
        const Limb d = a - b;
        const Limb out = d - borrow;
        borrow = static_cast<Limb>(a < b) | static_cast<Limb>(d < borrow);
        return out;
#endif
    }

    static Limb mulAdd(Limb a, Limb b, Limb c, Limb d, Limb& high) noexcept {
#if defined(__SIZEOF_INT128__)
        const unsigned __int128 p = static_cast<unsigned __int128>(a) * b + c + d;
        high = static_cast<Limb>(p >> 64);
        return static_cast<Limb>(p);
#else
        Limb top, low = mulWide(a, b, top);
        low += c;
        top += low < c;
        low += d;
        top += low < d;
        high = top;
        return low;
#endif
    }

    static Limb divide(Limb high, Limb low, Limb d, Limb& rem) noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
        unsigned long long r;
        const Limb q = _udiv128(high, low, d, &r);
        rem = r;
        return q;
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        Limb q, r;
        __asm__("divq %4" : "=a"(q), "=d"(r) : "a"(low), "d"(high), "rm"(d) : "cc");
        rem = r;
        return q;
#elif defined(__SIZEOF_INT128__)
        const unsigned __int128 n = (static_cast<unsigned __int128>(high) << 64) | low;
        rem = static_cast<Limb>(n % d);
        return static_cast<Limb>(n / d);
#else
        Limb q = 0;
        for (int bit = 63; bit >= 0; --bit) {
            const Limb out = high >> 63;
            high = (high << 1) | ((low >> bit) & 1);
            q <<= 1;
            if (out || high >= d) {
                high -= d;
                q |= 1;
            }
        }
        rem = high;
        return q;
#endif
    }

    static Limb shiftUp(Limb a, uint32_t k, Limb low, Limb& high) noexcept {
        high = a >> (64 - k);
        return (a << k) | low;
    }
    static Limb shiftDown(Limb high, Limb low, uint32_t k) noexcept { return (low >> k) | (high << (64 - k)); }

    static Limb takeTop(Limb& a) noexcept {
        const Limb top = a >> 63;
        a &= UINT64_MAX >> 1;
        return top;
    }
    static bool toTop(Limb a, Places& k) noexcept {
        k = static_cast<Places>(std::countl_zero(a));
        return k != 0;
    }
    // Of the algorithms below, those that others are built on.
    static Limb subtractProduct(Limb* u, Limb q, const Limb* v, size_t n) noexcept;
    static void addBack(Limb* u, const Limb* v, size_t n) noexcept;
    static Limb quotientDigit(Limb* u, const Limb* v, size_t n) noexcept;
    static int compare(const Limb* a, size_t an, const Limb* b, size_t bn) noexcept;
    static void subtract(const Limb* a, size_t an, const Limb* b, size_t bn, Limb* out) noexcept;

    static Limb plus(Limb a, Limb b) noexcept { return a + b; }
    static Limb minus(Limb a, Limb b) noexcept { return a - b; }
    static Limb invert(Limb a) noexcept { return ~a; }
    static Limb bits(BitOp op, Limb a, Limb b) noexcept {
        return op == BitOp::And ? a & b : op == BitOp::Or ? a | b : a ^ b;
    }
    static bool less(Limb a, Limb b) noexcept { return a < b; }
    static bool equal(Limb a, Limb b) noexcept { return a == b; }
    static bool isZero(Limb a) noexcept { return a == 0; }

#if !defined(__SIZEOF_INT128__)
    static Limb mulWide(Limb a, Limb b, Limb& high) noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
        unsigned long long top;
        const Limb low = _umul128(a, b, &top);
        high = top;
        return low;
#else
        const Limb aLow = a & 0xFFFFFFFFu, aHigh = a >> 32, bLow = b & 0xFFFFFFFFu, bHigh = b >> 32;
        const Limb p00 = aLow * bLow, p01 = aLow * bHigh, p10 = aHigh * bLow;
        const Limb middle = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
        high = aHigh * bHigh + (p01 >> 32) + (p10 >> 32) + (middle >> 32);
        return (p00 & 0xFFFFFFFFu) | (middle << 32);
#endif
    }
#endif
};

// How many limbs are left without the zeros at the top.
template <class W>
size_t trimmed(W& w, const typename W::Limb* a, size_t n) {
    while (n > 0 && w.isZero(a[n - 1])) --n;
    return n;
}

// Of two magnitudes without zeros at the top: less than 0, 0, or more.
template <class W>
int compare(W& w, const typename W::Limb* a, size_t an, const typename W::Limb* b, size_t bn) {
    if (an != bn) return an < bn ? -1 : 1;
    for (size_t i = an; i-- > 0;) {
        if (!w.equal(a[i], b[i])) return w.less(a[i], b[i]) ? -1 : 1;
    }
    return 0;
}

// out[0..an] = a + b, where an >= bn. `out` may be either.
template <class W>
void add(W& w, const typename W::Limb* a, size_t an, const typename W::Limb* b, size_t bn, typename W::Limb* out) {
    auto carry = w.of(0);
    for (size_t i = 0; i < bn; ++i) out[i] = w.addCarry(a[i], b[i], carry);
    for (size_t i = bn; i < an; ++i) out[i] = w.addCarry(a[i], w.of(0), carry);
    out[an] = carry;
}

// out[0..an) = a - b, where a >= b and an >= bn. `out` may be either.
template <class W>
void subtract(W& w, const typename W::Limb* a, size_t an, const typename W::Limb* b, size_t bn,
              typename W::Limb* out) {
    auto borrow = w.of(0);
    for (size_t i = 0; i < bn; ++i) out[i] = w.subBorrow(a[i], b[i], borrow);
    for (size_t i = bn; i < an; ++i) out[i] = w.subBorrow(a[i], w.of(0), borrow);
}

// a = a * m + s, and the limb that goes past its top.
template <class W>
typename W::Limb multiplyAdd(W& w, typename W::Limb* a, size_t n, const typename W::Limb& m, const typename W::Limb& s) {
    typename W::Limb carry = s;
    for (size_t i = 0; i < n; ++i) a[i] = w.mulAdd(a[i], m, carry, w.of(0), carry);
    return carry;
}

// out[0..an + bn) = a * b, where neither is empty. `out` is neither.
template <class W>
void multiply(W& w, const typename W::Limb* a, size_t an, const typename W::Limb* b, size_t bn,
              typename W::Limb* out) {
    for (size_t i = 0; i < an; ++i) {
        auto carry = w.of(0);
        for (size_t j = 0; j < bn; ++j) {
            out[i + j] = w.mulAdd(a[i], b[j], i == 0 ? w.of(0) : out[i + j], carry, carry);
        }
        out[i + bn] = carry;
    }
}

// out[0..n] = a * 2^k, 0 < k < 64.
template <class W>
void shiftUp(W& w, const typename W::Limb* a, size_t n, typename W::Places k, typename W::Limb* out) {
    auto low = w.of(0);
    for (size_t i = 0; i < n; ++i) out[i] = w.shiftUp(a[i], k, low, low);
    out[n] = low;
}

// out[0..n) = floor(a / 2^k), 0 < k < 64. `out` may be `a`.
template <class W>
void shiftDown(W& w, const typename W::Limb* a, size_t n, typename W::Places k, typename W::Limb* out) {
    for (size_t i = 0; i < n; ++i) out[i] = w.shiftDown(i + 1 < n ? a[i + 1] : w.of(0), a[i], k);
}

// u[0..n] -= q * v[0..n), and what that borrows from the limb above.
template <class W>
typename W::Limb subtractProduct(W& w, typename W::Limb* u, typename W::Limb q, const typename W::Limb* v, size_t n) {
    using Limb = typename W::Limb;
    Limb owed = w.of(0);
    for (size_t i = 0; i < n; ++i) {
        Limb high = w.of(0), borrow = w.of(0);
        u[i] = w.subBorrow(u[i], w.mulAdd(q, v[i], owed, w.of(0), high), borrow);
        owed = w.plus(high, borrow);
    }
    Limb borrow = w.of(0);
    u[n] = w.subBorrow(u[n], owed, borrow);
    return borrow;
}

// u[0..n] += v[0..n), without what carries out of u[n].
template <class W>
void addBack(W& w, typename W::Limb* u, const typename W::Limb* v, size_t n) {
    auto carry = w.of(0);
    for (size_t i = 0; i < n; ++i) u[i] = w.addCarry(u[i], v[i], carry);
    u[n] = w.addCarry(u[n], w.of(0), carry);
}

// One digit of a long division (Knuth 4.3.1, D3 to D6): the q for which
// u[0..n] - q * v is at least 0 and less than v, and `u` that difference. Asked
// where u < B * v, n >= 2, and the top bit of v's top limb is set, by which the
// digit guessed from three limbs of `u` and two of `v` is at most one too large.
template <class W>
typename W::Limb quotientDigit(W& w, typename W::Limb* u, const typename W::Limb* v, size_t n) {
    using Limb = typename W::Limb;
    const Limb v1 = v[n - 1], v0 = v[n - 2], u0 = u[n - 2];
    Limb q = w.of(UINT64_MAX), rest = w.of(0), over = w.of(0);
    // The guess is floor((u[n], u[n-1]) / v1), or B - 1 where that is no limb.
    if (w.less(u[n], v1)) {
        q = w.divide(u[n], u[n - 1], v1, rest);
    } else {
        rest = w.addCarry(u[n - 1], v1, over);
    }
    // Lowered while the next limb of each shows it too large, which it cannot
    // once `rest` is no limb.
    while (w.isZero(over)) {
        Limb high = w.of(0);
        const Limb low = w.mulAdd(q, v0, w.of(0), w.of(0), high);
        if (w.less(high, rest)) break;
        if (w.equal(high, rest) && !w.less(u0, low)) break;
        q = w.minus(q, w.of(1));
        rest = w.addCarry(rest, v1, over);
    }
    if (!w.isZero(w.subtractProduct(u, q, v, n))) {
        q = w.minus(q, w.of(1));
        w.addBack(u, v, n);
    }
    return q;
}

// Long division of u[0..un) by v[0..n), whose top bit is set, where n >= 2 and
// un > n and the top n limbs of `u` are less than v: the quotient's un - n
// limbs go to `q` where it is not null, and the remainder is left in u[0..n).
template <class W>
void divide(W& w, typename W::Limb* u, size_t un, const typename W::Limb* v, size_t n, typename W::Limb* q) {
    for (size_t j = un - n; j-- > 0;) {
        const auto digit = w.quotientDigit(u + j, v, n);
        if (q) q[j] = digit;
    }
}

inline Machine::Limb Machine::quotientDigit(Limb* u, const Limb* v, size_t n) noexcept {
    Machine w;
    return limbs::quotientDigit(w, u, v, n);
}

inline Machine::Limb Machine::subtractProduct(Limb* u, Limb q, const Limb* v, size_t n) noexcept {
    Machine w;
    return limbs::subtractProduct(w, u, q, v, n);
}

inline void Machine::addBack(Limb* u, const Limb* v, size_t n) noexcept {
    Machine w;
    limbs::addBack(w, u, v, n);
}

inline int Machine::compare(const Limb* a, size_t an, const Limb* b, size_t bn) noexcept {
    Machine w;
    return limbs::compare(w, a, an, b, bn);
}

inline void Machine::subtract(const Limb* a, size_t an, const Limb* b, size_t bn, Limb* out) noexcept {
    Machine w;
    limbs::subtract(w, a, an, b, bn, out);
}

// a = q * b + r with r < b, for an >= bn >= 2 and no zero at the top of b.
// `u` has room for an + 1 limbs and `v` for bn + 1; r is left in u[0..bn), and
// q's an + 1 - bn limbs go to `q` where it is not null.
template <class W>
void longDivide(W& w, const typename W::Limb* a, size_t an, const typename W::Limb* b, size_t bn,
                typename W::Limb* u, typename W::Limb* v, typename W::Limb* q) {
    typename W::Places k;
    const bool shifted = w.toTop(b[bn - 1], k);
    if (shifted) {
        shiftUp(w, b, bn, k, v);
        shiftUp(w, a, an, k, u);
    } else {
        for (size_t i = 0; i < an; ++i) u[i] = a[i];
        u[an] = w.of(0);
    }
    divide(w, u, an + 1, shifted ? v : b, bn, q);
    if (shifted) shiftDown(w, u, bn, k, u);
}

// The quotient of a[0..an) by b[0..k), k <= an <= 2 * k <= 8, or one or two less
// (Barrett): r[0..k] = a - q * b, which is less than 3 * b. `mu` is
// floor(B^(2k) / b) in k + 1 limbs, by which b is not B^(k-1), and b has no zero
// at the top. `product` has room for an + 2 limbs, and q is what is left from
// its limb k + 1 on.
template <class W>
void barrettGuess(W& w, const typename W::Limb* a, size_t an, const typename W::Limb* b, size_t k,
                  const typename W::Limb* mu, typename W::Limb* product, typename W::Limb* r) {
    using Limb = typename W::Limb;
    // q = floor(floor(a / B^(k-1)) * mu / B^(k+1)).
    const size_t qn = an + 1 - k;
    multiply(w, a + (k - 1), qn, mu, k + 1, product);
    const Limb* q = product + (k + 1);
    // q * b and then a - q * b, without what is over B^(k+1).
    Limb low[5] = {w.of(0), w.of(0), w.of(0), w.of(0), w.of(0)};
    for (size_t i = 0; i < qn; ++i) {
        Limb carry = w.of(0);
        for (size_t j = 0; j < k && i + j <= k; ++j) {
            low[i + j] = w.mulAdd(q[i], b[j], i == 0 ? w.of(0) : low[i + j], carry, carry);
        }
        if (i == 0) low[k] = carry;
    }
    Limb borrow = w.of(0);
    for (size_t i = 0; i <= k; ++i) r[i] = w.subBorrow(i < an ? a[i] : w.of(0), low[i], borrow);
}

// r[0..k] less b[0..k) as often as that leaves a number.
template <class W>
void takeWhole(W& w, typename W::Limb* r, const typename W::Limb* b, size_t k) {
    while (!w.isZero(r[k]) || w.compare(r, k, b, k) >= 0) w.subtract(r, k + 1, b, k, r);
}

// r[0..4) + top * c, and what is over B^4.
template <class W>
typename W::Limb addProduct4(W& w, typename W::Limb top, typename W::Limb c, typename W::Limb* r) {
    auto carry = w.of(0);
    r[0] = w.mulAdd(top, c, r[0], carry, carry);
    auto more = w.of(0);
    r[1] = w.addCarry(r[1], carry, more);
    r[2] = w.addCarry(r[2], w.of(0), more);
    r[3] = w.addCarry(r[3], w.of(0), more);
    return more;
}

// r[0..4) = a[0..4) + a[4..an) * c, and what is over B^4; 4 <= an <= 8.
template <class W>
typename W::Limb fold4(W& w, const typename W::Limb* a, size_t an, typename W::Limb c, typename W::Limb* r) {
    auto carry = w.of(0);
    for (size_t i = 0; i < 4; ++i) r[i] = w.mulAdd(i + 4 < an ? a[i + 4] : w.of(0), c, a[i], carry, carry);
    return carry;
}

// Whether r[0..4), whose top limb is at most `top`, is at least the number of
// limbs b0, B - 1, B - 1, top.
template <class W>
bool atLeast4(W& w, const typename W::Limb* r, typename W::Limb b0, typename W::Limb top) {
    return w.equal(r[3], top) && w.equal(r[2], w.of(UINT64_MAX)) && w.equal(r[1], w.of(UINT64_MAX)) && !w.less(r[0], b0);
}

// Takes it away.
template <class W>
void take4(W& w, typename W::Limb* r, typename W::Limb b0, typename W::Limb top) {
    r[0] = w.minus(r[0], b0);
    r[1] = w.minus(r[1], w.of(UINT64_MAX));
    r[2] = w.minus(r[2], w.of(UINT64_MAX));
    r[3] = w.minus(r[3], top);
}

// The remainder of a[0..an), 4 <= an <= 8, by B^4 - c, 0 < c < B: every B^4 is
// worth c.
template <class W>
void modulo256(W& w, const typename W::Limb* a, size_t an, typename W::Limb c, typename W::Limb* r) {
    auto over = fold4(w, a, an, c, r);
    while (!w.isZero(over)) over = addProduct4(w, over, c, r);
    const auto b0 = w.plus(w.minus(w.of(UINT64_MAX), c), w.of(1));
    if (atLeast4(w, r, b0, w.of(UINT64_MAX))) take4(w, r, b0, w.of(UINT64_MAX));
}

// The same by B^4 / 2 - c, 0 < c < 2^62: every B^4 is worth 2 * c, and the top
// bit of the four limbs c.
template <class W>
void modulo255(W& w, const typename W::Limb* a, size_t an, typename W::Limb c, typename W::Limb* r) {
    auto over = fold4(w, a, an, w.plus(c, c), r);
    for (;;) {
        const auto top = w.plus(w.plus(over, over), w.takeTop(r[3]));
        if (w.isZero(top)) break;
        over = addProduct4(w, top, c, r);
    }
    const auto b0 = w.plus(w.minus(w.of(UINT64_MAX), c), w.of(1));
    if (atLeast4(w, r, b0, w.of(UINT64_MAX >> 1))) take4(w, r, b0, w.of(UINT64_MAX >> 1));
}

// The remainder of a[0..an) by one limb d > 0; the quotient's an limbs go to
// `q`, which may be `a`, where it is not null.
template <class W>
typename W::Limb divideByLimb(W& w, const typename W::Limb* a, size_t an, typename W::Limb d, typename W::Limb* q) {
    auto rem = w.of(0);
    for (size_t i = an; i-- > 0;) {
        const auto digit = w.divide(rem, a[i], d, rem);
        if (q) q[i] = digit;
    }
    return rem;
}

}  // namespace bronze::runtime::limbs

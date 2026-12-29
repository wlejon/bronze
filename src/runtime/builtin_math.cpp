// The `Math` namespace: one object, built once, reachable because lowering
// resolves the free identifier `Math` to bronze_global_get rather than
// diagnosing it.
//
// Every function here is an ordinary bronze function object over a native code
// pointer, so `Math.min` can be read as a value, passed around and called
// through the dynamic convention like any other. Where inference proves the
// arguments are numbers, lowering does NOT come through here at all — it emits
// the arithmetic inline — so the two paths have to agree on every edge case,
// and the oracle case runs both.

#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include <brass/runtime/fast_trig.hpp>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/iterator.h"
#include "runtime/rt_roots.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_replaceable_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_state.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

#include "runtime/wall_clock.h"

namespace bronze::runtime {

namespace {

double argAt(uint32_t argc, const uint64_t* argv, uint32_t i) {
    if (i >= argc) return std::numeric_limits<double>::quiet_NaN();
    // The Number every call of a Math function passes, without the call.
    const Value v(argv[i]);
    if (v.isNumber()) return v.asNumber();
    return rtToNumber(v);
}

// JS Math.min/Math.max are not std::min/std::max: NaN anywhere wins, and
// -0 is less than +0 (`Math.max(-0, 0)` is `0`, `Math.min(0, -0)` is `-0`),
// which a plain `<` cannot see. Both are also variadic with an identity of
// +/-Infinity for the empty call.
bool lessForMinMax(double a, double b) {
    if (a < b) return true;
    if (a > b) return false;
    // Equal, or both zero: distinguish -0 from +0 by the sign bit.
    return std::signbit(a) && !std::signbit(b);
}

uint64_t mathMin(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    double best = std::numeric_limits<double>::infinity();
    bool nan = false;
    for (uint32_t i = 0; i < argc; ++i) {
        // Every argument is converted (21.3.2.24/25 step 2) before the
        // fold, so a NaN does not end the loop: a later valueOf still runs.
        double v = rtToNumber(Value(argv[i]));
        if (std::isnan(v)) nan = true;
        else if (lessForMinMax(v, best)) best = v;
    }
    return Value::fromDouble(nan ? std::numeric_limits<double>::quiet_NaN() : best).rawBits();
}

uint64_t mathMax(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    double best = -std::numeric_limits<double>::infinity();
    bool nan = false;
    for (uint32_t i = 0; i < argc; ++i) {
        // Every argument is converted (21.3.2.24/25 step 2) before the
        // fold, so a NaN does not end the loop: a later valueOf still runs.
        double v = rtToNumber(Value(argv[i]));
        if (std::isnan(v)) nan = true;
        else if (lessForMinMax(best, v)) best = v;
    }
    return Value::fromDouble(nan ? std::numeric_limits<double>::quiet_NaN() : best).rawBits();
}

uint64_t mathHypot(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    // V8's Math.hypot (brass::math::hypot_f64): scaled by the largest
    // magnitude, so no square overflows, and the same bits on every platform,
    // where std::hypot is each libm's own. Every argument is converted, left
    // to right, before any is looked at: ToNumber runs user valueOf code.
    if (argc == 0) return Value::fromDouble(0.0).rawBits();
    double small[8];
    std::vector<double> big;
    double* vals = small;
    if (argc > 8) {
        big.resize(argc);
        vals = big.data();
    }
    for (uint32_t i = 0; i < argc; ++i) vals[i] = argAt(argc, argv, i);
    return Value::fromDouble(brass::math::hypot_f64(vals, argc)).rawBits();
}

// JS rounds half UP (towards +Infinity), so Math.round(-2.5) is -2, while
// std::round rounds half away from zero and answers -3. The whole reason this
// is not one intrinsic in generated code either.
double jsRound(double x) {
    if (std::isnan(x) || std::isinf(x) || x == 0.0) return x;
    double f = std::floor(x);
    if (x - f >= 0.5) f += 1.0;
    // -0.4 rounds to -0, not 0: the sign has to survive.
    if (f == 0.0 && std::signbit(x)) return -0.0;
    return f;
}

double jsSign(double x) {
    if (std::isnan(x) || x == 0.0) return x;  // preserves -0 and NaN
    return x < 0 ? -1.0 : 1.0;
}

// The unary members, each `double -> double`, so one native trampoline per
// entry is all it takes.
using UnaryFn = double (*)(double);

template <UnaryFn F>
uint64_t mathUnary(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(F(argAt(argc, argv, 0))).rawBits();
}

double unaryFloor(double x) { return std::floor(x); }
double unaryCeil(double x) { return std::ceil(x); }
double unaryTrunc(double x) { return std::trunc(x); }
// V8's fdlibm (brass/runtime/fast_trig.hpp), not the platform's libm: each
// libm differs from the next in the last bit, and a script that steps a
// simulation on these (a lockstep game) must step it alike on every machine.
double unaryCbrt(double x) { return brass::math::cbrt_f64(x); }
double unaryExpm1(double x) { return brass::math::expm1_f64(x); }
double unaryLog1p(double x) { return brass::math::log1p_f64(x); }
double unaryLog2(double x) { return brass::math::log2_f64(x); }
double unaryLog10(double x) { return brass::math::log10_f64(x); }
double unarySinh(double x) { return brass::math::sinh_f64(x); }
double unaryCosh(double x) { return brass::math::cosh_f64(x); }
double unaryTanh(double x) { return brass::math::tanh_f64(x); }
double unaryAsinh(double x) { return brass::math::asinh_f64(x); }
double unaryAcosh(double x) { return brass::math::acosh_f64(x); }
double unaryAtanh(double x) { return brass::math::atanh_f64(x); }
double unaryFround(double x) { return static_cast<double>(static_cast<float>(x)); }

// 21.3.2.26 Math.f16round: the nearest IEEE binary16, widened back. The round
// trip lives in typed_array.cpp beside the Float16Array element it shares its
// rounding with — one implementation, so `Math.f16round(x)` and
// `new Float16Array([x])[0]` cannot disagree, which is the whole point of the
// member. Round-to-nearest-EVEN, computed from the double and not through a
// float (a double rounding gets a binary16 tie wrong).
double unaryF16round(double x) {
    if (std::isnan(x)) return x;  // step 2 keeps NaN a NaN rather than canonicalizing here
    return float16BitsToDouble(doubleToFloat16Bits(x));
}

uint64_t mathClz32(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc == 0) return Value::fromDouble(32.0).rawBits();
    uint32_t n = static_cast<uint32_t>(bronze_to_int32(argv[0]));
    if (n == 0) return Value::fromDouble(32.0).rawBits();
    return Value::fromDouble(static_cast<double>(std::countl_zero(n))).rawBits();
}

uint64_t mathImul(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    uint32_t a = argc > 0 ? static_cast<uint32_t>(bronze_to_int32(argv[0])) : 0;
    uint32_t b = argc > 1 ? static_cast<uint32_t>(bronze_to_int32(argv[1])) : 0;
    return Value::fromDouble(static_cast<int32_t>(a * b)).rawBits();
}

uint64_t mathPow(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    // `Math.pow(a, b)` and `a ** b` are the SAME operation in ECMA-262
    // (Number::exponentiate), so they are the same function here. Two
    // spellings of the NaN rules are two places for them to drift.
    // Base, then exponent: ToNumber of each is user-visible (hypot above).
    const double base = argAt(argc, argv, 0);
    const double exponent = argAt(argc, argv, 1);
    return Value::fromDouble(rtExponentiate(base, exponent)).rawBits();
}

// ---- Math.random (21.3.2.27) ------------------------------------------------
//
// The generator is xoshiro256++ (Blackman & Vigna), seeded once from the OS. A
// COMPILED PROGRAM is allowed to be nondeterministic where bronze's own output
// is not. A fixed seed would have been the silent wrong answer rather than the
// safe choice: a program that asks for randomness and is handed a replayable
// sequence has been lied to.
//
// Not `rand()`, for four reasons that compound: MSVC's `RAND_MAX` is 32767, so
// it yields fifteen bits per call and a double built from it lands on a coarse
// lattice; it is a Lehmer LCG whose low-order bits have a short period; its
// state is a single global shared with any C library code in the process, so a
// third party calling `srand` changes a JS program's sequence; and `srand`
// takes 32 bits, which is fewer distinct streams than a long-running program
// can exhaust. xoshiro256++ is four 64-bit words, one non-linear output mix, a
// period of 2^256-1, and it passes BigCrush.
struct Xoshiro256pp {
    uint64_t s[4];

    Xoshiro256pp() {
        // SplitMix64, the seeding companion the xoshiro authors specify: it
        // turns any 64-bit value into a full-entropy stream, so a source that
        // hands back correlated or mostly-zero words cannot leave the state
        // near all-zeros — the one state xoshiro escapes only slowly.
        //
        // `std::random_device` is the OS entropy source (RtlGenRandom on
        // Windows, getrandom on Linux). The clock and a stack address are
        // mixed in as well so that a platform whose `random_device` is a
        // deterministic fallback still differs from run to run rather than
        // silently repeating one sequence forever.
        //
        // BRONZE_RANDOM_SEED makes the sequence that seed's, for a run to be
        // compared with another one (`bronze check --against-tiers --seeds`).
        if (const char* given = std::getenv("BRONZE_RANDOM_SEED"); given && *given) {
            fill(std::strtoull(given, nullptr, 10));
            return;
        }
        std::random_device rd;
        uint64_t seed = 0x9E3779B97F4A7C15ULL;
        for (int i = 0; i < 8; ++i) {
            seed = seed * 0x100000001B3ULL + rd();
        }
        seed ^= static_cast<uint64_t>(
            std::chrono::high_resolution_clock::now().time_since_epoch().count());
        seed ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&seed));
        fill(seed);
    }

    void fill(uint64_t seed) {
        for (uint64_t& word : s) {
            seed += 0x9E3779B97F4A7C15ULL;
            uint64_t z = seed;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            word = z ^ (z >> 31);
        }
    }

    static uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

    uint64_t next() {
        const uint64_t result = rotl(s[0] + s[3], 23) + s[0];
        const uint64_t t = s[1] << 17;
        s[2] ^= s[0];
        s[3] ^= s[1];
        s[1] ^= s[2];
        s[0] ^= s[3];
        s[2] ^= t;
        s[3] = rotl(s[3], 45);
        return result;
    }
};

// Constructed on first use, so a program that never calls `Math.random` never
// touches the OS entropy source.
Xoshiro256pp& prng() {
    static thread_local Xoshiro256pp g;
    return g;
}

}  // namespace

void rtSeedRandom(uint64_t seed) { prng().fill(seed); }
uint64_t rtRandomBits() { return prng().next(); }

namespace {

double randomUnit() {
    // 53 bits — a double's whole mantissa — over 2^53, which is every
    // representable double in [0, 1) with equal spacing and no rounding step
    // that could produce exactly 1.0. The bits taken are the HIGH ones: this
    // generator's output is uniform in every bit, but taking the top is what
    // keeps the conversion correct if the generator is ever replaced by one
    // whose low bits are weaker.
    return static_cast<double>(prng().next() >> 11) / 9007199254740992.0;
}

uint64_t mathRandom(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return Value::fromDouble(randomUnit()).rawBits();
}

uint64_t mathSumPrecise(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> items{args[0]};
    if (items.get().isNull() || items.get().isUndefined()) {
        return rtThrowTypeError("Math.sumPrecise requires an iterable object").rawBits();
    }
    Rooted<Value> rec{rtOpenIterator(items.get())};

    bool anyNaN = false;
    bool allMinusZero = true;
    int64_t countPosInf = 0;
    int64_t countNegInf = 0;
    // Shewchuk's non-overlapping parts of the sum, smallest first; `big` counts
    // whole 2^1024s apart from them, where one would leave the range on the way.
    std::vector<double> partials;
    double big = 0;

    while (bronze_iter_step(rec.get().rawBits())) {
        Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
        if (!item.get().isNumber()) {
            bronze_iter_close(rec.get().rawBits(), /*suppress=*/true);
            return rtThrowTypeError("Math.sumPrecise: element is not a number").rawBits();
        }
        double d = item.get().asNumber();
        if (std::isnan(d)) {
            anyNaN = true;
        } else if (d == std::numeric_limits<double>::infinity()) {
            countPosInf++;
        } else if (d == -std::numeric_limits<double>::infinity()) {
            countNegInf++;
        } else {
            if (d != 0.0 || !std::signbit(d)) {
                allMinusZero = false;
            }
            double x = d;
            size_t i = 0;
            for (size_t j = 0; j < partials.size(); ++j) {
                double y = partials[j];
                if (std::abs(x) < std::abs(y)) std::swap(x, y);
                double hi = x + y;
                if (std::isinf(hi)) {
                    const double sign = hi > 0 ? 1.0 : -1.0;
                    big += sign;
                    x = (x - sign * 0x1p1023) - sign * 0x1p1023;
                    if (std::abs(x) < std::abs(y)) std::swap(x, y);
                    hi = x + y;
                }
                double lo = y - (hi - x);
                x = hi;
                if (lo != 0.0) {
                    partials[i++] = lo;
                }
            }
            partials.resize(i);
            if (x != 0.0) {
                partials.push_back(x);
            }
        }
    }
    if (anyNaN || (countPosInf > 0 && countNegInf > 0)) {
        return Value::fromDouble(std::numeric_limits<double>::quiet_NaN()).rawBits();
    }
    if (countPosInf > 0) {
        return Value::fromDouble(std::numeric_limits<double>::infinity()).rawBits();
    }
    if (countNegInf > 0) {
        return Value::fromDouble(-std::numeric_limits<double>::infinity()).rawBits();
    }
    if (partials.empty() && big == 0) {
        return Value::fromDouble(allMinusZero ? -0.0 : 0.0).rawBits();
    }

    const auto twoSum = [](double x, double y, double& lo) {
        const double hi = x + y;
        lo = y - (hi - x);
        return hi;
    };
    // From the largest down, until a part is lost to rounding.
    auto n = static_cast<int64_t>(partials.size()) - 1;
    double hi = 0.0, lo = 0.0;
    if (big != 0) {
        const double next = n >= 0 ? partials[n] : 0.0;
        --n;
        if (std::abs(big) > 1 || big * next > 0) {
            return Value::fromDouble(big * std::numeric_limits<double>::infinity()).rawBits();
        }
        // 2^1024 less something, which may be in range again: at half the size.
        hi = twoSum(big * 0x1p1023, next / 2, lo);
        lo *= 2;
        if (std::isinf(2 * hi)) {
            // Half a unit below 2^1024 rounds to infinity, unless what is left
            // takes it further from there.
            const bool below = lo == big * -0x1p970 && n >= 0 && partials[n] * big < 0;
            return Value::fromDouble(big * (below ? std::numeric_limits<double>::max()
                                                  : std::numeric_limits<double>::infinity()))
                .rawBits();
        }
        if (lo != 0) partials[++n] = lo;
        lo = 0;
        hi *= 2;
    }
    while (n >= 0 && lo == 0.0) {
        hi = twoSum(hi, partials[n], lo);
        --n;
    }
    // The rest of the parts break a tie.
    if (n >= 0 && ((lo > 0 && partials[n] > 0) || (lo < 0 && partials[n] < 0))) {
        const double y = lo * 2, x = hi + y;
        if (y == x - hi) hi = x;
    }
    return Value::fromDouble(hi == 0.0 ? 0.0 : hi).rawBits();
}

using MathFn = NativeMethod;

struct MathConst {
    const char* name;
    double value;
};

const MathFn kMathFunctions[] = {
    // The six with exported code pointers (bronze_abi.h) are the ones a call
    // site can dispatch directly; the registration here is what makes the
    // guard's pointer compare mean "still the intrinsic".
    {"abs", bronze_math_abs, 1, 1},         {"floor", bronze_math_floor, 1, 1},
    {"ceil", bronze_math_ceil, 1, 1},       {"trunc", bronze_math_trunc, 1, 1},
    {"round", bronze_math_round, 1, 1},     {"sign", bronze_math_sign, 1, 1},
    {"sqrt", bronze_math_sqrt, 1, 1},       {"cbrt", mathUnary<unaryCbrt>, 1, 1},
    {"exp", bronze_math_exp, 1, 1},     {"expm1", mathUnary<unaryExpm1>, 1, 1},
    {"log", bronze_math_log, 1, 1},     {"log1p", mathUnary<unaryLog1p>, 1, 1},
    {"log2", mathUnary<unaryLog2>, 1, 1},   {"log10", mathUnary<unaryLog10>, 1, 1},
    {"sin", bronze_math_sin, 1, 1},         {"cos", bronze_math_cos, 1, 1},
    {"tan", bronze_math_tan, 1, 1},     {"asin", bronze_math_asin, 1, 1},
    {"acos", bronze_math_acos, 1, 1},   {"atan", bronze_math_atan, 1, 1},
    {"sinh", mathUnary<unarySinh>, 1, 1},   {"cosh", mathUnary<unaryCosh>, 1, 1},
    {"tanh", mathUnary<unaryTanh>, 1, 1},   {"asinh", mathUnary<unaryAsinh>, 1, 1},
    {"acosh", mathUnary<unaryAcosh>, 1, 1}, {"atanh", mathUnary<unaryAtanh>, 1, 1},
    {"fround", bronze_math_fround, 1, 1},
    {"f16round", mathUnary<unaryF16round>, 1, 1},
    {"clz32", bronze_math_clz32, 1, 1},     {"imul", bronze_math_imul, 2, 2},
    {"atan2", bronze_math_atan2, 2, 2},             {"pow", mathPow, 2, 2},
    // Arity 0 is not "takes nothing": FunctionHeader::arity is the count a
    // short call is PADDED with undefined up to, and a variadic builtin
    // must see the real argc — `Math.min()` is Infinity, while the same
    // call padded to two undefineds is NaN. The three below are the
    // variadic ones; the rest declare their real parameter count so a short
    // call reaches them as the language says, with undefined. Their `length`
    // is 21.3.2's 2 all the same (21.3.2.24, 21.3.2.25, 21.3.2.18).
    {"min", bronze_math_min, 0, 2},         {"max", bronze_math_max, 0, 2},
    {"hypot", mathHypot, 0, 2},             {"random", mathRandom, 0, 0},
    {"sumPrecise", mathSumPrecise, 1, 1},
};

const MathConst kMathConstants[] = {
    {"E", 2.718281828459045},       {"LN10", 2.302585092994046},
    {"LN2", 0.6931471805599453},    {"LOG10E", 0.4342944819032518},
    {"LOG2E", 1.4426950408889634},  {"PI", 3.141592653589793},
    {"SQRT1_2", 0.7071067811865476}, {"SQRT2", 1.4142135623730951},
};

const char* const kMathUnimplemented[] = {nullptr};

thread_local Value g_mathObject = Value::fromUndefined();

}  // namespace

// ---- The direct-dispatch surface (bronze_abi.h) -----------------------------
//
// The scalar kernels first: generated code's fast path calls them on
// already-unboxed doubles, and the function objects below call the same
// ones, so every tier answers alike. `sqrt` and `abs` have no kernel because
// they are single instructions.
//
// Every transcendental (sin through atanh, exp, log and its kin, cbrt,
// hypot) is brass's math runtime (brass/runtime/fast_trig.hpp): V8's
// fdlibm-derived ieee754 functions, the same bits on every platform (the
// platform libms differ in the last bit on a few percent of arguments), with
// no FP-environment save and restore. (Newer V8s take log, log1p and log2 from
// llvm-libc, so node can differ from them in the last bit.) pow is glibc's
// algorithm, whose bits node has on x64 Linux.

// Compiled code calls brass's own entry points for sin and cos
// (brass_sin_f64, brass_cos_f64, and brass_sincos_f64 where brass's
// sincos_fuse pairs a sine and a cosine of one value), with no wrapper
// between: the runtime exports them (BRONZE_ABI_BRASS_PLAIN_SYMBOLS).

// The libm members a speculated call site computes directly (il2mir's
// il_lowering_calls.cpp): each function object's code is the boxed wrapper
// below, and the wrapper and the site's fast path call the one kernel, so the
// two cannot differ in a bit.
extern "C" double bronze_math_exp_f64(double x) { return brass::math::exp_f64(x); }
extern "C" double bronze_math_log_f64(double x) { return brass::math::log_f64(x); }
extern "C" double bronze_math_tan_f64(double x) { return brass::math::tan_f64(x); }
extern "C" double bronze_math_asin_f64(double x) { return brass::math::asin_f64(x); }
extern "C" double bronze_math_acos_f64(double x) { return brass::math::acos_f64(x); }
extern "C" double bronze_math_atan_f64(double x) { return brass::math::atan_f64(x); }
extern "C" double bronze_math_atan2_f64(double y, double x) { return brass::math::atan2_f64(y, x); }

// `math.random` (il_op.h): a proven `Math.random()` call compiled to this, the
// native's own generator, so the two forms draw from one sequence.
extern "C" double bronze_math_random_f64() { return randomUnit(); }

// Exactly ECMA-262 21.3.2.25/21.3.2.24 for two number arguments, phrased so a
// pass over {a, b} matches the variadic natives' fold: NaN anywhere wins, and
// -0 sorts below +0.
extern "C" double bronze_math_min2_f64(double a, double b) {
    if (std::isnan(a)) return a;
    if (std::isnan(b)) return b;
    return lessForMinMax(b, a) ? b : a;
}

extern "C" double bronze_math_max2_f64(double a, double b) {
    if (std::isnan(a)) return a;
    if (std::isnan(b)) return b;
    return lessForMinMax(a, b) ? b : a;
}

// The function objects' code pointers. Same bodies the anonymous statics had;
// exported names, because the call-site guard compares against the symbol.

extern "C" uint64_t bronze_math_sqrt(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(std::sqrt(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_sin(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(brass_sin_f64(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_cos(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(brass_cos_f64(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_exp(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(bronze_math_exp_f64(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_log(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(bronze_math_log_f64(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_tan(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(bronze_math_tan_f64(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_asin(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(bronze_math_asin_f64(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_acos(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(bronze_math_acos_f64(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_atan(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(bronze_math_atan_f64(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_atan2(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    // y, then x (21.3.2.8): ToNumber of each is user-visible (mathHypot).
    const double y = argAt(argc, argv, 0);
    const double x = argAt(argc, argv, 1);
    return Value::fromDouble(bronze_math_atan2_f64(y, x)).rawBits();
}

extern "C" uint64_t bronze_math_abs(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(std::abs(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_min(uint64_t e, uint64_t t, uint32_t argc, const uint64_t* argv) {
    return mathMin(e, t, argc, argv);
}

extern "C" uint64_t bronze_math_max(uint64_t e, uint64_t t, uint32_t argc, const uint64_t* argv) {
    return mathMax(e, t, argc, argv);
}

extern "C" uint64_t bronze_math_imul(uint64_t e, uint64_t t, uint32_t argc, const uint64_t* argv) {
    return mathImul(e, t, argc, argv);
}

extern "C" uint64_t bronze_math_clz32(uint64_t e, uint64_t t, uint32_t argc, const uint64_t* argv) {
    return mathClz32(e, t, argc, argv);
}

extern "C" uint64_t bronze_math_trunc(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(unaryTrunc(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_sign(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(jsSign(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_fround(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(unaryFround(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_floor(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(unaryFloor(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_ceil(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(unaryCeil(argAt(argc, argv, 0))).rawBits();
}

extern "C" uint64_t bronze_math_round(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    return Value::fromDouble(jsRound(argAt(argc, argv, 0))).rawBits();
}

extern "C" double bronze_math_round_f64(double x) {
    return jsRound(x);
}

const char* rtMathNativeName(const void* code) {
    if (code == nullptr) return nullptr;
    for (const MathFn& f : kMathFunctions) {
        if (reinterpret_cast<const void*>(f.code) == code) return f.name;
    }
    return nullptr;
}

Value rtMathObject() {
    if (g_mathObject.isObject()) return g_mathObject;

    // Its own root shape, not the one every `{}` literal shares: a property
    // site reading `Math.sqrt` and one reading `point.x` would otherwise
    // walk the same transition tree and miss each other's caches forever.
    //
    // The shape still names %Object.prototype% because 21.3.1 says `Math`'s
    // [[Prototype]] IS that object: a root shape carrying `undefined` instead
    // left `Object.getPrototypeOf(Math)` with no answer to give and
    // `Math.hasOwnProperty` undefined, which is the ordinary-object half of
    // the namespace that programs reflect over.
    Rooted<Value> obj{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(rtObjectPrototype())))};
    obj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;

    for (const MathFn& fn : kMathFunctions) {
        // A profile of the runtime wants the QUALIFIED "Math.cos" where the
        // function object's own `name` is the bare "cos"; the registry is
        // profile-only and no-ops unless BRONZE_PROFILE=1.
        profileNameNative(reinterpret_cast<const void*>(fn.code), "Math", fn.name);
        Rooted<Value> key{rtMakeString(fn.name)};
        Rooted<Value> val{rtNativeFunction(fn.code, fn.arity, fn.name, fn.length)};
        // 21.3.1: every member of the namespace is non-enumerable, which is
        // what keeps `for (const k in Math)` and `Object.keys(Math)` empty the
        // way they are in a spec engine — the default here is an ordinary
        // assignment's `enumerable: true`, and a reflective walk saw 44 keys.
        obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val, nullptr,
                                                    /*enumerable=*/false, /*defineOwn=*/true);
        // `random` is replaceable per realm (rt_replaceable_builtins.h).
        if (fn.code == mathRandom) {
            rtRegisterReplaceableBuiltin(obj.get(), fn.name, ReplaceableBuiltin::MathRandom,
                                         val.get());
        }
    }
    for (const MathConst& c : kMathConstants) {
        Rooted<Value> key{rtMakeString(c.name)};
        Rooted<Value> val{Value::fromDouble(c.value)};
        // 21.3.1: every value property of Math is { [[Writable]]: false,
        // [[Enumerable]]: false, [[Configurable]]: false }. Compiled code
        // folds a pristine `Math.PI` to its double (types/math_builtins.h),
        // and these attributes are what make that true however Math is reached.
        obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val, nullptr,
                                                    /*enumerable=*/false, /*defineOwn=*/true,
                                                    /*receiver=*/nullptr, /*refused=*/nullptr,
                                                    /*writable=*/false, /*configurable=*/false);
    }

    // 21.3.1.9: `Math[@@toStringTag]` is the string "Math", which is what makes
    // `Object.prototype.toString.call(Math)` read "[object Math]". An own
    // property of this object in the specification, so it is one here too.
    rtDefineToStringTag(obj, "Math");

    g_mathObject = obj.get();
    rtHeap().add_permanent_root(&g_mathObject);
    return g_mathObject;
}

bool rtMathCheckMissingMember(Value obj, const std::string& key) {
    if (!g_mathObject.isObject() || obj.rawBits() != g_mathObject.rawBits()) return false;
    rtCheckUnimplementedMember("Math", kMathUnimplemented,
                               sizeof(kMathUnimplemented) / sizeof(kMathUnimplemented[0]), key);
    return true;
}

}  // namespace bronze::runtime

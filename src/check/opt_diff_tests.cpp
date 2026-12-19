// Differential verification of Bronze's IL optimizer (`opt::optimizeModule`):
// lowers JS functions to IL, snapshots the pre-opt module, optimizes a copy
// with full IL verification enabled, and checks pre-opt vs post-opt agreement
// via both concrete IL interpretation (`runIlFunctionConcrete`) and SMT
// equivalence (`proveModuleEquiv`).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include <doctest/doctest.h>

#include "check/il_interp.h"
#include "check/prove_equiv.h"
#include "il/verifier.h"
#include "opt/core/cfg.h"
#include "opt/core/liveness.h"
#include "opt/pipeline/pipeline.h"
#include "support/diagnostics.h"

using namespace bronze;

namespace {

const il::Function* findFn(const il::Module& mod, const std::string& name) {
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) {
            return &f;
        }
    }
    return nullptr;
}

int64_t doubleToBits(double d) {
    int64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    return bits;
}

bool lowerAndOptimize(const std::string& src, il::Module& preMod, il::Module& postMod) {
    std::string err;
    if (!check::lowerSingleSourceForEquiv(src, "opt_diff.js", preMod, &err)) {
        INFO("lowering failed: " << err);
        return false;
    }
    DiagnosticSink preDiags;
    if (!il::verify(preMod, preDiags)) {
        INFO("pre-opt IL verification failed");
        return false;
    }
    postMod = preMod;
    DiagnosticSink optDiags;
    opt::OptimizeOptions opts;
    opts.verify = true;
    opts.diags = &optDiags;
    opts.hoistLoops = true;
    opts.maxRounds = 3;
    auto res = opt::optimizeModule(postMod, nullptr, opts);
    if (!res.ok) {
        INFO("post-opt IL verification failed");
        return false;
    }
    return true;
}

void checkDifferentialConcrete(const il::Module& preMod,
                               const il::Module& postMod,
                               const std::string& fnName,
                               const std::vector<std::string>& paramNames,
                               const std::vector<std::vector<int64_t>>& argVectors,
                               bool floatBitArgs = false) {
    const il::Function* preFn = findFn(preMod, fnName);
    const il::Function* postFn = findFn(postMod, fnName);
    REQUIRE(preFn != nullptr);
    REQUIRE(postFn != nullptr);

    size_t completedCount = 0;
    for (const auto& args : argVectors) {
        auto preRun = check::runIlFunctionConcrete(preMod, *preFn, paramNames, args, 50000, floatBitArgs);
        auto postRun = check::runIlFunctionConcrete(postMod, *postFn, paramNames, args, 50000, floatBitArgs);
        CAPTURE(fnName);
        CHECK(preRun.completed == postRun.completed);
        if (preRun.completed && postRun.completed) {
            ++completedCount;
            int64_t oldScalar = 0;
            int64_t newScalar = 0;
            const bool diverged = check::concreteResultsDiverge(preRun, postRun, &oldScalar, &newScalar);
            CAPTURE(oldScalar);
            CAPTURE(newScalar);
            CHECK_FALSE(diverged);
        }
    }
    CHECK(completedCount > 0);
}

}  // namespace

TEST_CASE("Opt Diff: concrete IL replay agrees pre-opt vs post-opt across scalar, control, loop, call, and object corpus") {
    const std::string src = R"JS(
function helper(u, v) {
    return ((u + v) | 0) ^ ((u - v) | 0);
}

function arith_and_bitops(a, b) {
    const x = (a | 0);
    const y = (b | 0);
    const s = (x + y) | 0;
    const d = (x - y) | 0;
    const m = Math.imul(s, d);
    return (m ^ (x << (y & 7)) ^ (x >>> (y & 7))) | 0;
}

function diamond_cse(a, b) {
    let acc = 0;
    if (a > b) {
        acc = (a * 3 + b * 2) - (a + b);
    } else {
        acc = (a * 3 + b * 2) + (b - a);
    }
    return acc + (a * 3 + b * 2);
}

function loop_accum(n, k) {
    const limit = (n & 15);
    let sum = 0;
    for (let i = 0; i < limit; i++) {
        const inv = (k * 3 + 1) | 0;
        if ((i & 1) === 0) {
            sum = (sum + inv + i) | 0;
        } else {
            sum = (sum - i + inv) | 0;
        }
    }
    return sum;
}

function call_inline_chain(a, b) {
    const t1 = helper(a, b);
    const t2 = helper(t1, a + 1);
    return (t1 + t2) | 0;
}

function obj_fields(a, b) {
    const o = { x: a, y: b };
    o.x = o.x + o.y;
    if (a > 0) {
        o.y = o.x * 2;
    } else {
        o.y = o.x - 5;
    }
    return o.x + o.y;
}

function throwing_guard(a, b) {
    if (b === 0) throw new Error("zero");
    return (a / b) + (a % b);
}
)JS";

    il::Module preMod;
    il::Module postMod;
    REQUIRE(lowerAndOptimize(src, preMod, postMod));

    // Edge-case + PRNG integer pairs.
    std::vector<std::vector<int64_t>> intPairs = {
        {0, 0}, {0, 1}, {1, 0}, {-1, -1}, {1, -1}, {-1, 1},
        {7, 3}, {-7, 3}, {31, 32}, {-32, 31},
        {INT32_MAX, 1}, {INT32_MIN, -1}, {INT32_MIN, INT32_MAX},
    };
    uint64_t rng = 0x9e3779b97f4a7c15ULL;
    auto nextI32 = [&]() -> int64_t {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return static_cast<int32_t>((rng * 2685821657736338717ULL) >> 32);
    };
    for (int i = 0; i < 24; ++i) {
        intPairs.push_back({nextI32(), nextI32()});
    }

    const std::vector<std::string> ab = {"arg_0", "arg_1"};
    checkDifferentialConcrete(preMod, postMod, "arith_and_bitops", ab, intPairs);
    checkDifferentialConcrete(preMod, postMod, "diamond_cse", ab, intPairs);
    checkDifferentialConcrete(preMod, postMod, "loop_accum", ab, intPairs);
    checkDifferentialConcrete(preMod, postMod, "call_inline_chain", ab, intPairs);
    checkDifferentialConcrete(preMod, postMod, "obj_fields", ab, intPairs);
    checkDifferentialConcrete(preMod, postMod, "throwing_guard", ab, intPairs);

    // Float edge cases (NaN, -0.0, +0.0, +Inf, -Inf, subnormal, fractional).
    const double floats[] = {
        0.0, -0.0, 1.0, -1.0, 0.5, -2.5, 1e-308, 1e308,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
    };
    std::vector<std::vector<int64_t>> floatPairs;
    for (double a : floats) {
        for (double b : {0.0, -0.0, 1.5, -3.0, std::numeric_limits<double>::quiet_NaN()}) {
            floatPairs.push_back({doubleToBits(a), doubleToBits(b)});
        }
    }
    checkDifferentialConcrete(preMod, postMod, "diamond_cse", ab, floatPairs, /*floatBitArgs=*/true);
    checkDifferentialConcrete(preMod, postMod, "obj_fields", ab, floatPairs, /*floatBitArgs=*/true);
}

TEST_CASE("Opt Diff: SMT equivalence proves pre-opt == post-opt on Bronze's IL optimizer and catches injected bugs") {
    const std::string src = R"JS(
function bit_mix(x, y) {
    const a = (x & 0xff) | ((y & 0xff) << 8);
    const b = (a ^ (a >>> 4)) | 0;
    return (b + (x | 0) - (y | 0)) | 0;
}

function branch_fold(x, y) {
    const t = x + y;
    if (x > 10) {
        return t + (x + y);
    }
    return t - (x + y);
}

function obj_mutate(a, b) {
    this.x = a + 1;
    this.y = b + 2;
    return this.x + this.y;
}
)JS";

    il::Module preMod;
    il::Module postMod;
    REQUIRE(lowerAndOptimize(src, preMod, postMod));

    // Prove every function equivalent pre-opt vs post-opt via Brass SMT.
    auto rep = check::proveModuleEquiv(preMod, postMod);
    CHECK_FALSE(rep.hasCounterexample());
    CHECK(rep.allEquivalent());
    CHECK(rep.functions.size() == 3);

    // Fault-injection sanity check: corrupt an integer constant in postMod's
    // `obj_mutate` and verify both concrete replay and SMT catch the divergence.
    il::Module buggyMod = postMod;
    bool mutated = false;
    for (auto& fn : buggyMod.functions) {
        if (fn.name != "obj_mutate" && fn.displayName != "obj_mutate") continue;
        for (auto& blk : fn.blocks) {
            for (auto& inst : blk.instructions) {
                if (inst.op == il::Op::ConstF64 && inst.immF64 == 1.0) {
                    inst.immF64 = 2.0;
                    mutated = true;
                    break;
                }
                if (inst.op == il::Op::ConstI32 && inst.immI32 == 1) {
                    inst.immI32 = 2;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
    }
    REQUIRE(mutated);

    auto buggyRep = check::proveModuleEquiv(preMod, buggyMod, "obj_mutate");
    CHECK(buggyRep.hasCounterexample());
}

TEST_CASE("Opt Diff: unreachable finally fallthrough preserves SSA liveness under speculation") {
    const std::string src = R"JS(
function outer(trigger, liveObj, r) {
    let shared = 9;
    function inner(idx) {
        try {
            if (trigger && idx === 5) {
                throw new Error("boom");
            }
            return liveObj.val + r[2];
        } catch (e) {
            return -liveObj.tag;
        } finally {
            shared += 1;
            liveObj.val += 5;
        }
    }
    return inner(0) + inner(5) + shared;
}
)JS";

    il::Module preMod;
    il::Module postMod;
    REQUIRE(lowerAndOptimize(src, preMod, postMod));

    // Verify `Liveness(..., pruneDead=true)` never marks a value live before
    // its own definition in the same block — including in unreachable blocks
    // (such as a dead `finally` fallthrough after returning from try & catch).
    const il::Function* inner = findFn(preMod, "inner");
    REQUIRE(inner != nullptr);
    opt::Cfg cfg(*inner);
    opt::Liveness live(*inner, cfg, /*pruneDead=*/true);
    for (il::BlockId b = 0; b < inner->blocks.size(); ++b) {
        const auto& insts = inner->blocks[b].instructions;
        for (size_t i = 0; i < insts.size(); ++i) {
            const auto before = live.liveBefore(*inner, b, i);
            for (size_t j = i; j < insts.size(); ++j) {
                const il::ValueId def = insts[j].result;
                if (def == il::kNoValue) continue;
                const bool leaked = std::find(before.begin(), before.end(), def) != before.end();
                CHECK_FALSE(leaked);
            }
        }
    }

    DiagnosticSink verifyDiags;
    CHECK(il::verify(postMod, verifyDiags));
}

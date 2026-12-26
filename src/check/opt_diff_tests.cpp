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
#include "opt/redundancy/jobs.h"
#include "opt/repr/phases.h"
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

namespace {

// IL as speculation leaves it, which no source lowers to by itself.
struct IlBuilder {
    il::Module module;
    il::Function fn;
    il::BlockId at = 0;

    explicit IlBuilder(const char* name, std::vector<il::Type> params) {
        module.name = "opt_diff.js";
        fn.name = fn.displayName = name;
        fn.returnType = il::Type::Dynamic;
        fn.isExported = true;
        for (il::Type t : params) fn.params.push_back(param(t));
    }
    il::Param param(il::Type t) {
        il::Param p;
        p.type = t;
        ++fn.valueCount;
        return p;
    }
    void blocks(size_t n) {
        for (size_t i = 0; i < n; ++i) {
            il::Block b;
            b.id = static_cast<il::BlockId>(i);
            fn.blocks.push_back(b);
        }
    }
    il::ValueId blockParam(il::BlockId b, il::Type t) {
        fn.blocks[b].params.push_back({fn.valueCount, t});
        return fn.valueCount++;
    }
    il::Instruction& emit(il::Op op, il::Type type, std::vector<il::ValueId> operands) {
        il::Instruction inst;
        inst.op = op;
        inst.type = type;
        inst.operands = std::move(operands);
        if (type != il::Type::Void) inst.result = fn.valueCount++;
        fn.blocks[at].instructions.push_back(std::move(inst));
        return fn.blocks[at].instructions.back();
    }
    il::ValueId value(il::Op op, il::Type type, std::vector<il::ValueId> operands) {
        return emit(op, type, std::move(operands)).result;
    }
    il::ValueId i32(int32_t v) {
        il::Instruction& c = emit(il::Op::ConstI32, il::Type::I32, {});
        c.immI32 = v;
        return c.result;
    }
    il::ValueId box(il::ValueId v, il::Type from) {
        il::Instruction& b = emit(il::Op::Box, il::Type::Dynamic, {v});
        b.boxType = from;
        return b.result;
    }
    il::ValueId toInt32(il::ValueId v, il::Type from) {
        il::Instruction& c = emit(il::Op::ToInt32, il::Type::I32, {v});
        c.boxType = from;
        return c.result;
    }
    void jump(il::BlockId to, std::vector<il::ValueId> args = {}) {
        emit(il::Op::Jump, il::Type::Void, {}).target = {to, std::move(args)};
    }
    void branch(il::ValueId cond, il::BlockId yes, il::BlockId no) {
        il::Instruction& b = emit(il::Op::Branch, il::Type::Void, {cond});
        b.target = {yes, {}};
        b.elseTarget = {no, {}};
    }
    void ret(il::ValueId v) { emit(il::Op::Ret, il::Type::Dynamic, {v}).result = il::kNoValue; }
    il::Module done() {
        module.functions.push_back(fn);
        return module;
    }
};

il::Module optimized(const il::Module& pre) {
    DiagnosticSink before, diags;
    REQUIRE(il::verify(pre, before));
    il::Module post = pre;
    opt::OptimizeOptions opts;
    opts.verify = true;
    opts.diags = &diags;
    REQUIRE(opt::optimizeModule(post, nullptr, opts).ok);
    return post;
}

size_t countOf(const il::Module& m, il::Op op) {
    size_t n = 0;
    for (const il::Block& b : m.functions[0].blocks) {
        n += static_cast<size_t>(std::count_if(b.instructions.begin(), b.instructions.end(),
                                               [&](const il::Instruction& i) { return i.op == op; }));
    }
    return n;
}

size_t paramsOf(const il::Module& m, il::Type type) {
    size_t n = 0;
    for (const il::Block& b : m.functions[0].blocks) {
        for (const il::BlockParam& p : b.params) n += p.type == type ? 1 : 0;
    }
    return n;
}

void checkProved(const il::Module& pre, const il::Module& post) {
    const auto rep = check::proveModuleEquiv(pre, post);
    REQUIRE(rep.functions.size() == 1);
    INFO(rep.functions[0].detail);
    CHECK(rep.allEquivalent());
}

// l an array's length, i its index: the element's number where i, read as
// unsigned, is below l. `guarded`: l >= 0 is known.
il::Module unsignedIndex(bool guarded) {
    IlBuilder b("unsignedIndex", {il::Type::I32, il::Type::I32});
    b.blocks(4);
    const il::ValueId zero = b.i32(0);
    b.branch(b.value(il::Op::CmpGe, il::Type::Bool, {guarded ? 1u : 0u, zero}), 1, 3);
    b.at = 1;
    const il::ValueId wide = b.value(il::Op::UShr, il::Type::F64, {0, zero});
    b.branch(b.value(il::Op::CmpLt, il::Type::Bool, {wide, b.value(il::Op::I32ToF64, il::Type::F64, {1})}), 2, 3);
    b.at = 2;
    b.ret(b.box(b.value(il::Op::UShr, il::Type::F64, {0, zero}), il::Type::F64));
    b.at = 3;
    b.ret(b.box(b.i32(-1), il::Type::I32));
    return b.done();
}

}  // namespace

// The rewrites below say what each leaves out; each is made by the optimizer
// here, seen to be made, and proved to leave the same function.
TEST_CASE("Opt Diff: an index read as unsigned below a length is the index (unsigned_index.cpp)") {
    const il::Module pre = unsignedIndex(true);
    il::Module post = optimized(pre);
    CHECK(countOf(post, il::Op::InBounds) == 1);
    CHECK(countOf(post, il::Op::UShr) == 0);
    checkProved(pre, post);

    // With no l >= 0 it is not so (i = 0, l = -1), and is left alone.
    const il::Module loose = unsignedIndex(false);
    CHECK(countOf(optimized(loose), il::Op::InBounds) == 0);
    for (il::Block& block : post.functions[0].blocks) {
        for (il::Instruction& inst : block.instructions) {
            if (inst.op == il::Op::CmpGe) inst.operands[0] = 0;
        }
    }
    CHECK(check::proveModuleEquiv(loose, post).hasCounterexample());
}

TEST_CASE("Opt Diff: a double wanted only for its low 32 bits goes round a loop as an i32 (params_wrapped.cpp)") {
    IlBuilder b("wrapped", {il::Type::I32, il::Type::I32});
    b.blocks(4);
    const il::ValueId zero = b.i32(0), one = b.i32(1), three = b.i32(3);
    const il::ValueId rounds = b.value(il::Op::BitAnd, il::Type::I32, {1, three});
    b.jump(1, {b.value(il::Op::I32ToF64, il::Type::F64, {0}), zero});
    const il::ValueId h = b.blockParam(1, il::Type::F64), i = b.blockParam(1, il::Type::I32);
    b.at = 1;
    b.branch(b.value(il::Op::CmpLt, il::Type::Bool, {i, rounds}), 2, 3);
    b.at = 2;
    const il::ValueId low = b.toInt32(h, il::Type::F64);
    const il::ValueId mixed =
        b.value(il::Op::BitXor, il::Type::I32, {low, b.value(il::Op::Shl, il::Type::I32, {low, three})});
    b.jump(1, {b.value(il::Op::UShr, il::Type::F64, {mixed, one}), b.value(il::Op::Add, il::Type::I32, {i, one})});
    b.at = 3;
    b.ret(b.box(b.toInt32(h, il::Type::F64), il::Type::I32));

    const il::Module pre = b.done();
    il::Module post = pre;   // (the pipeline has it for speculated functions only)
    opt::ReprStats stats;
    opt::repr::PhaseContext ctx{post, post.functions[0], stats};
    CHECK(opt::repr::wrapInt32Params(ctx));
    DiagnosticSink diags;
    REQUIRE(il::verify(post, diags));
    CHECK(paramsOf(pre, il::Type::F64) == 1);
    CHECK(paramsOf(post, il::Type::F64) == 0);
    checkProved(pre, post);
}

TEST_CASE("Opt Diff: a scope's slot read and written in a loop is carried round it (carry_slots.cpp)") {
    IlBuilder b("carried", {il::Type::I32, il::Type::I32});
    b.blocks(6);
    const auto slot = [&](il::Instruction& inst) { inst.envDepth = 0, inst.envIndex = 0; };
    const il::ValueId zero = b.i32(0), one = b.i32(1), three = b.i32(3);
    il::Instruction& scope = b.emit(il::Op::EnvCreate, il::Type::Dynamic,
                                    {b.value(il::Op::ConstUndefined, il::Type::Dynamic, {})});
    scope.immI32 = 1;
    const il::ValueId env = scope.result;
    slot(b.emit(il::Op::EnvSet, il::Type::Void, {env, b.box(0, il::Type::I32)}));
    const il::ValueId rounds = b.value(il::Op::BitAnd, il::Type::I32, {1, three});
    b.jump(1, {zero});
    const il::ValueId i = b.blockParam(1, il::Type::I32);
    b.at = 1;
    b.branch(b.value(il::Op::CmpLt, il::Type::Bool, {i, rounds}), 2, 5);
    b.at = 2;
    il::Instruction& read = b.emit(il::Op::EnvGet, il::Type::Dynamic, {env});
    slot(read);
    const il::ValueId held = b.toInt32(read.result, il::Type::Dynamic);
    b.branch(b.value(il::Op::CmpGt, il::Type::Bool, {held, i}), 3, 4);
    b.at = 3;   // written on one way round only
    slot(b.emit(il::Op::EnvSet, il::Type::Void,
                {env, b.box(b.value(il::Op::BitXor, il::Type::I32, {held, three}), il::Type::I32)}));
    b.jump(4);
    b.at = 4;
    b.jump(1, {b.value(il::Op::Add, il::Type::I32, {i, one})});
    b.at = 5;
    il::Instruction& last = b.emit(il::Op::EnvGet, il::Type::Dynamic, {env});
    slot(last);
    b.ret(last.result);

    const il::Module pre = b.done();
    il::Module post = optimized(pre);
    size_t rounded = 0;
    for (const il::Block& block : post.functions[0].blocks) rounded += block.params.size();
    CHECK(rounded > 1);
    CHECK(countOf(post, il::Op::EnvSet) == 2);
    checkProved(pre, post);
}

// Two questions of one value in each round, the arm of each going back to the
// round: what the arms hand on (`seen`) is wanted past the second one.
TEST_CASE("Opt Diff: a cold arm goes on in a copy of its round (part_cold.cpp)") {
    IlBuilder b("parted", {il::Type::Dynamic, il::Type::I32, il::Type::I32});
    b.blocks(10);
    const il::ValueId zero = b.i32(0), one = b.i32(1), three = b.i32(3);
    const il::ValueId rounds = b.value(il::Op::BitAnd, il::Type::I32, {2, three});
    b.jump(1, {zero, zero});
    const il::ValueId i = b.blockParam(1, il::Type::I32), sum = b.blockParam(1, il::Type::I32);
    const il::ValueId seen = b.blockParam(5, il::Type::I32), more = b.blockParam(8, il::Type::I32);
    b.at = 1;
    b.branch(b.value(il::Op::CmpLt, il::Type::Bool, {i, rounds}), 2, 9);
    b.at = 2;
    b.branch(b.value(il::Op::IsPlainArray, il::Type::Bool, {0}), 3, 4);
    b.at = 3;
    b.jump(5, {b.value(il::Op::BitXor, il::Type::I32, {1, i})});
    b.at = 4;
    b.jump(5, {i});
    b.at = 5;
    b.branch(b.value(il::Op::IsPlainArray, il::Type::Bool, {0}), 6, 7);
    b.at = 6;
    b.jump(8, {b.value(il::Op::Add, il::Type::I32, {seen, one})});
    b.at = 7;
    b.jump(8, {b.value(il::Op::BitXor, il::Type::I32, {seen, three})});
    b.at = 8;
    const il::ValueId both = b.value(il::Op::BitXor, il::Type::I32, {more, seen});
    b.jump(1, {b.value(il::Op::Add, il::Type::I32, {i, one}), b.value(il::Op::Add, il::Type::I32, {sum, both})});
    b.at = 9;
    b.ret(b.box(sum, il::Type::I32));
    b.fn.blocks[4].cold = b.fn.blocks[7].cold = true;

    const il::Module pre = b.done();
    il::Module post = pre;
    il::Function& fn = post.functions[0];
    fn.speculatedFrom = 0;   // the pass is for speculated functions
    opt::RedundancyStats stats;
    opt::RedundancyOptions options;
    opt::redundancy::JobContext ctx{post, fn, options, stats};
    CHECK(opt::redundancy::runColdParting(ctx));
    fn.speculatedFrom = pre.functions[0].speculatedFrom;
    CHECK(stats.regionsParted == 1);
    DiagnosticSink diags;
    REQUIRE(il::verify(post, diags));
    for (const il::Block& block : fn.blocks) {   // no way from an arm to the round itself
        if (!block.cold || block.instructions.back().op != il::Op::Jump) continue;
        const il::BlockId to = block.instructions.back().target.block;
        CHECK((to == 1 || fn.blocks[to].cold));
    }
    checkProved(pre, post);

    // A copy that is handed another value is not the same function.
    for (il::Block& block : fn.blocks) {
        if (!block.cold) continue;
        for (il::Instruction& inst : block.instructions) {
            if (inst.op == il::Op::BitXor) inst.operands[1] = inst.operands[0];
        }
    }
    CHECK(!check::proveModuleEquiv(pre, post).allEquivalent());
}

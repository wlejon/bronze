// The compiled operators against the standard: prove_operators.h's second proof.

#include "check/prove_operators.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/mir/types.hpp>
#include <verify/mir_sym_exec.hpp>

#include <cstdio>
#include <map>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

namespace {

// Where the executor puts the thread's block (mir_sym_exec_inst.cpp).
constexpr uint64_t kTlsBase = 0x7FFE000000000000ULL;

struct Terms {
    BVContext& c;
    Node no() { return c.make_const(0, 1); }
    Node yes() { return c.make_const(1, 1); }
    Node all(Node a, Node b) { return c.make_binary(BVOp::And, a, b, 1); }
    Node any(Node a, Node b) { return c.make_binary(BVOp::Or, a, b, 1); }
    Node isnt(Node a) { return c.make_unary(BVOp::Not, a, 1); }
    Node same(Node a, Node b) { return c.make_binary(BVOp::Eq, a, b, 1); }
    Node implies(Node a, Node b) { return any(isnt(a), b); }
};

// What the standard makes of some operands, as terms: the condition under which
// it answers true, the one under which it raises, and those under which it makes
// each conversion.
struct Meaning {
    Node answer = 0;
    Node raises = 0;
    std::map<Conversion, Node> converts;
};

struct Failure {
    std::string what;
};

class CompiledProof {
public:
    // For operands of `shapes`, one each.
    CompiledProof(const brass::Function& fn, size_t firstSourceParam, std::vector<size_t> shapes, bool raw,
                  OperatorProof& proof)
        : fn_(fn), first_(firstSourceParam), shapes_(std::move(shapes)), count_(shapes_.size()), proof_(proof),
          ctx_(raw), t_{ctx_} {}

    void run(const OperatorMeaning& meaning) {
        try {
            prove(meaning);
        } catch (const Failure& f) {
            proof_.failure = f.what + " (";
            for (size_t i = 0; i < count_; ++i) {
                proof_.failure += std::string(i ? ", " : "") + OperatorWorld::shapeName(shapes_[i]);
            }
            proof_.failure += ")";
        }
    }

private:
    Meaning meaningOf(const OperatorMeaning& meaning, const std::vector<Node>& operands) {
        Node given = facts_;
        for (const Node o : operands) given = t_.all(given, OperatorWorld::isValue(ctx_, o));
        PathExplorer explorer(ctx_, given);
        Meaning out;
        out.answer = out.raises = t_.no();
        std::string failure;
        const bool all = explorer.explore([&] {
            OperatorWorld world(explorer);
            std::vector<SymValue> values;
            for (const Node o : operands) values.push_back(world.value(o));
            try {
                const bool answer = meaning(world, values);
                if (answer) out.answer = t_.any(out.answer, explorer.pathCondition());
            } catch (const OperatorWorld::Raised&) {
                out.raises = t_.any(out.raises, explorer.pathCondition());
            } catch (const PathExplorer::PathFailure& e) {
                failure = e.what();
            }
            for (const Conversion& made : world.conversions()) {
                const auto [at, added] = out.converts.emplace(made, t_.no());
                at->second = t_.any(at->second, explorer.pathCondition());
                if (added) facts_ = t_.all(facts_, OperatorWorld::conversionFacts(ctx_, made));
            }
        });
        proof_.add(explorer.stats());
        if (!failure.empty()) throw Failure{failure};
        if (!all) throw Failure{"too many paths"};
        return out;
    }

    // The operator a helper of the runtime is, or none.
    static OperatorMeaning helperMeaning(std::string_view name) {
        using V = std::vector<SymValue>;
        using runtime::RelOp;
        if (name == "bronze_loose_eq") return [](OperatorWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[1]); };
        if (name == "bronze_strict_eq") return [](OperatorWorld& w, const V& v) { return w.isStrictlyEqual(v[0], v[1]); };
        const auto rel = [](RelOp op) -> OperatorMeaning {
            return [op](OperatorWorld& w, const V& v) { return w.relational(op, v[0], v[1]); };
        };
        if (name == "bronze_rel_lt") return rel(RelOp::Less);
        if (name == "bronze_rel_gt") return rel(RelOp::Greater);
        if (name == "bronze_rel_le") return rel(RelOp::LessEqual);
        if (name == "bronze_rel_ge") return rel(RelOp::GreaterEqual);
        return {};
    }

    // The order of the BigInts at two addresses: what proveCompiledBigIntOrder
    // shows of the stub.
    Node bigIntOrder(const std::vector<Node>& addresses, Node here) {
        std::vector<Node> integers;
        for (const Node a : addresses) {
            const Node outside = t_.isnt(t_.same(ctx_.make_extract(a, 63, BRONZE_ABI_VALUE_TAG_SHIFT), ctx_.make_const(0, 16)));
            badOperand_ = t_.any(badOperand_, t_.all(here, outside));
            integers.push_back(OperatorWorld::integerOf(
                ctx_, ctx_.make_concat(ctx_.make_const(BRONZE_ABI_TAG_BIGINT, 16),
                                       ctx_.make_extract(a, BRONZE_ABI_VALUE_TAG_SHIFT - 1, 0))));
        }
        return ctx_.make_ite(OperatorWorld::integerOrder(ctx_, integers[0], integers[1]), ctx_.make_const(0xFFFFFFFF, 32),
                             ctx_.make_ite(OperatorWorld::integerOrder(ctx_, integers[1], integers[0]),
                                           ctx_.make_const(1, 32), ctx_.make_const(0, 32)));
    }

    // A call of the runtime. The operators' helpers answer what the standard
    // does, in the low byte of the register a C++ bool comes back in; the rest
    // of it is whatever it is. A helper that raises does not come back: what
    // the code would do after it is held to the same rules, which asks more
    // than is needed, but for the answer, which there is none of.
    bool modelCall(const brass::Instruction* call, const std::vector<Node>& args, Node& cond,
                   std::vector<SymStore>& stores, Node& result) {
        const Node here = t_.all(callCond_, cond);
        const std::string_view name = call->symbol();
        if (const OperatorMeaning helper = helperMeaning(name); helper && args.size() == 2) {
            const Meaning m = meaningOf(helper, args);
            for (const Node a : args) badOperand_ = t_.any(badOperand_, t_.all(here, t_.isnt(OperatorWorld::isValue(ctx_, a))));
            Node converting = t_.no();
            for (const auto& [made, when] : m.converts) {
                const Node now = t_.all(here, when);
                converting = t_.any(converting, now);
                const auto [at, added] = converted_.emplace(made, t_.no());
                at->second = t_.any(at->second, now);
            }
            callsConverting_.push_back(converting);
            raised_ = t_.any(raised_, t_.all(here, m.raises));
            const Node junk = ctx_.make_var("high_bits_" + std::to_string(junk_++), 24);
            result = ctx_.make_concat(junk, ctx_.make_zext(m.answer, 7));
            return true;
        }
        if (name.find("bigint_cmp_stub") != std::string_view::npos && args.size() == 2) {
            result = bigIntOrder(args, here);
            return true;
        }
        const brass::Module* module = fn_.parent();
        const brass::Function* callee =
            call->opcode() != brass::Opcode::patchable_call && module && !name.empty() ? module->get_function(name)
                                                                                       : nullptr;
        const bool inlined = callee && !callee->blocks().empty() &&
                             (name.find("loose_eq") != std::string_view::npos || name.find("bronze_rel_") != std::string_view::npos);
        if (!inlined || depth_ == 4 || args.size() != callee->param_count()) {
            // Not this proof's business, so it must not be reached.
            strayCall_ = t_.any(strayCall_, here);
            strayNames_ += (strayNames_.empty() ? "" : ", ") + std::string(name);
            const uint32_t w = call->type().is_void() ? 0 : type_bv_width(call->type());
            result = w ? ctx_.make_const(0, w) : UINT32_MAX;
            return true;
        }
        SymExecRegionConfig config = config_;
        config.initial_stores = stores;
        config.initial_alloca_addr = kSymAllocaRegionBase + ++depth_ * 0x100000ULL;
        const Node outer = std::exchange(callCond_, here);
        const SymExecOutput out = symbolically_execute_mir_region(ctx_, *callee, args, memory_, options_, config);
        callCond_ = outer;
        --depth_;
        require(out, "the stub");
        unfinished_ = t_.any(unfinished_, t_.all(here, t_.isnt(out.returned)));
        for (size_t i = stores.size(); i < out.stores.size(); ++i) noteStore(out.stores[i], here);
        result = out.ret_val;
        return true;
    }

    void require(const SymExecOutput& out, const char* what) {
        if (!out.supported || out.has_type_error || out.hit_truncation || !out.guard_exits.empty()) {
            throw Failure{std::string(what) + " cannot be executed symbolically: " + out.error_msg};
        }
    }

    void noteStore(const SymStore& s, Node here) {
        if (!s.is_local_alloca && !s.is_synthetic_stack_arg) outsideStore_ = t_.any(outsideStore_, t_.all(here, s.guard));
    }

    Node word(Node value, int64_t offset, uint32_t bytes = 4) {
        const Node at = ctx_.make_binary(BVOp::And, value, ctx_.make_const(BRONZE_ABI_VALUE_PAYLOAD_MASK, 64), 64);
        return read_memory_bv_offset(ctx_, memory_, {}, at, offset, bytes);
    }
    Node hasTag(Node v, uint64_t tag) {
        return t_.same(ctx_.make_extract(v, 63, BRONZE_ABI_VALUE_TAG_SHIFT), ctx_.make_const(tag, 16));
    }
    Node below(Node a, Node b) { return ctx_.make_binary(BVOp::Ult, a, b, 1); }

    Node operandFacts(Node x, Node y) {
        return t_.all(stringFacts(x, y), t_.all(textOrderFacts(x, y), bigIntFacts(x, y)));
    }

    // The order of two strings by what their headers and first units say, of
    // two that are not empty, not views and of one byte a unit (string.h): the
    // first unit decides; where it is the same and one of them is no longer,
    // the length does.
    Node textOrderFacts(Node x, Node y) {
        const Node zero = ctx_.make_const(0, 32);
        const auto clear = [&](Node w, uint32_t mask) {
            return t_.same(ctx_.make_binary(BVOp::And, w, ctx_.make_const(mask, 32), 32), zero);
        };
        const auto plain = [&](Node s) {
            return t_.all(t_.all(hasTag(s, BRONZE_ABI_TAG_STRING), clear(word(s, 0), uint32_t{BRONZE_ABI_STRING_VIEW_BIT} << 16)),
                          t_.all(clear(word(s, BRONZE_ABI_STRING_FLAGS_OFFSET), BRONZE_ABI_STRING_UTF16_BIT),
                                 t_.isnt(t_.same(word(s, BRONZE_ABI_STRING_LENGTH_OFFSET), zero))));
        };
        const Node one = ctx_.make_const(1, 32);
        const Node lx = word(x, BRONZE_ABI_STRING_LENGTH_OFFSET), ly = word(y, BRONZE_ABI_STRING_LENGTH_OFFSET);
        const Node cx = word(x, BRONZE_ABI_STRING_DATA_OFFSET, 1), cy = word(y, BRONZE_ABI_STRING_DATA_OFFSET, 1);
        const Node tx = OperatorWorld::textOf(ctx_, x), ty = OperatorWorld::textOf(ctx_, y);
        const Node xy = OperatorWorld::textOrder(ctx_, tx, ty), yx = OperatorWorld::textOrder(ctx_, ty, tx);
        const auto order = [&](Node lessXY, Node lessYX) { return t_.all(t_.same(xy, lessXY), t_.same(yx, lessYX)); };
        const Node byUnit = t_.implies(t_.isnt(t_.same(cx, cy)), order(below(cx, cy), below(cy, cx)));
        const Node byLength = t_.implies(t_.all(t_.same(cx, cy), t_.any(t_.same(lx, one), t_.same(ly, one))),
                                         order(below(lx, ly), below(ly, lx)));
        return t_.implies(t_.all(plain(x), plain(y)), t_.all(byUnit, byLength));
    }

    // Two integers are not each less than the other, and the sign of a BigInt
    // is its order with one of no limbs, which is 0n.
    Node bigIntFacts(Node x, Node y) {
        const Node zero = ctx_.make_const(0, 32);
        const auto word32 = [&](Node v, int64_t offset) { return t_.same(word(v, offset), zero); };
        const Node ix = OperatorWorld::integerOf(ctx_, x), iy = OperatorWorld::integerOf(ctx_, y);
        const Node xy = OperatorWorld::integerOrder(ctx_, ix, iy), yx = OperatorWorld::integerOrder(ctx_, iy, ix);
        const auto againstZero = [&](Node v, Node other, Node less, Node greater) {
            const Node isZero = word32(v, BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET);
            const Node positive = word32(v, BRONZE_ABI_BIGINT_NEGATIVE_OFFSET);
            return t_.implies(word32(other, BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET),
                              t_.all(t_.same(less, t_.all(t_.isnt(isZero), t_.isnt(positive))),
                                     t_.same(greater, t_.all(t_.isnt(isZero), positive))));
        };
        return t_.implies(t_.all(hasTag(x, BRONZE_ABI_TAG_BIGINT), hasTag(y, BRONZE_ABI_TAG_BIGINT)),
                          t_.all(t_.isnt(t_.all(xy, yx)), t_.all(againstZero(x, y, xy, yx), againstZero(y, x, yx, xy))));
    }

    // What the headers of two strings of one text agree on (string.h): the
    // length; the hash, once both hold one and neither is still growing; and,
    // of interned strings, the string itself.
    Node stringFacts(Node x, Node y) {
        const auto bits = [&](Node a, Node b, uint32_t mask, bool set) {
            const Node both = ctx_.make_binary(set ? BVOp::And : BVOp::Or, a, b, 32);
            const Node zero = t_.same(ctx_.make_binary(BVOp::And, both, ctx_.make_const(mask, 32), 32), ctx_.make_const(0, 32));
            return set ? t_.isnt(zero) : zero;
        };
        const Node hx = word(x, 0), hy = word(y, 0);
        const Node fx = word(x, BRONZE_ABI_STRING_FLAGS_OFFSET), fy = word(y, BRONZE_ABI_STRING_FLAGS_OFFSET);
        const Node hashed = t_.all(bits(fx, fy, BRONZE_ABI_STRING_HASHED_BIT, true),
                                   bits(hx, hy, uint32_t{BRONZE_ABI_STRING_BUILDER_BIT} << 16, false));
        const Node hashMask = ctx_.make_const(BRONZE_ABI_STRING_HASH_MASK, 32);
        const Node sameHash = t_.same(ctx_.make_binary(BVOp::And, fx, hashMask, 32), ctx_.make_binary(BVOp::And, fy, hashMask, 32));
        const Node interned = bits(hx, hy, uint32_t{BRONZE_ABI_STRING_INTERNED_BIT} << 16, true);
        const Node agree = t_.all(
            t_.same(word(x, BRONZE_ABI_STRING_LENGTH_OFFSET), word(y, BRONZE_ABI_STRING_LENGTH_OFFSET)),
            t_.all(t_.implies(hashed, sameHash), t_.implies(interned, t_.same(x, y))));
        const Node sameText = t_.same(OperatorWorld::textOf(ctx_, x), OperatorWorld::textOf(ctx_, y));
        const Node strings = t_.all(hasTag(x, BRONZE_ABI_TAG_STRING), hasTag(y, BRONZE_ABI_TAG_STRING));
        return t_.implies(t_.all(strings, sameText), agree);
    }

    void never(Node cond, const std::string& what) {
        PathExplorer solver(ctx_, t_.yes(), 200000);
        const Node bad = t_.all(facts_, cond);
        const bool ok = solver.impossible(bad);
        proof_.add(solver.stats());
        if (ok) return;
        const SolveOutcome shown = solve_nonzero(ctx_, bad, 200000);
        std::string values = shown.status == SolveOutcome::Sat ? "" : " (undecided)";
        for (const Node o : operands_) {
            if (shown.status != SolveOutcome::Sat || shown.model.size() < ctx_.vars().size()) break;
            char text[40];
            std::snprintf(text, sizeof text, " %016llx",
                          static_cast<unsigned long long>(ctx_.eval_concrete(o, shown.model)));
            values += text;
        }
        throw Failure{what + values};
    }

    void prove(const OperatorMeaning& meaning) {
        facts_ = t_.yes();
        callCond_ = t_.yes();
        strayCall_ = badOperand_ = unfinished_ = outsideStore_ = raised_ = t_.no();
        if (fn_.param_count() != first_ + count_) throw Failure{"the function's parameters are not the source's"};

        std::vector<Node>& operands = operands_;
        for (size_t i = 0; i < count_; ++i) {
            Node given = 0;
            operands.push_back(OperatorWorld::ofShape(ctx_, shapes_[i], "arg_" + std::to_string(i), given));
            facts_ = t_.all(facts_, given);
        }
        std::vector<Node> params;
        for (size_t p = 0; p < fn_.param_count(); ++p) {
            const uint32_t w = type_bv_width(fn_.param_type(p));
            if (p >= first_ && w != 64) throw Failure{"a source parameter is not a boxed value"};
            params.push_back(p >= first_ ? operands[p - first_] : ctx_.make_const(BRONZE_ABI_UNDEFINED_BITS, w));
        }

        // No stack limit, so the prologue's check passes.
        for (uint64_t b = 0; b < 8; ++b) {
            const uint64_t at = kTlsBase + BRONZE_TLS_STACK_LIMIT_OFF + b;
            const Node zero = ctx_.make_const(0, 8);
            memory_.bytes.push_back({ctx_.make_const(at, 64), zero, zero, {{}, at}});
        }

        config_.forbid_solver_rewrites = true;
        config_.model_call_with_mem = [this](const brass::Instruction* call, const std::vector<Node>& args, Node& cond,
                                             std::vector<SymStore>& stores, Node& scalar, std::vector<Node>&) {
            return modelCall(call, args, cond, stores, scalar);
        };
        const SymExecOutput out = symbolically_execute_mir_region(ctx_, fn_, params, memory_, options_, config_);
        require(out, "the function");
        for (const SymStore& s : out.stores) noteStore(s, t_.yes());

        const Meaning want = meaningOf(meaning, operands);
        for (size_t i = 0; i < count_; ++i) {
            for (size_t j = i; j < count_; ++j) facts_ = t_.all(facts_, operandFacts(operands[i], operands[j]));
        }

        never(strayCall_, "reaches a call the proof does not cover: " + strayNames_);
        never(badOperand_, "hands the runtime something that is not a value");
        never(t_.any(unfinished_, t_.isnt(out.returned)), "does not return");
        never(outsideStore_, "writes memory");
        const uint32_t w = type_bv_width(fn_.return_type());
        if (w != 64 && w != 32) throw Failure{"returns neither a value nor a boolean"};
        const Node answer = ctx_.make_ite(want.answer, ctx_.make_const(w == 64 ? BRONZE_ABI_TRUE_BITS : 1, w),
                                          ctx_.make_const(w == 64 ? BRONZE_ABI_FALSE_BITS : 0, w));
        never(ctx_.make_binary(BVOp::Xor, raised_, want.raises, 1), "raises, or does not, other than the standard for");
        never(t_.all(t_.isnt(raised_), t_.isnt(t_.same(out.ret_val, answer))), "answers other than the standard for");

        // The runtime makes a conversion exactly when the standard does: not
        // from two calls, and not skipped by an inline answer.
        Node before = t_.no();
        for (const Node when : callsConverting_) {
            never(t_.all(before, when), "converts twice for");
            before = t_.any(before, when);
        }
        for (const auto& [made, when] : want.converts) converted_.emplace(made, t_.no());
        for (const auto& [made, when] : converted_) {
            const auto w1 = want.converts.find(made);
            const Node wanted = w1 == want.converts.end() ? t_.no() : w1->second;
            never(ctx_.make_binary(BVOp::Xor, wanted, when, 1), "converts other than the standard for");
        }
    }

    const brass::Function& fn_;
    size_t first_;
    std::vector<size_t> shapes_;
    size_t count_;
    OperatorProof& proof_;
    std::vector<Node> operands_;
    BVContext ctx_;
    Terms t_;
    InitMemEnv memory_;
    EquivOptions options_;
    SymExecRegionConfig config_;
    Node facts_ = 0;
    Node callCond_ = 0;
    Node strayCall_ = 0;
    Node badOperand_ = 0;
    Node unfinished_ = 0;
    Node outsideStore_ = 0;
    std::string strayNames_;
    Node raised_ = 0;
    std::vector<Node> callsConverting_;     // when each call converts anything
    std::map<Conversion, Node> converted_;  // when the runtime makes each
    uint32_t junk_ = 0;
    uint64_t depth_ = 0;
};

}  // namespace

OperatorProof proveCompiledBigIntOrder(const brass::Function& stub, uint32_t maxLimbs) {
    OperatorProof proof;
    constexpr uint64_t kAt[2] = {0x100000, 0x200000};
    const auto prove = [&](const uint32_t (&counts)[2]) {
        BVContext ctx(false);
        Terms t{ctx};
        InitMemEnv memory;
        const auto put = [&](uint64_t at, Node value, uint32_t bytes) {
            for (uint32_t i = 0; i < bytes; ++i) {
                const Node byte = ctx.make_extract(value, i * 8 + 7, i * 8);
                memory.bytes.push_back({ctx.make_const(at + i, 64), byte, byte, {{}, at + i}});
            }
        };
        // What a BigInt is (bigint.h): its limbs from the lowest up, the
        // highest not 0, and a sign of 0 or 1, 0 for one of no limbs.
        Node facts = t.yes();
        Node negative[2];
        std::vector<Node> limbs[2];
        for (int i = 0; i < 2; ++i) {
            const std::string name(1, "ab"[i]);
            negative[i] = counts[i] ? ctx.make_var(name + "_negative", 1) : t.no();
            put(kAt[i] + BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET, ctx.make_const(counts[i], 32), 4);
            put(kAt[i] + BRONZE_ABI_BIGINT_NEGATIVE_OFFSET, ctx.make_zext(negative[i], 31), 4);
            for (uint32_t l = 0; l < maxLimbs; ++l) {
                const Node zero = ctx.make_const(0, 64);
                limbs[i].push_back(l < counts[i] ? ctx.make_var(name + std::to_string(l), 64) : zero);
                if (l < counts[i]) put(kAt[i] + BRONZE_ABI_BIGINT_LIMBS_OFFSET + 8 * l, limbs[i][l], 8);
                if (l + 1 == counts[i]) facts = t.all(facts, t.isnt(t.same(limbs[i][l], zero)));
            }
        }
        // The order of the magnitudes, from the lowest limb up: a higher limb
        // that differs overrules the ones below it.
        Node less = t.no();
        Node greater = t.no();
        for (uint32_t l = 0; l < maxLimbs; ++l) {
            const Node same = t.same(limbs[0][l], limbs[1][l]);
            less = t.any(ctx.make_binary(BVOp::Ult, limbs[0][l], limbs[1][l], 1), t.all(same, less));
            greater = t.any(ctx.make_binary(BVOp::Ult, limbs[1][l], limbs[0][l], 1), t.all(same, greater));
        }
        const Node plus = t.isnt(negative[0]);
        const Node sameSign = t.same(negative[0], negative[1]);
        const Node below = ctx.make_ite(sameSign, ctx.make_ite(plus, less, greater), negative[0]);
        const Node above = ctx.make_ite(sameSign, ctx.make_ite(plus, greater, less), plus);
        const Node want = ctx.make_ite(below, ctx.make_const(0xFFFFFFFF, 32),
                                       ctx.make_ite(above, ctx.make_const(1, 32), ctx.make_const(0, 32)));

        EquivOptions options;
        options.loop_unroll_bound = maxLimbs + 2;
        SymExecRegionConfig config;
        config.forbid_solver_rewrites = true;
        const SymExecOutput out = symbolically_execute_mir_region(
            ctx, stub, {ctx.make_const(kAt[0], 64), ctx.make_const(kAt[1], 64)}, memory, options, config);
        const std::string lengths = " (" + std::to_string(counts[0]) + " and " + std::to_string(counts[1]) + " limbs)";
        if (!out.supported || out.has_type_error || out.hit_truncation || !out.guard_exits.empty() || !out.stores.empty()) {
            proof.failure = "the order of BigInts cannot be executed symbolically: " + out.error_msg + lengths;
            return;
        }
        PathExplorer solver(ctx, t.yes(), 200000);
        const Node wrong = t.any(t.isnt(out.returned), t.isnt(t.same(out.ret_val, want)));
        if (!solver.impossible(t.all(facts, wrong))) proof.failure = "two BigInts are ordered wrong" + lengths;
        proof.add(solver.stats());
    };
    for (uint32_t a = 0; a <= maxLimbs; ++a) {
        for (uint32_t b = 0; b <= maxLimbs && proof.failure.empty(); ++b) prove({a, b});
    }
    proof.proven = proof.failure.empty();
    return proof;
}

OperatorProof proveCompiledOperator(const brass::Function& mir, size_t firstSourceParam, size_t paramCount,
                                    const OperatorMeaning& meaning, bool raw) {
    OperatorProof proof;
    std::vector<size_t> shapes(paramCount, 0);
    for (bool more = true; more && proof.failure.empty();) {
        CompiledProof(mir, firstSourceParam, shapes, raw, proof).run(meaning);
        // The next combination, as the digits of a number count up.
        more = false;
        for (size_t& s : shapes) {
            if (++s < OperatorWorld::kShapes) {
                more = true;
                break;
            }
            s = 0;
        }
    }
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace bronze::check

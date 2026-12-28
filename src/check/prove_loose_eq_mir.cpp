// The compiled `==` against the standard: prove_loose_eq.h's second proof.

#include "check/prove_loose_eq.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/mir/types.hpp>
#include <verify/mir_sym_exec.hpp>

#include <cstdio>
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
// it answers true, and those under which it converts each object.
struct Meaning {
    Node answer = 0;
    std::map<Node, Node> converts;
};

struct Failure {
    std::string what;
};

class CompiledProof {
public:
    // For operands of `shapes`, one each.
    CompiledProof(const brass::Function& fn, size_t firstSourceParam, std::vector<size_t> shapes, bool raw,
                  EqualityProof& proof)
        : fn_(fn), first_(firstSourceParam), shapes_(std::move(shapes)), count_(shapes_.size()), proof_(proof),
          ctx_(raw), t_{ctx_} {}

    void run(const EqualityMeaning& meaning) {
        try {
            prove(meaning);
        } catch (const Failure& f) {
            proof_.failure = f.what + " (";
            for (size_t i = 0; i < count_; ++i) {
                proof_.failure += std::string(i ? ", " : "") + LooseEqWorld::shapeName(shapes_[i]);
            }
            proof_.failure += ")";
        }
    }

private:
    Meaning meaningOf(const EqualityMeaning& meaning, const std::vector<Node>& operands) {
        Node given = facts_;
        for (const Node o : operands) given = t_.all(given, LooseEqWorld::isValue(ctx_, o));
        PathExplorer explorer(ctx_, given);
        Meaning out;
        out.answer = t_.no();
        std::string failure;
        const bool all = explorer.explore([&] {
            LooseEqWorld world(explorer);
            std::vector<SymValue> values;
            for (const Node o : operands) values.push_back(world.value(o));
            try {
                const bool answer = meaning(world, values);
                if (answer) out.answer = t_.any(out.answer, explorer.pathCondition());
            } catch (const PathExplorer::PathFailure& e) {
                failure = e.what();
            }
            if (world.conversions().size() > 1) failure = "two conversions on one path";
            for (const Node object : world.conversions()) {
                const auto [at, added] = out.converts.emplace(object, t_.no());
                at->second = t_.any(at->second, explorer.pathCondition());
                if (added) facts_ = t_.all(facts_, LooseEqWorld::conversionFacts(ctx_, object));
            }
        });
        proof_.add(explorer.stats());
        if (!failure.empty()) throw Failure{failure};
        if (!all) throw Failure{"too many paths"};
        return out;
    }

    // A call of the runtime. The equality helpers answer what the standard
    // does, in the low byte of the register a C++ bool comes back in; the rest
    // of it is whatever it is.
    bool modelCall(const brass::Instruction* call, const std::vector<Node>& args, Node& cond,
                   std::vector<SymStore>& stores, Node& result) {
        const Node here = t_.all(callCond_, cond);
        const std::string_view name = call->symbol();
        const bool loose = name == "bronze_loose_eq";
        if ((loose || name == "bronze_strict_eq") && args.size() == 2) {
            const Meaning m = meaningOf(
                [&](LooseEqWorld& w, const std::vector<SymValue>& v) {
                    return loose ? w.isLooselyEqual(v[0], v[1]) : w.isStrictlyEqual(v[0], v[1]);
                },
                args);
            for (const Node a : args) badOperand_ = t_.any(badOperand_, t_.all(here, t_.isnt(LooseEqWorld::isValue(ctx_, a))));
            for (const auto& [object, when] : m.converts) calls_.push_back({object, t_.all(here, when)});
            const Node junk = ctx_.make_var("high_bits_" + std::to_string(junk_++), 24);
            result = ctx_.make_concat(junk, ctx_.make_zext(m.answer, 7));
            return true;
        }
        const brass::Module* module = fn_.parent();
        const brass::Function* callee =
            call->opcode() != brass::Opcode::patchable_call && module && !name.empty() ? module->get_function(name)
                                                                                       : nullptr;
        const bool inlined = callee && !callee->blocks().empty() && name.find("loose_eq") != std::string_view::npos;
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

    Node word(Node string, int64_t offset) {
        const Node at = ctx_.make_binary(BVOp::And, string, ctx_.make_const(BRONZE_ABI_VALUE_PAYLOAD_MASK, 64), 64);
        return read_memory_bv_offset(ctx_, memory_, {}, at, offset, 4);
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
        const auto isString = [&](Node v) {
            return t_.same(ctx_.make_extract(v, 63, BRONZE_ABI_VALUE_TAG_SHIFT), ctx_.make_const(BRONZE_ABI_TAG_STRING, 16));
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
        const Node sameText = t_.same(ctx_.make_uf("text", {x}, 64), ctx_.make_uf("text", {y}, 64));
        return t_.implies(t_.all(t_.all(isString(x), isString(y)), sameText), agree);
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

    void prove(const EqualityMeaning& meaning) {
        facts_ = t_.yes();
        callCond_ = t_.yes();
        strayCall_ = badOperand_ = unfinished_ = outsideStore_ = t_.no();
        if (fn_.param_count() != first_ + count_) throw Failure{"the function's parameters are not the source's"};

        std::vector<Node>& operands = operands_;
        for (size_t i = 0; i < count_; ++i) {
            Node given = 0;
            operands.push_back(LooseEqWorld::ofShape(ctx_, shapes_[i], "arg_" + std::to_string(i), given));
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
            for (size_t j = i + 1; j < count_; ++j) facts_ = t_.all(facts_, stringFacts(operands[i], operands[j]));
        }

        never(strayCall_, "reaches a call the proof does not cover: " + strayNames_);
        never(badOperand_, "hands the runtime something that is not a value");
        never(t_.any(unfinished_, t_.isnt(out.returned)), "does not return");
        never(outsideStore_, "writes memory");
        const uint32_t w = type_bv_width(fn_.return_type());
        if (w != 64 && w != 32) throw Failure{"returns neither a value nor a boolean"};
        const Node answer = ctx_.make_ite(want.answer, ctx_.make_const(w == 64 ? BRONZE_ABI_TRUE_BITS : 1, w),
                                          ctx_.make_const(w == 64 ? BRONZE_ABI_FALSE_BITS : 0, w));
        never(t_.isnt(t_.same(out.ret_val, answer)), "answers other than the standard for");

        // The runtime converts an object exactly when the standard does: never
        // twice, and never skipped by an inline answer.
        std::map<Node, Node> converted;
        Node before = t_.no();
        for (const auto& [object, when] : calls_) {
            never(t_.all(before, when), "converts twice for");
            before = t_.any(before, when);
            const auto [at, added] = converted.emplace(object, t_.no());
            at->second = t_.any(at->second, when);
        }
        for (const Node o : operands) {
            const auto w1 = want.converts.find(o);
            const auto g1 = converted.find(o);
            const Node wanted = w1 == want.converts.end() ? t_.no() : w1->second;
            const Node got = g1 == converted.end() ? t_.no() : g1->second;
            never(ctx_.make_binary(BVOp::Xor, wanted, got, 1), "converts another object than the standard for");
        }
        for (const auto& [object, when] : converted) {
            bool isOperand = false;
            for (const Node o : operands) isOperand = isOperand || o == object;
            if (!isOperand) never(when, "converts something that is not an operand for");
        }
    }

    struct Conversion {
        Node object;
        Node when;
    };

    const brass::Function& fn_;
    size_t first_;
    std::vector<size_t> shapes_;
    size_t count_;
    EqualityProof& proof_;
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
    std::vector<Conversion> calls_;
    uint32_t junk_ = 0;
    uint64_t depth_ = 0;
};

}  // namespace

EqualityProof proveCompiledEquality(const brass::Function& mir, size_t firstSourceParam, size_t paramCount,
                                    const EqualityMeaning& meaning, bool raw) {
    EqualityProof proof;
    std::vector<size_t> shapes(paramCount, 0);
    for (bool more = true; more && proof.failure.empty();) {
        CompiledProof(mir, firstSourceParam, shapes, raw, proof).run(meaning);
        // The next combination, as the digits of a number count up.
        more = false;
        for (size_t& s : shapes) {
            if (++s < LooseEqWorld::kShapes) {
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

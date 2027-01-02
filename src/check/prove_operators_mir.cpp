// The compiled operators against the standard: prove_operators.h's second proof.

#include "check/prove_cases.h"
#include "check/prove_operators.h"
#include "check/question_form.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/mir/types.hpp>
#include <verify/mir_sym_exec.hpp>

#include <array>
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

// What the standard makes of some operands, as terms: its answer, the conditions
// under which it ends in each kind of error instead, and those under which it
// makes each conversion.
using Error = OperatorWorld::Error;
constexpr size_t kErrors = OperatorWorld::kErrors;
struct Meaning {
    Node answer = 0;
    std::array<Node, kErrors> raises{};
    Node thrown = 0;  // and what is thrown then
    std::map<Conversion, Node> converts;
};

// What a helper of the runtime is of its first `values` arguments.
struct Helper {
    OperatorMeaning meaning;
    size_t values = 2;
    bool truth = false;     // answers a C++ bool
    bool strings = false;   // takes nothing but Strings
};

struct Failure {
    std::string what;
};

class CompiledProof {
public:
    // For operands of `shapes`, one each, and conversions that end as
    // `endings` says. One of the four constants is one ending, for no operator
    // needs to be told beforehand which it is.
    static constexpr size_t kEndings = 6, kThrows = 5;
    static const char* endingName(size_t ending) {
        static constexpr const char* kNames[kEndings] = {"a Number", "a constant", "a String", "a Symbol", "a BigInt", "throws"};
        return kNames[ending];
    }
    CompiledProof(const brass::Function& fn, size_t firstSourceParam, std::vector<size_t> shapes,
                  std::vector<size_t> endings, OperatorProof& proof)
        : fn_(fn), first_(firstSourceParam), shapes_(std::move(shapes)), endings_(std::move(endings)),
          count_(shapes_.size()), proof_(proof),
          ctx_(false), t_{ctx_} {}

    // False: there is a conversion more than `endings` tells of, and nothing
    // is shown.
    bool run(const OperatorMeaning& meaning) {
        try {
            prove(meaning);
        } catch (const OperatorWorld::Unsettled&) {
            return false;
        } catch (const Failure& f) {
            proof_.failure = f.what + " (";
            for (size_t i = 0; i < count_; ++i) {
                proof_.failure += std::string(i ? ", " : "") + OperatorWorld::shapeName(shapes_[i]);
            }
            for (const size_t end : endings_) {
                proof_.failure += std::string("; converted: ") + endingName(end);
            }
            proof_.failure += ")";
        }
        return true;
    }

private:
    Meaning meaningOf(const OperatorMeaning& meaning, const std::vector<Node>& operands,
                      Node here, const std::map<Conversion, Node>& earlier = {}) {
        Node given = facts_;
        Node newFacts = t_.yes();
        for (const Node o : operands) given = t_.all(given, OperatorWorld::isValue(ctx_, o));
        PathExplorer explorer(ctx_, given);
        Meaning out;
        out.answer = ctx_.make_const(0, 64);  // where it raises: of no matter
        out.raises.fill(t_.no());
        out.thrown = ctx_.make_const(0, 64);
        std::string failure;
        bool unsettled = false;
        Node strange = t_.no();
        const bool all = explorer.explore([&] {
            // How many conversions the calls before this one made, each at most
            // once: at the end of this, a number.
            uint32_t before = 0;
            for (const auto& [made, when] : earlier) before += explorer.decide(when) ? 1 : 0;
            OperatorWorld world(explorer, before);
            world.settle(&settled_, &operands_);
            std::vector<SymValue> values;
            for (const Node o : operands) values.push_back(world.value(o));
            try {
                const Node answer = meaning(world, values).bits(ctx_);
                out.answer = ctx_.make_ite(explorer.pathChoices(), answer, out.answer);
            } catch (const OperatorWorld::Raised& e) {
                Node& raised = out.raises[static_cast<size_t>(e.error)];
                raised = t_.any(raised, explorer.pathChoices());
                out.thrown = ctx_.make_ite(explorer.pathChoices(), world.thrownValue(e).bits, out.thrown);
            } catch (const PathExplorer::PathFailure& e) {
                failure = e.what();
            } catch (const OperatorWorld::Unsettled&) {
                unsettled = true;
            } catch (const OperatorWorld::NoObject&) {
                strange = t_.any(strange, explorer.pathCondition());
            }
            for (const Node fact : world.facts()) newFacts = t_.all(newFacts, fact);
            for (const Node fact : world.contentFacts()) lateFacts_ = t_.all(lateFacts_, fact);
            for (const Conversion& made : world.conversions()) {
                const auto [at, added] = out.converts.emplace(made, t_.no());
                at->second = t_.any(at->second, explorer.pathChoices());
            }
        });
        facts_ = t_.all(facts_, newFacts);
        proof_.add(explorer.stats());
        if (unsettled) throw OperatorWorld::Unsettled{};
        strange_ = t_.any(strange_, t_.all(here, strange));
        if (!failure.empty()) throw Failure{failure};
        if (!all) throw Failure{"too many paths"};
        return out;
    }

    // The operator a helper of the runtime is, or none.
    Helper helperOf(std::string_view name, const std::vector<Node>& args) {
        using V = std::vector<SymValue>;
        using runtime::ArithOp;
        using runtime::RelOp;
        const auto truth = [](OperatorMeaning m) { return Helper{std::move(m), 2, true}; };
        if (name == "bronze_loose_eq") return truth([](OperatorWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[1]); });
        if (name == "bronze_strict_eq") return truth([](OperatorWorld& w, const V& v) { return w.isStrictlyEqual(v[0], v[1]); });
        static constexpr std::pair<std::string_view, RelOp> kRelational[] = {
            {"bronze_rel_lt", RelOp::Less},
            {"bronze_rel_gt", RelOp::Greater},
            {"bronze_rel_le", RelOp::LessEqual},
            {"bronze_rel_ge", RelOp::GreaterEqual},
        };
        for (const auto& [spelled, op] : kRelational) {
            if (name == spelled) return truth([op](OperatorWorld& w, const V& v) { return w.relational(op, v[0], v[1]); });
        }
        // A `+` on its own and each step of a chain of them. What
        // bronze_concat_begin is told of the steps to come is only room to take.
        static constexpr std::pair<std::string_view, ArithOp> kBinary[] = {
            {"bronze_dynamic_add", ArithOp::Add},       {"bronze_concat_begin", ArithOp::Add},
            {"bronze_concat_append", ArithOp::Add},     {"bronze_dynamic_sub", ArithOp::Sub},
            {"bronze_dynamic_mul", ArithOp::Mul},       {"bronze_dynamic_div", ArithOp::Div},
            {"bronze_dynamic_mod", ArithOp::Mod},       {"bronze_dynamic_pow", ArithOp::Pow},
            {"bronze_dynamic_bitand", ArithOp::BitAnd}, {"bronze_dynamic_bitor", ArithOp::BitOr},
            {"bronze_dynamic_bitxor", ArithOp::BitXor}, {"bronze_dynamic_shl", ArithOp::Shl},
            {"bronze_dynamic_shr", ArithOp::Shr},       {"bronze_dynamic_ushr", ArithOp::UShr},
        };
        for (const auto& [spelled, op] : kBinary) {
            if (name == spelled) return {[op](OperatorWorld& w, const V& v) { return w.applyBinary(op, v[0], v[1]); }};
        }
        if (name == "bronze_string_concat") {
            return {[](OperatorWorld& w, const V& v) {
                        return v[0].isString() && v[1].isString() ? w.concat(v[0], v[1]) : v[0];
                    }, 2, false, true};
        }
        if (name == "bronze_concat_end") return {[](OperatorWorld&, const V& v) { return v[0]; }, 1};
        if (name == "bronze_dynamic_neg") return {[](OperatorWorld& w, const V& v) { return w.unaryMinus(v[0]); }, 1};
        if (name == "bronze_dynamic_bitnot") return {[](OperatorWorld& w, const V& v) { return w.bitwiseNot(v[0]); }, 1};
        if (name == "bronze_to_numeric") return {[](OperatorWorld& w, const V& v) { return w.toNumeric(v[0]); }, 1};
        if (name == "bronze_numeric_step" && args.size() == 2 && ctx_.nodes()[args[1]].op == BVOp::Const) {
            const bool up = ctx_.nodes()[args[1]].imm != 0;
            return {[up](OperatorWorld& w, const V& v) { return w.update(v[0], up); }, 1};
        }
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

    // An invoke's call: what it raises, itself or in a stub, is caught, and
    // goes with the value to the landing pad.
    bool modelCall(const brass::Instruction* call, const std::vector<Node>& args, Node& cond,
                   std::vector<SymStore>& stores, Node& result) {
        if (call->opcode() != brass::Opcode::invoke) return modelPlainCall(call, args, cond, stores, result);
        const Node outerEscaped = std::exchange(escaped_, t_.any(escaped_, anyRaised()));
        const auto outer = std::exchange(raised_, {t_.no(), t_.no(), t_.no()});
        const Node outerThrown = thrown_;
        const bool modelled = modelPlainCall(call, args, cond, stores, result);
        escaped_ = outerEscaped;
        caught_ = anyRaised();
        caughtValue_ = std::exchange(thrown_, outerThrown);
        raised_ = outer;
        return modelled;
    }

    // A call of the runtime. The operators' helpers answer what the standard
    // does: a value, or a truth in the low byte of the register a C++ bool comes
    // back in, the rest of it whatever it is. A helper that raises does not come
    // back, so nothing after it is held to anything.
    bool modelPlainCall(const brass::Instruction* call, const std::vector<Node>& args, Node& cond,
                   std::vector<SymStore>& stores, Node& result) {
        const Node here = t_.all(t_.all(callCond_, cond), t_.isnt(t_.any(escaped_, anyRaised())));
        const std::string_view name = call->symbol();
        if (const Helper helper = helperOf(name, args); helper.meaning && args.size() >= helper.values) {
            const std::vector<Node> values(args.begin(), args.begin() + helper.values);
            const Meaning m = meaningOf(helper.meaning, values, here, converted_);
            for (const Node a : values) {
                const Node right = helper.strings ? hasTag(a, BRONZE_ABI_TAG_STRING) : t_.yes();
                badOperand_ = t_.any(badOperand_, t_.all(here, t_.isnt(t_.all(right, OperatorWorld::isValue(ctx_, a)))));
            }
            for (const auto& [made, when] : m.converts) {
                const auto [at, added] = converted_.emplace(made, t_.no());
                at->second = t_.any(at->second, t_.all(here, when));
            }
            Node raises = t_.no();
            for (const Node r : m.raises) raises = t_.any(raises, r);
            thrown_ = ctx_.make_ite(t_.all(here, raises), m.thrown, thrown_);
            for (size_t kind = 0; kind < kErrors; ++kind) raised_[kind] = t_.any(raised_[kind], t_.all(here, m.raises[kind]));
            result = m.answer;
            if (helper.truth) {
                const Node junk = ctx_.make_var("high_bits_" + std::to_string(junk_++), 24);
                const Node truth = t_.same(m.answer, ctx_.make_const(BRONZE_ABI_TRUE_BITS, 64));
                result = ctx_.make_concat(junk, ctx_.make_zext(truth, 7));
            }
            return true;
        }
        // Of two doubles, and one.
        if (args.size() == 2 && (name == "bronze_f64_mod" || name == "bronze_pow")) {
            std::vector<Node> facts;
            result = name == "bronze_pow" ? OperatorWorld::power(ctx_, args[0], args[1])
                                          : OperatorWorld::remainder(ctx_, args[0], args[1], facts);
            for (const Node f : facts) lateFacts_ = t_.all(lateFacts_, f);
            return true;
        }
        if (name.find("bigint_cmp_stub") != std::string_view::npos && args.size() == 2) {
            result = bigIntOrder(args, here);
            return true;
        }
        if (name == "bronze_env_create") {
            // A new record, its variables anything until they are written.
            result = ctx_.make_const((uint64_t{BRONZE_ABI_TAG_OBJECT} << BRONZE_ABI_VALUE_TAG_SHIFT) | (kNew + 0x1000 * ++records_), 64);
            return true;
        }
        const brass::Module* module = fn_.parent();
        const brass::Function* callee =
            call->opcode() != brass::Opcode::patchable_call && module && !name.empty() ? module->get_function(name)
                                                                                       : nullptr;
        const bool isSharedOperator =
            name == "__bronze_shared_add" || name == "__bronze_shared_sub" || name == "__bronze_shared_mul" ||
            name == "__bronze_shared_div" || name == "__bronze_shared_mod" ||
            name == "__bronze_shared_bitand" || name == "__bronze_shared_bitor" || name == "__bronze_shared_bitxor" ||
            name == "__bronze_shared_shl" || name == "__bronze_shared_shr" || name == "__bronze_shared_ushr" ||
            name == "__bronze_shared_rel_lt" || name == "__bronze_shared_rel_le" ||
            name == "__bronze_shared_rel_gt" || name == "__bronze_shared_rel_ge" ||
            name == "__bronze_shared_truthy" || name == "__bronze_shared_strict_eq";
        const bool inlined = callee && !callee->blocks().empty() &&
                             (name.find("loose_eq") != std::string_view::npos ||
                              name.find("bronze_rel_") != std::string_view::npos ||
                              isSharedOperator);
        if (!inlined || depth_ == 4 || args.size() != callee->param_count() || call->type() != callee->return_type()) {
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

    // The record of a function's variables is made in the thread's own memory:
    // a write there, or of where that memory goes on, is no other's to see.
    static constexpr uint64_t kNew = 0x10000, kNewEnd = 0x20000;
    bool isNew(Node address) const {
        const BVNode& n = ctx_.nodes()[address];
        const uint64_t next = kTlsBase + BRONZE_TLS_ALLOC_CURSOR_OFF;
        return n.op == BVOp::Const && ((n.imm >= kNew && n.imm < kNewEnd) || (n.imm >= next && n.imm < next + 8));
    }
    void noteStore(const SymStore& s, Node here) {
        if (!s.is_local_alloca && !s.is_synthetic_stack_arg && !isNew(s.addr)) outsideStore_ = t_.any(outsideStore_, t_.all(here, s.guard));
    }

    Node word(Node value, int64_t offset, uint32_t bytes = 4) {
        const Node at = ctx_.make_binary(BVOp::And, value, ctx_.make_const(BRONZE_ABI_VALUE_PAYLOAD_MASK, 64), 64);
        return read_memory_bv_offset(ctx_, memory_, {}, at, offset, bytes);
    }
    Node hasTag(Node v, uint64_t tag) {
        return t_.same(ctx_.make_extract(v, 63, BRONZE_ABI_VALUE_TAG_SHIFT), ctx_.make_const(tag, 16));
    }
    Node below(Node a, Node b) { return ctx_.make_binary(BVOp::Ult, a, b, 1); }

    // Every instruction the code runs: what is to be known of its result.
    void ran(SymInstEvent& e) {
        const brass::Instruction* i = e.inst;
        const auto at = i->result() ? e.vals->find(i->result()) : e.vals->end();
        if (at == e.vals->end()) return;
        if (i->opcode() == brass::Opcode::load && i->type() == brass::Type::i32() &&
            i->offset() == BRONZE_ABI_STRING_LENGTH_OFFSET) {
            // The String at that address, if one is there, is the empty one
            // when it has no length.
            const Node address = ctx_.make_extract(e.vals->at(i->operand(0)), BRONZE_ABI_VALUE_TAG_SHIFT - 1, 0);
            const Node string = ctx_.make_concat(ctx_.make_const(BRONZE_ABI_TAG_STRING, 64 - BRONZE_ABI_VALUE_TAG_SHIFT), address);
            const Node empty = t_.same(OperatorWorld::textOf(ctx_, string), OperatorWorld::emptyText(ctx_));
            lateFacts_ = t_.all(lateFacts_, t_.same(t_.same(at->second, ctx_.make_const(0, 32)), empty));
        }
        // The arithmetic of doubles and the remainders, as the standard's side
        // has them.
        using brass::Opcode;
        const bool isDouble = i->type() == brass::Type::f64();
        BVOp op{};
        switch (i->opcode()) {
            case Opcode::add: op = BVOp::FAdd; break;
            case Opcode::sub: op = BVOp::FSub; break;
            case Opcode::mul: op = BVOp::FMul; break;
            case Opcode::sdiv: op = BVOp::FDiv; break;
            case Opcode::smod: op = BVOp::SRem; break;
            case Opcode::umod: op = BVOp::URem; break;
            default: return;
        }
        if (isDouble == (op == BVOp::SRem || op == BVOp::URem)) return;
        std::vector<Node> facts;
        at->second = OperatorWorld::operation(ctx_, op, e.vals->at(i->operand(0)), e.vals->at(i->operand(1)), facts);
        for (const Node f : facts) lateFacts_ = t_.all(lateFacts_, f);
    }

    void put(uint64_t at, Node value, uint32_t bytes) {
        for (uint32_t b = 0; b < bytes; ++b) {
            const Node byte = ctx_.make_extract(value, b * 8 + 7, b * 8);
            memory_.bytes.push_back({ctx_.make_const(at + b, 64), byte, byte, {{}, at + b}});
        }
    }

    // The strings the source spells, in the order the code first reads them:
    // each an address in the thread's table of them, at the index this module's
    // key map gives. Any String may be there.
    void placeLiterals() {
        constexpr uint64_t kMap = 0x7FFD000000000000ULL;
        constexpr uint64_t kTable = 0x7FFC000000000000ULL;
        put(kTlsBase + BRONZE_TLS_KEY_HEADER_TBL_OFF, ctx_.make_const(kTable, 64), 8);
        const Node map = ctx_.make_const(kMap, 64);
        memory_.calls.push_back({"__bronze_key_map", {}, map, map});
        std::unordered_set<int64_t> seen;
        for (const auto& block : fn_.blocks()) {
            for (const brass::Instruction* i = block->head(); i; i = i->next()) {
                if (i->opcode() != brass::Opcode::load || i->operand_count() == 0) continue;
                const brass::Value* base = i->operand(0);
                const brass::Instruction* from = base && base->is_instruction() ? base->defining_instruction() : nullptr;
                if (!from || from->opcode() != brass::Opcode::func_addr || from->symbol() != "__bronze_key_map") continue;
                if (!seen.insert(i->offset()).second) continue;
                const uint64_t index = seen.size();
                const Node name = ctx_.make_var("literal_" + std::to_string(index), BRONZE_ABI_VALUE_TAG_SHIFT - 3);
                const Node address = ctx_.make_concat(name, ctx_.make_const(0, 3));
                put(kMap + static_cast<uint64_t>(i->offset()), ctx_.make_const(index, 32), 4);
                put(kTable + 8 * index, ctx_.make_zext(address, 64 - BRONZE_ABI_VALUE_TAG_SHIFT), 8);
                literals_.push_back(ctx_.make_concat(
                    ctx_.make_const(BRONZE_ABI_TAG_STRING, 64 - BRONZE_ABI_VALUE_TAG_SHIFT), address));
            }
        }
    }

    // Of two operands of one shape.
    Node operandFacts(size_t shape, Node x, Node y) {
        if (shape == OperatorWorld::kStringShape) return t_.all(stringFacts(x, y), textOrderFacts(x, y));
        return shape == OperatorWorld::kStringShape + 2 ? bigIntFacts(x, y) : t_.yes();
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
        const Node bad = t_.all(facts_, cond);
        if (impossibleByForm(ctx_, bad, proof_.stats)) return;
        PathExplorer solver(ctx_, t_.yes(), 200000);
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

    Node anyRaised() {
        Node any = t_.no();
        for (const Node r : raised_) any = t_.any(any, r);
        return any;
    }

    // `got` is a value and the answer `want` is. Asked of each way the code
    // takes on its own: where it asked the runtime, the two are often one term.
    Node answers(Node got, Node want, int depth = 8) {
        if (got == want) return t_.yes();
        const BVNode n = ctx_.nodes()[got];
        if (n.op == BVOp::Ite && depth) return ctx_.make_ite(n.a, answers(n.b, want, depth - 1), answers(n.c, want, depth - 1));
        return t_.all(OperatorWorld::isValue(ctx_, got), OperatorWorld::sameAnswer(ctx_, got, want));
    }

    Node ending(size_t kind, const std::string& name, Node& given) {
        static constexpr size_t kShape[] = {0, 0, OperatorWorld::kStringShape, OperatorWorld::kStringShape + 1, OperatorWorld::kStringShape + 2};
        if (kind != 1) return OperatorWorld::ofShape(ctx_, kShape[kind], name, given);
        static_assert(BRONZE_ABI_FALSE_BITS % 4 == 0 && BRONZE_ABI_TRUE_BITS == BRONZE_ABI_FALSE_BITS + 1 &&
                      BRONZE_ABI_NULL_BITS == BRONZE_ABI_FALSE_BITS + 2 && BRONZE_ABI_UNDEFINED_BITS == BRONZE_ABI_FALSE_BITS + 3);
        given = t_.yes();
        return ctx_.make_concat(ctx_.make_const(BRONZE_ABI_FALSE_BITS >> 2, 62), ctx_.make_var(name, 2));
    }

    void prove(const OperatorMeaning& meaning) {
        facts_ = lateFacts_ = t_.yes();
        callCond_ = t_.yes();
        strayCall_ = strange_ = badOperand_ = unfinished_ = outsideStore_ = t_.no();
        escaped_ = caught_ = t_.no();
        thrown_ = caughtValue_ = ctx_.make_const(0, 64);
        raised_.fill(t_.no());
        if (fn_.param_count() != first_ + count_) throw Failure{"the function's parameters are not the source's"};

        std::vector<Node>& operands = operands_;
        for (size_t i = 0; i < count_; ++i) {
            Node given = 0;
            operands.push_back(OperatorWorld::ofShape(ctx_, shapes_[i], "arg_" + std::to_string(i), given));
            facts_ = t_.all(facts_, given);
        }
        for (size_t k = 0; k < endings_.size(); ++k) {
            OperatorWorld::Ending end{endings_[k] == kThrows};
            Node given = t_.yes();
            if (!end.throws) end.value = ending(endings_[k], "converted_" + std::to_string(k), given);
            facts_ = t_.all(facts_, given);
            settled_.push_back(end);
        }
        std::vector<Node> params;
        for (size_t p = 0; p < fn_.param_count(); ++p) {
            const uint32_t w = type_bv_width(fn_.param_type(p));
            if (p >= first_ && w != 64) throw Failure{"a source parameter is not a boxed value"};
            params.push_back(p >= first_ ? operands[p - first_] : ctx_.make_const(BRONZE_ABI_UNDEFINED_BITS, w));
        }

        // No stack limit, so the prologue's check passes.
        put(kTlsBase + BRONZE_TLS_STACK_LIMIT_OFF, ctx_.make_const(0, 64), 8);
        // And memory to make a record of variables in.
        put(kTlsBase + BRONZE_TLS_ALLOC_CURSOR_OFF, ctx_.make_const(kNew, 64), 8);
        put(kTlsBase + BRONZE_TLS_ALLOC_LIMIT_OFF, ctx_.make_const(kNewEnd, 64), 8);
        put(kTlsBase + BRONZE_TLS_GC_CELL_HEADER_OFF, ctx_.make_const(uint64_t{1} << 32, 64), 8);

        placeLiterals();
        std::vector<Node> all = operands;
        all.insert(all.end(), literals_.begin(), literals_.end());

        config_.forbid_solver_rewrites = true;
        config_.model_call_with_mem = [this](const brass::Instruction* call, const std::vector<Node>& args, Node& cond,
                                             std::vector<SymStore>& stores, Node& scalar, std::vector<Node>&) {
            return modelCall(call, args, cond, stores, scalar);
        };
        config_.model_throw = [this](const brass::Instruction*, Node& throws, Node& thrown) {
            throws = caught_;
            thrown = caughtValue_;
        };
        config_.on_instruction = [this](SymInstEvent& e) { ran(e); };
        const SymExecOutput out = symbolically_execute_mir_region(ctx_, fn_, params, memory_, options_, config_);
        require(out, "the function");
        for (const SymStore& s : out.stores) noteStore(s, t_.yes());

        const Meaning want = meaningOf(meaning, all, t_.yes());
        never(strayCall_, "reaches a call the proof does not cover: " + strayNames_);
        never(t_.any(unfinished_, t_.isnt(t_.any(out.returned, out.thrown))), "does not return");
        never(outsideStore_, "writes memory");

        facts_ = t_.all(facts_, lateFacts_);
        never(strange_, "converts what may be an Object and is no operand");
        never(badOperand_, "hands the runtime something that is not a value");
        for (size_t i = 0; i < count_; ++i) {
            for (size_t j = i; j < count_; ++j) {
                if (shapes_[i] == shapes_[j]) facts_ = t_.all(facts_, operandFacts(shapes_[i], operands[i], operands[j]));
            }
        }
        const uint32_t w = type_bv_width(fn_.return_type());
        if (w != 64 && w != 32) throw Failure{"returns neither a value nor a boolean"};
        const Node answered =
            w == 64 ? answers(out.ret_val, want.answer)
                    : t_.same(out.ret_val, ctx_.make_zext(t_.same(want.answer, ctx_.make_const(BRONZE_ABI_TRUE_BITS, 64)), 31));
        // Out of a call, or by a `throw` of its own.
        const Node own = t_.all(out.thrown, t_.isnt(anyRaised()));
        const Node ends = t_.any(own, anyRaised());
        Node raises = t_.no();
        for (const Node r : want.raises) raises = t_.any(raises, r);
        never(ctx_.make_binary(BVOp::Xor, ends, raises, 1), "raises, or does not, other than the standard for");
        const Node thrown = ctx_.make_ite(own, out.thrown_val, thrown_);
        if (thrown != want.thrown) never(t_.all(ends, t_.isnt(t_.same(thrown, want.thrown))), "throws something else than the standard for");
        never(t_.all(t_.isnt(ends), t_.isnt(answered)), "answers other than the standard for");

        // The runtime makes a conversion exactly when the standard does, and as
        // the same one of all it makes: none twice, and none skipped by an
        // inline answer.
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
    std::vector<size_t> endings_;
    std::vector<OperatorWorld::Ending> settled_;
    size_t count_;
    OperatorProof& proof_;
    std::vector<Node> operands_;
    BVContext ctx_;
    Terms t_;
    InitMemEnv memory_;
    EquivOptions options_;
    SymExecRegionConfig config_;
    Node facts_ = 0;
    Node lateFacts_ = 0;  // more, which only the last questions need
    Node callCond_ = 0;
    Node strayCall_ = 0;
    Node badOperand_ = 0;
    Node strange_ = 0;  // something else than an operand converted as an Object
    Node unfinished_ = 0;
    Node outsideStore_ = 0;
    std::string strayNames_;
    std::array<Node, kErrors> raised_{};    // in each kind of error
    Node thrown_ = 0;                       // and what is thrown
    Node escaped_ = 0;                      // raised before the invoke that is being run
    Node caught_ = 0;                       // raised in it
    Node caughtValue_ = 0;
    std::vector<Node> literals_;
    std::map<Conversion, Node> converted_;  // when the runtime makes each
    uint32_t junk_ = 0;
    uint64_t records_ = 0;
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
                                    const OperatorMeaning& meaning) {
    static_assert(OperatorWorld::kObjectShape == OperatorWorld::kShapes - 1);
    struct Case {
        std::vector<size_t> shapes;
        std::vector<size_t> endings;
        bool more = false;  // it makes one conversion more
    };
    std::vector<Case> cases;
    size_t count = 1;
    for (size_t p = 0; p < paramCount; ++p) count *= OperatorWorld::kShapes;
    for (size_t n = 0; n < count; ++n) {
        Case one;
        for (size_t p = 0, rest = n; p < paramCount; ++p, rest /= OperatorWorld::kShapes) one.shapes.push_back(rest % OperatorWorld::kShapes);
        cases.push_back(std::move(one));
    }
    OperatorProof proof;
    // The cases come in rounds, which a trace of one does not describe.
    CaseTrace* const trace = std::exchange(caseTrace, nullptr);
    while (!cases.empty() && proof.failure.empty()) {
        proveCases(cases.size(), proof, [&](size_t i, OperatorProof& part) {
            Case& one = cases[i];
            one.more = !CompiledProof(mir, firstSourceParam, one.shapes, one.endings, part).run(meaning);
        });
        std::vector<Case> next;
        for (const Case& one : cases) {
            if (!one.more) continue;
            for (size_t end = 0; end < CompiledProof::kEndings; ++end) {
                next.push_back({one.shapes, one.endings});
                next.back().endings.push_back(end);
            }
        }
        cases = std::move(next);
    }
    caseTrace = trace;
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace bronze::check

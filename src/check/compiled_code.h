#pragma once

// What the proofs of a compiled function's machine IR share: the memory it
// reads, as terms, and the running of it, its module's stubs included.
//
// A proof says which words its code finds where, which tests of them come out
// how, and what a call of the runtime stands for.


#include "check/operator_world.h"
#include "check/prove_cases.h"
#include "check/question_form.h"
#include "check/prove_property_read.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/mir/types.hpp>
#include <verify/mir_sym_exec.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bronze::check::compiled_property {

using namespace brass::verify;
using Node = PathExplorer::Node;

// Where the executor puts the thread's block (mir_sym_exec_inst.cpp).
constexpr uint64_t kTlsBase = 0x7FFE000000000000ULL;
constexpr uint32_t kAddressBits = BRONZE_ABI_VALUE_TAG_SHIFT;
constexpr uint64_t kObjectTag = uint64_t{BRONZE_ABI_TAG_OBJECT} << kAddressBits;
constexpr uint64_t kStringTag = uint64_t{BRONZE_ABI_TAG_STRING} << kAddressBits;
constexpr uint64_t kSlotMask = 0xFFFFFFFF;

struct Failure {
    std::string what;
};

class CompiledCode {
protected:
    CompiledCode(const brass::Function& fn, size_t first, OperatorProof& proof) : fn_(fn), first_(first), proof_(proof), c_(false) {}
    virtual ~CompiledCode() = default;

    // What a call that is neither a stub's nor through a register stands for;
    // false for one the proof does not cover.
    virtual bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node& result) = 0;
    // code(env, this, argc, argv)
    virtual void entering(const std::vector<Node>& args, Node here, const std::vector<SymStore>& stores, Node& result) = 0;
    // The arguments every road to the runtime and the stubs has.
    virtual void asked(std::string_view name, const std::vector<Node>& args, Node here) = 0;

    // The word a load of `offset` past `base` finds, whether two words are
    // equal, whether one is below another: where the proof's case says it.
    virtual std::optional<Node> loaded(Node, int64_t, uint32_t) { return std::nullopt; }
    virtual std::optional<bool> equal(Node, Node) { return std::nullopt; }
    virtual std::optional<bool> under(Node, uint64_t) { return std::nullopt; }
    // The address of the module's symbol, a load there, and a sum.
    virtual void addressed(std::string_view, Node) {}
    virtual void loadedAt(std::string_view, int64_t, uint32_t, Node&) {}
    virtual void summed(Node) {}
    // Whether a word is one the code keeps a count in.
    virtual Node counts(Node) { return bit(false); }

    // -- terms ------------------------------------------------------------------
    Node bit(bool b) { return c_.make_const(b ? 1 : 0, 1); }
    Node num(uint64_t v, uint32_t width = 64) { return c_.make_const(v, width); }
    Node all(Node a, Node b) { return c_.make_binary(BVOp::And, a, b, 1); }
    Node any(Node a, Node b) { return c_.make_binary(BVOp::Or, a, b, 1); }
    Node isnt(Node a) { return c_.make_unary(BVOp::Not, a, 1); }
    Node same(Node a, Node b) { return c_.make_binary(BVOp::Eq, a, b, 1); }
    Node is(Node a, uint64_t v) { return same(a, num(v, c_.width(a))); }
    Node below(Node a, uint64_t v) { return c_.make_binary(BVOp::Ult, a, num(v, c_.width(a)), 1); }
    std::optional<uint64_t> constant(Node n) {
        const BVNode& v = c_.nodes()[n];
        return v.op == BVOp::Const ? std::optional<uint64_t>(v.imm) : std::nullopt;
    }
    // A word whose bits above `low` are known: a tagged address, or an entry's
    // slot word in a case that says its high half.
    struct Halves {
        uint64_t high;
        Node low;
        uint32_t lowBits;
    };
    std::optional<Halves> halves(Node n) {
        const BVNode v = c_.nodes()[n];
        if (v.op != BVOp::Concat || c_.width(n) != 64 || c_.nodes()[v.a].op != BVOp::Const) return std::nullopt;
        return Halves{c_.nodes()[v.a].imm, v.b, c_.width(v.b)};
    }
    Node joined(uint64_t high, const Halves& h) { return c_.make_concat(num(high, 64 - h.lowBits), h.low); }

    // `a op k` for the operations that keep a word's halves apart.
    // A word made of two halves of 32 bits, whatever they are.
    std::optional<std::pair<Node, Node>> pairOf(Node a) {
        const auto& n = c_.nodes()[a];
        if (n.op != BVOp::Concat || n.width != 64 || c_.width(n.b) != 32) return std::nullopt;
        return std::pair{n.a, n.b};
    }
    Node masked(Node a, uint64_t mask) {
        const auto h = halves(a);
        if (h && (mask & ((uint64_t{1} << h->lowBits) - 1)) == (uint64_t{1} << h->lowBits) - 1) {
            return joined(h->high & (mask >> h->lowBits), *h);
        }
        if (const auto p = pairOf(a); p && mask == kSlotMask) return c_.make_zext(p->second, 32);
        return c_.make_binary(BVOp::And, a, num(mask), 64);
    }
    Node flipped(Node a, uint64_t bits) {
        const auto h = halves(a);
        if (h && (bits & ((uint64_t{1} << h->lowBits) - 1)) == 0) return joined(h->high ^ (bits >> h->lowBits), *h);
        return c_.make_binary(BVOp::Xor, a, num(bits), 64);
    }
    Node shifted(Node a, uint64_t by) {
        const auto h = halves(a);
        if (h && by == h->lowBits) return num(h->high);
        if (const auto p = pairOf(a); p && by == 32) return c_.make_zext(p->first, 32);
        return c_.make_binary(BVOp::LShr, a, num(by), 64);
    }
    // `a + by`, one sum however many steps it is made in.
    Node plus(Node a, uint64_t by) {
        const auto& n = c_.nodes()[a];
        if (const auto k = constant(a)) return num(*k + by);
        if (n.op == BVOp::Add) {
            const Node base = n.a;
            if (const auto k = constant(n.b)) return plus(base, *k + by);
        }
        return by == 0 ? a : c_.make_binary(BVOp::Add, a, num(by), 64);
    }
    Node lower(Node a, uint64_t limit) {
        const auto h = halves(a);
        if (h && (limit & ((uint64_t{1} << h->lowBits) - 1)) == 0) return bit(h->high < limit >> h->lowBits);
        if (const auto p = pairOf(a); p && limit == uint64_t{1} << 32) return is(p->first, 0);
        return below(a, limit);
    }

    // Memory is a function of where it is read: the word `offset` past `base`.
    // Two offsets are never taken to be of one word, which leaves more
    // memories possible than there are.
    Node field(Node base, int64_t offset, uint32_t bits = 64) {
        // Of a sum with a constant, the constant is part of the offset.
        if (const auto& n = c_.nodes()[base]; n.op == BVOp::Add) {
            if (const auto k = constant(n.b)) return field(n.a, offset + static_cast<int64_t>(*k), bits);
        }
        return c_.make_uf("at_" + std::to_string(offset) + "_" + std::to_string(bits), {base}, bits);
    }
    Node element(Node base, Node index, int64_t offset, uint32_t scale, uint32_t bits) {
        if (const auto k = constant(index)) return field(plus(base, *k * scale), offset, bits);
        // A byte is loaded either way.
        if (scale == 1) return field(c_.make_binary(BVOp::Add, base, index, 64), offset, bits);
        return c_.make_uf("at_" + std::to_string(offset) + "_by" + std::to_string(scale) + "_" + std::to_string(bits),
                          {base, index}, bits);
    }
    Node elementAt(Node base, Node index, uint32_t scale) {
        return c_.make_binary(BVOp::Add, base, c_.make_binary(BVOp::Mul, index, num(scale), 64), 64);
    }
    Node tls(int64_t offset) { return field(num(kTlsBase), offset); }
    Node product(Node a, Node b) { return c_.make_uf("product", {a, b}, 64); }

    // Slot `slot` of the object at `ptr` (runtime/object.h getSlot).
    Node slotOf(Node ptr, Node slot) {
        const Node inline_ = element(ptr, slot, BRONZE_ABI_OBJ_SLOTS_OFFSET, 8, 64);
        const Node block = masked(field(ptr, BRONZE_ABI_OBJ_OVERFLOW_OFFSET), BRONZE_ABI_VALUE_PAYLOAD_MASK);
        const Node outside = element(block, slot, int64_t{BRONZE_ABI_HDR_BYTES} - int64_t{BRONZE_ABI_OBJ_OVERFLOW_SLOT} * 8, 8, 64);
        return c_.make_ite(below(slot, BRONZE_ABI_OBJ_OVERFLOW_SLOT), inline_, outside);
    }

    // Where the thread's table of named properties keeps the entry of a shape and a key.
    Node rowOfTable(Node shape, Node key) {
        const Node mul = num(BRONZE_ABI_MEGA_PROP_HASH_MUL);
        const Node hash = c_.make_zext(field(shape, BRONZE_ABI_SHAPE_MEGA_HASH_OFFSET, 32), 32);
        const Node h = product(c_.make_binary(BVOp::Xor, hash, product(key, mul), 64), mul);
        const Node index = shifted(h, 64 - BRONZE_ABI_MEGA_PROP_BITS);
        const Node row = c_.make_binary(BVOp::Add, c_.make_binary(BVOp::Shl, index, num(5), 64), num(BRONZE_TLS_MEGA_PROP_OFF), 64);
        return c_.make_binary(BVOp::Add, num(kTlsBase), row, 64);
    }

    void given(Node when, Node then) { facts_ = all(facts_, any(isnt(when), then)); }

    Node wide(Node n) { return c_.make_zext(n, 64 - c_.width(n)); }
    // The index a key is, and whether it is one: a Number that is an int32.
    Node indexOf(Node key) { return c_.make_unary(BVOp::FpToSi, key, 32); }
    Node isIndex(Node key) { return c_.make_binary(BVOp::FEq, c_.make_unary(BVOp::SiToFp, indexOf(key), 64), key, 1); }
    Node within(Node key, Node length) { return all(isIndex(key), c_.make_binary(BVOp::Ult, indexOf(key), length, 1)); }

    // Is `fn` a function whose flags word lets compiled code in (runtime/fn.h),
    // with `argc` arguments?
    Node enterable(Node fn, uint32_t argc) {
        const Node isFunction = all(below(fn, uint64_t{1} << kAddressBits),
                                    is(field(fn, 0, 32), (uint32_t{BRONZE_ABI_OBJ_FLAGS_FUNCTION} << 16) | BRONZE_ABI_TAG_OBJECT));
        const Node flags = field(fn, BRONZE_ABI_FN_FLAGS_WORD_OFFSET);
        const auto realmOf = [&](Node word) { return shifted(word, BRONZE_ABI_FN_REALM_SHIFT); };
        const auto has = [&](uint64_t flag) { return isnt(is(masked(flags, flag), 0)); };
        const Node ours = c_.make_binary(BVOp::Shl, tls(BRONZE_TLS_REALM_SLOT_OFF), num(BRONZE_ABI_FN_REALM_SHIFT), 64);
        const Node native = all(is(realmOf(flags), 0),
                                c_.make_binary(BVOp::Ule, field(fn, BRONZE_ABI_FN_ARITY_OFFSET, 32), num(argc, 32), 1));
        return all(isFunction, all(all(has(BRONZE_ABI_FN_FLAG_DIRECT_CALL), isnt(has(BRONZE_ABI_FN_FLAG_CLASS_CTOR))),
                                   c_.make_ite(has(BRONZE_ABI_FN_FLAG_NATIVE), native, same(realmOf(flags), realmOf(ours)))));
    }
    Node entered(Node code, Node env, Node self) { return c_.make_uf("entered", {code, env, self}, 64); }

    // The object `links` up the chain an entry at `shape` speaks of.
    Node holderUp(Node address, Node shape, uint32_t links) {
        Node holder = address;
        Node at = shape;
        for (uint32_t link = 0; link < links; ++link) {
            if (link > 0) at = field(holder, BRONZE_ABI_OBJ_SHAPE_OFFSET);
            holder = flipped(field(field(at, BRONZE_ABI_SHAPE_ROOT_OFFSET), BRONZE_ABI_SHAPE_PROTO_OFFSET), kObjectTag);
        }
        return holder;
    }
    // What the first proof shows of an entry at the receiver's shape: `read`,
    // the standard's read, is what its slot `word` says, of high half `depth`.
    void entryAnswers(Node receiver, Node address, Node shape, Node word, uint32_t depth, bool epochStands, Node read) {
        const auto readIs = [&](Node when, Node value) { given(when, same(read, value)); };
        const uint32_t links = depth & ~BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG;
        const bool absent = depth == BRONZE_ABI_IC_DEPTH_ABSENT_FLAG;
        if ((absent || links > 0) && !epochStands) return;
        if (absent) return readIs(bit(true), num(BRONZE_ABI_UNDEFINED_BITS));
        const Node held = slotOf(holderUp(address, shape, links), masked(word, kSlotMask));
        if (depth == links) return readIs(bit(true), held);
        readIs(is(held, BRONZE_ABI_UNDEFINED_BITS), num(BRONZE_ABI_UNDEFINED_BITS));
        // The read is a call of the getter on the receiver, which is entering
        // its code with its environment.
        const Node fn = flipped(held, kObjectTag);
        readIs(enterable(fn, 0), entered(field(fn, BRONZE_ABI_FN_CODE_OFFSET), field(fn, BRONZE_ABI_FN_ENV_OFFSET), receiver));
    }

    // -- the code -------------------------------------------------------------------
    void ran(SymInstEvent& e) {
        const brass::Instruction* i = e.inst;
        const auto operand = [&](size_t k) { return coerce_width(c_, e.vals->at(i->operand(k)), 64, false); };
        const auto stored = [&](size_t k) {
            return coerce_width(c_, e.vals->at(i->operand(k)), static_cast<uint32_t>(i->memory_type().size_in_bytes()) * 8, false);
        };
        if (i->opcode() == brass::Opcode::store) {
            written_.push_back({all(callCond_, e.cond), operand(0), i->offset(), stored(1)});
        } else if (i->opcode() == brass::Opcode::store_indexed) {
            written_.push_back({all(callCond_, e.cond), elementAt(operand(0), operand(1), i->scale()), i->offset(), stored(2)});
        } else if (i->opcode() == brass::Opcode::write_barrier) {
            barriers_.push_back({all(callCond_, e.cond), operand(0), operand(1), 8});
        }
        const auto at = i->result() ? e.vals->find(i->result()) : e.vals->end();
        if (at == e.vals->end()) return;
        using brass::Opcode;
        const uint32_t bits = type_bv_width(i->type());
        const auto answer = [&](Node one) { at->second = coerce_width(c_, one, c_.width(at->second), false); };
        switch (i->opcode()) {
            case Opcode::load: {
                const Node base = operand(0);
                const auto fixed = constant(base);
                if (fixed && *fixed >= kSymAllocaRegionBase && *fixed != kTlsBase) return;  // the frame's own
                // No stack limit, so the prologue's check passes.
                if (fixed == kTlsBase && i->offset() == BRONZE_TLS_STACK_LIMIT_OFF) {
                    at->second = num(0, bits);
                    return;
                }
                const auto said = loaded(base, i->offset(), bits);
                at->second = said ? *said : field(base, i->offset(), bits);
                // What the code wrote there itself.
                for (const Written& w : written_) {
                    if (w.base == base && w.offset == i->offset() && c_.width(w.value) == bits) {
                        at->second = c_.make_ite(w.when, w.value, at->second);
                    }
                }
                const brass::Value* from = i->operand(0);
                const brass::Instruction* def = from->is_instruction() ? from->defining_instruction() : nullptr;
                if (!def || def->opcode() != Opcode::func_addr) return;
                loadedAt(def->symbol(), i->offset(), bits, at->second);
                return;
            }
            case Opcode::load_indexed:
                at->second = element(operand(0), operand(1), i->offset(), i->scale(), bits);
                return;
            case Opcode::sub:
                if (const auto k = constant(operand(1)); k && bits == 64) at->second = plus(operand(0), 0 - *k);
                return;
            case Opcode::xor_:
                if (const auto k = constant(operand(1)); k && bits == 64) at->second = flipped(operand(0), *k);
                return;
            case Opcode::and_:
                if (const auto k = constant(operand(1)); k && bits == 64) at->second = masked(operand(0), *k);
                return;
            case Opcode::lshr:
                if (const auto k = constant(operand(1)); k && bits == 64) at->second = shifted(operand(0), *k);
                return;
            case Opcode::mul:
                if (bits == 64) at->second = product(operand(0), operand(1));
                return;
            case Opcode::add:
                if (const auto k = constant(operand(1)); k && bits == 64) at->second = plus(operand(0), *k);

                summed(at->second);
                return;
            case Opcode::func_addr:
                addressed(i->symbol(), at->second);
                return;
            case Opcode::ule: {
                const auto k = constant(operand(1));
                if (!k || *k == ~uint64_t{0} || i->operand(0)->type() == brass::Type::i32()) return;
                const auto said = under(operand(0), *k + 1);
                answer(said ? bit(*said) : lower(operand(0), *k + 1));
                return;
            }
            case Opcode::eq:
                if (const auto said = equal(operand(0), operand(1))) answer(bit(*said));
                return;
            case Opcode::ne:
                if (const auto said = equal(operand(0), operand(1))) answer(bit(!*said));
                return;
            case Opcode::ult: {
                const auto k = constant(operand(1));
                if (!k || i->operand(0)->type() == brass::Type::i32()) return;
                if (const auto said = under(operand(0), *k)) answer(bit(*said));
                else answer(lower(operand(0), *k));
                return;
            }
            default: return;
        }
    }

    bool modelCall(const brass::Instruction* call, const std::vector<Node>& args, Node& cond, std::vector<SymStore>& stores,
                   Node& result) {
        const Node here = all(callCond_, cond);
        if (call->opcode() == brass::Opcode::call_indirect) {
            if (args.size() != 5) return false;
            entering(args, here, stores, result);
            return true;
        }
        const std::string_view name = call->symbol();
        if (helper(name, args, here, result)) return true;
        const brass::Module* module = fn_.parent();
        const brass::Function* callee = module && !name.empty() ? module->get_function(name) : nullptr;
        if (!callee || callee->blocks().empty() || args.size() != callee->param_count() || depth_ == 4) {
            stray_ = any(stray_, here);
            strayNames_ += (strayNames_.empty() ? "" : ", ") + std::string(name);
            result = call->type().is_void() ? UINT32_MAX : num(0, type_bv_width(call->type()));
            return true;
        }
        asked(name, args, here);
        SymExecRegionConfig config = config_;
        config.initial_stores = stores;
        config.initial_alloca_addr = kSymAllocaRegionBase + ++depth_ * 0x100000ULL;
        const Node outer = std::exchange(callCond_, here);
        const SymExecOutput out = symbolically_execute_mir_region(c_, *callee, args, memory_, options_, config);
        callCond_ = outer;
        --depth_;
        require(out, "a stub");
        wrong_ = any(wrong_, all(here, isnt(out.returned)));
        for (size_t i = stores.size(); i < out.stores.size(); ++i) stored(out.stores[i], here);
        result = out.ret_val;
        return true;
    }
    void stored(const SymStore& s, Node here) {
        if (!s.is_local_alloca && !s.is_synthetic_stack_arg) stores_.push_back({all(here, s.guard), s.addr, s.val, s.num_bytes});
    }
    void require(const SymExecOutput& out, const char* what) {
        if (!out.supported || out.has_type_error || out.hit_truncation || !out.guard_exits.empty()) {
            throw Failure{std::string(what) + " cannot be executed symbolically: " + out.error_msg};
        }
    }

    void never(Node cond, const std::string& what) {
        cond = all(facts_, cond);
        if (constant(cond) == 0 || !asked_.insert(cond).second) return;
        // Most follow from how the tests are put together, whatever each says.
        if (impossibleByForm(c_, cond, proof_.stats)) return;
        PathExplorer solver(c_, bit(true), 200000);
        const bool ok = solver.impossible(cond);
        proof_.add(solver.stats());
        if (!ok) throw Failure{what + (solver.stats().undecided ? " (undecided)" : "")};
    }

    // Runs the function on `args`, its source parameters, and checks that it
    // returns, and that every call and store of it was seen.
    SymExecOutput execute(const std::vector<Node>& args) {
        if (fn_.param_count() != first_ + args.size()) throw Failure{"the function's parameters are not the source's"};
        std::vector<Node> params;
        for (size_t p = 0; p < first_; ++p) params.push_back(num(BRONZE_ABI_UNDEFINED_BITS, type_bv_width(fn_.param_type(p))));
        params.insert(params.end(), args.begin(), args.end());
        config_.forbid_solver_rewrites = true;
        config_.model_call_with_mem = [this](const brass::Instruction* call, const std::vector<Node>& called, Node& cond,
                                             std::vector<SymStore>& stores, Node& scalar, std::vector<Node>&) {
            return modelCall(call, called, cond, stores, scalar);
        };
        config_.value_given = [this](const brass::Instruction* load, Node base) {
            // Every load but the frame's own (ran).
            const auto fixed = constant(base);
            return load->opcode() == brass::Opcode::load_indexed || !fixed || *fixed < kSymAllocaRegionBase || *fixed == kTlsBase;
        };
        config_.on_instruction = [this](SymInstEvent& e) {
            if (caseRan && constant(e.cond) != 0) caseRan->insert(blockLabel(e.inst->parent()->parent()->name(), e.inst->parent()->name()));
            ran(e);
        };
        SymExecOutput out = symbolically_execute_mir_region(c_, fn_, params, memory_, options_, config_);
        require(out, "the function");
        for (const SymStore& s : out.stores) stored(s, bit(true));
        // The executor keeps what is written byte by byte: every byte is of a
        // store seen here.
        uint64_t bytes = 0, seen = 0;
        for (const Stored& s : stores_) bytes += s.bytes;
        for (const Written& w : written_) seen += framed(w) ? 0 : c_.width(w.value) / 8;
        if (bytes != seen) throw Failure{"writes memory in a way the proof does not see"};
        never(stray_, "reaches a call the proof does not cover: " + strayNames_);
        never(any(wrong_, isnt(out.returned)), "does not return, or asks the runtime for something else");
        return out;
    }
    struct Written {
        Node when;
        Node base;
        int64_t offset;
        Node value;
    };
    Node placeOf(const Written& w) {
        return plus(w.base, static_cast<uint64_t>(w.offset));
    }
    bool framed(const Written& w) {
        const auto k = constant(w.base);
        return k && *k >= kSymAllocaRegionBase && *k != kTlsBase;
    }

    struct Stored {
        Node when;
        Node at;
        Node value;
        uint32_t bytes;
    };


    // Every word written is one of `words`, with its value, and each of those
    // is written, whenever `when`; and none otherwise.
    struct Expected {
        Node at;
        Node value;
        const char* what;
        // Of those times, only then; none: always.
        std::optional<Node> only = std::nullopt;
    };
    void writes(Node when, const std::vector<Expected>& words) {
        std::vector<Stored> whole;
        for (const Written& w : written_) {
            if (!framed(w)) whole.push_back({w.when, placeOf(w), w.value, c_.width(w.value) / 8});
        }
        for (const Stored& s : whole) {
            // Most are a word of the list as it is written there.
            const auto places = [&](const Expected& e) { return s.bytes * 8 == c_.width(e.value); };
            const auto listed = std::find_if(words.begin(), words.end(), [&](const Expected& e) {
                return places(e) && e.at == s.at && e.value == s.value;
            });
            if (listed != words.end()) {
                never(all(s.when, isnt(all(when, listed->only.value_or(bit(true))))), "writes something the standard does not");
                continue;
            }
            Node known = s.bytes == 8 ? counts(s.at) : bit(false);
            for (const Expected& e : words) {
                if (places(e)) known = any(known, all(all(when, e.only.value_or(bit(true))), all(same(s.at, e.at), same(s.value, e.value))));
            }
            never(all(s.when, isnt(known)), "writes something the standard does not");
        }
        for (const Expected& e : words) {
            Node written = bit(false);
            bool listed = false;
            for (const Stored& s : whole) listed = listed || (s.at == e.at && s.value == e.value);
            for (const Stored& s : whole) {
                if (s.bytes * 8 != c_.width(e.value)) continue;
                if (listed && (s.at != e.at || s.value != e.value)) continue;
                written = any(written, listed ? s.when : all(s.when, all(same(s.at, e.at), same(s.value, e.value))));
            }
            never(all(all(when, e.only.value_or(bit(true))), isnt(written)), std::string("leaves out ") + e.what);
        }
    }
    // The garbage collector is told of a value that may be a young one.
    void toldOf(Node when, Node at, Node value) {
        Node told = bit(false);
        for (const Stored& b : barriers_) told = any(told, all(b.when, all(same(b.at, at), same(b.value, value))));
        never(all(when, isnt(told)), "does not tell the collector of a value it stores");
    }
    const brass::Function& fn_;
    size_t first_;
    OperatorProof& proof_;
    BVContext c_;
    InitMemEnv memory_;
    EquivOptions options_;
    SymExecRegionConfig config_;
    // Of a proof's case: no more memories than these satisfy.
    Node facts_ = bit(true);
    Node callCond_ = bit(true);
    Node wrong_ = bit(false);
    Node stray_ = bit(false);
    std::string strayNames_;
    std::vector<Written> written_;
    std::vector<Stored> barriers_;
    std::set<Node> asked_;  // what `never` has shown
    std::vector<Stored> stores_;  // what was written, but to the frame
    uint64_t depth_ = 0;
};

}  // namespace bronze::check::compiled_property

#pragma once

// What the proofs of a compiled property read and write share: what a site's
// caches can say, case by case, and the running of the code in one case.
//
// The code is run once for each thing its caches can say: which entry is the
// first at the receiver's shape, how many links up that entry's holder is and
// what it holds there, whether the epoch stands. A case fixes those words and
// the tests of them, so each run is a short one; the cases together are every
// memory there is.

#include "check/operator_world.h"
#include "check/prove_property_read.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/mir/types.hpp>
#include <verify/mir_sym_exec.hpp>

#include <algorithm>
#include <atomic>
#include <map>
#include <optional>
#include <semaphore>
#include <set>
#include <string>
#include <string_view>
#include <thread>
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
// As far up a chain as an entry is taken to be answered from.
constexpr uint32_t kWalk = 8;

struct Failure {
    std::string what;
};

// What the receiver's caches say.
struct Case {
    // The first entry at the receiver's shape: a way of the site, or the
    // thread's table's; or the table's row is of the shape but another key, or
    // nothing is of the shape, or a String has no shape to look up yet.
    enum Entry { kWay0, kTable = kWay0 + BRONZE_ABI_IC_WAYS, kOtherKey, kNothing, kNoShape };
    int entry = kNothing;
    // The high half of the entry's slot word: links up, with the flags of an
    // accessor or of a name found nowhere. None: any the proof does not list.
    std::optional<uint32_t> depth = 0;
    bool epochStands = true;
    // The packed copy of way 0: an own data property's, as it is, or of a
    // slot that holds Numbers (a write's); or anything else.
    enum Row { kRowAnswers, kRowAnswersNumbers, kRowOfAnotherShape, kRowOfAnotherKind };
    Row row = kRowOfAnotherShape;

    bool found() const { return entry <= kTable; }
    std::string name() const {
        if (row == kRowAnswers) return "the packed row answers";
        if (!found()) return "no entry";
        const std::string at = entry == kTable ? "the thread's table" : "way " + std::to_string(entry);
        const std::string says = !depth ? "says something else"
                                 : *depth == BRONZE_ABI_IC_DEPTH_ABSENT_FLAG ? "says found nowhere"
                                 : "says " + std::string(*depth & BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG ? "an accessor " : "a value ") +
                                       std::to_string(*depth & ~BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG) + " links up";
        return at + " " + says + (epochStands ? "" : ", of an older epoch");
    }
};

// `prove(i, proof)` for each of `n` cases, on the cores this process has free:
// every caller takes its helpers from one count. The first failure ends it.
template <typename Prove>
void proveCases(size_t n, ReadProof& whole, const Prove& prove) {
    static std::counting_semaphore<256> cores(std::clamp(int(std::thread::hardware_concurrency()) - 4, 1, 256));
    std::vector<ReadProof> proofs(n);
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    const auto work = [&] {
        for (size_t i; !failed && (i = next++) < n;) {
            prove(i, proofs[i]);
            if (!proofs[i].failure.empty()) failed = true;
        }
    };
    std::vector<std::thread> helpers;
    while (helpers.size() < 16 && helpers.size() + 1 < n && cores.try_acquire()) {
        helpers.emplace_back([&] {
            work();
            cores.release();
        });
    }
    work();
    for (std::thread& t : helpers) t.join();
    for (const ReadProof& p : proofs) {
        whole.add(p.stats);
        whole.answered += p.answered;
        whole.left += p.left;
        if (whole.failure.empty()) whole.failure = p.failure;
    }
    whole.proven = whole.failure.empty();
}

class CompiledAccess {
protected:
    // `ways`: how many of the site's ways are read; `keyBits`: set in the key
    // the thread's table has the site's entries under.
    CompiledAccess(const brass::Function& fn, size_t first, size_t shape, const Case& one, int ways, uint32_t keyBits,
                   OperatorProof& proof)
        : fn_(fn), first_(first), shape_(shape), object_(shape == OperatorWorld::kObjectShape), case_(one), ways_(ways),
          keyBits_(keyBits), proof_(proof), c_(false) {}
    virtual ~CompiledAccess() = default;

    // What a call that is neither a stub's nor through a register stands for;
    // false for one the proof does not cover.
    virtual bool helper(std::string_view name, const std::vector<Node>& args, Node here, Node& result) = 0;
    // code(env, this, argc, argv)
    virtual void entering(const std::vector<Node>& args, Node here, const std::vector<SymStore>& stores, Node& result) = 0;
    // The arguments every road to the runtime and the stubs has.
    virtual void asked(std::string_view name, const std::vector<Node>& args, Node here) = 0;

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
        return c_.make_uf("at_" + std::to_string(offset) + "_" + std::to_string(bits), {base}, bits);
    }
    Node element(Node base, Node index, int64_t offset, uint32_t scale, uint32_t bits) {
        return c_.make_uf("at_" + std::to_string(offset) + "_by" + std::to_string(scale) + "_" + std::to_string(bits),
                          {base, index}, bits);
    }
    Node tls(int64_t offset) { return field(num(kTlsBase), offset); }
    Node product(Node a, Node b) { return c_.make_uf("product", {a, b}, 64); }

    // -- what the caches say of the read ---------------------------------------------
    // Slot `slot` of the object at `ptr` (runtime/object.h getSlot).
    Node slotOf(Node ptr, Node slot) {
        const Node inline_ = element(ptr, slot, BRONZE_ABI_OBJ_SLOTS_OFFSET, 8, 64);
        const Node block = masked(field(ptr, BRONZE_ABI_OBJ_OVERFLOW_OFFSET), BRONZE_ABI_VALUE_PAYLOAD_MASK);
        const Node outside = element(block, slot, int64_t{BRONZE_ABI_HDR_BYTES} - int64_t{BRONZE_ABI_OBJ_OVERFLOW_SLOT} * 8, 8, 64);
        return c_.make_ite(below(slot, BRONZE_ABI_OBJ_OVERFLOW_SLOT), inline_, outside);
    }

    void given(Node when, Node then) { facts_ = all(facts_, any(isnt(when), then)); }

    // The object the case's entry says holds the property, if it speaks at all.
    Node holderOf(uint32_t links) {
        Node holder = address_;
        Node at = shapeWord_;
        for (uint32_t link = 0; link < links; ++link) {
            if (link > 0) at = field(holder, BRONZE_ABI_OBJ_SHAPE_OFFSET);
            holder = flipped(field(field(at, BRONZE_ABI_SHAPE_ROOT_OFFSET), BRONZE_ABI_SHAPE_PROTO_OFFSET), kObjectTag);
        }
        return holder;
    }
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

    // -- the code -------------------------------------------------------------------
    Node tableKey() { return c_.make_binary(BVOp::Or, c_.make_zext(runtimeKey_, 32), num(keyBits_), 64); }
    // Where the thread's table keeps the entry of the receiver's shape and the key.
    Node tableRow() {
        const Node mul = num(BRONZE_ABI_MEGA_PROP_HASH_MUL);
        const Node hash = c_.make_zext(field(shapeWord_, BRONZE_ABI_SHAPE_MEGA_HASH_OFFSET, 32), 32);
        const Node h = product(c_.make_binary(BVOp::Xor, hash, product(tableKey(), mul), 64), mul);
        const Node index = shifted(h, 64 - BRONZE_ABI_MEGA_PROP_BITS);
        const Node row = c_.make_binary(BVOp::Add, c_.make_binary(BVOp::Shl, index, num(5), 64), num(BRONZE_TLS_MEGA_PROP_OFF), 64);
        return c_.make_binary(BVOp::Add, num(kTlsBase), row, 64);
    }

    // The packed copy's slot word.
    Node rowWord() {
        const Node slot = c_.make_uf("row_slot", {receiver_}, 32);
        if (case_.row == Case::kRowAnswers) return c_.make_concat(num(0, 32), slot);
        if (case_.row == Case::kRowAnswersNumbers) return c_.make_concat(num(BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG, 32), slot);
        const Node high = c_.make_uf("row_depth", {receiver_}, 32);
        if (case_.row == Case::kRowOfAnotherKind && !rowKindSaid_) {
            rowKindSaid_ = true;
            facts_ = all(facts_, isnt(is(high, 0)));
            if (keyBits_ != 0) facts_ = all(facts_, isnt(is(high, BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG)));
        }
        return c_.make_concat(high, slot);
    }
    // The word a load of `offset` past `base` finds, where the case says it.
    std::optional<Node> loaded(Node base, int64_t offset) {
        if (!case_.found() || !entryAt_) return std::nullopt;
        if (base == *entryAt_ && offset == entryOffset_ + BRONZE_ABI_IC_SLOT_OFFSET) return word_;
        return std::nullopt;
    }
    // Whether two words are equal, where the case says it.
    std::optional<bool> equal(Node a, Node b) {
        for (int turn = 0; turn < 2; ++turn, std::swap(a, b)) {
            if (a == shapeWord_) {
                if (constant(b) == 0) return case_.entry == Case::kNoShape;
                if (!row_.empty() && b == row_.begin()->second) return case_.row != Case::kRowOfAnotherShape;
                for (int way = 0; site_ != 0 && way < ways_; ++way) {
                    if (b != field(site_, way * int64_t{BRONZE_ABI_IC_ENTRY_SIZE} + BRONZE_ABI_IC_SHAPE_OFFSET)) continue;
                    // An empty way says 0, and so does a String's shape before there is one.
                    if (case_.entry == Case::kNoShape) return std::nullopt;
                    // Of a way behind the first at the shape, nothing is said.
                    if (way > case_.entry) return std::nullopt;
                    return way == case_.entry;
                }
                if (tableAt_ != 0 && b == field(tableAt_, BRONZE_ABI_IC_SHAPE_OFFSET)) {
                    if (case_.entry < Case::kTable || case_.entry == Case::kNoShape) return std::nullopt;
                    return case_.entry != Case::kNothing;
                }
            }
            if (tableAt_ != 0 && case_.entry >= Case::kTable && b == field(tableAt_, BRONZE_ABI_MEGA_PROP_KEY_WORD * 8) &&
                a == tableKey()) {
                if (case_.entry > Case::kOtherKey) return std::nullopt;
                return case_.entry == Case::kTable;
            }
            if (case_.found() && entryAt_ && a == field(*entryAt_, entryOffset_ + BRONZE_ABI_IC_EPOCH_OFFSET) &&
                b == tls(BRONZE_TLS_PROTO_EPOCH_OFF)) {
                return case_.epochStands;
            }
        }
        return std::nullopt;
    }

    void ran(SymInstEvent& e) {
        const brass::Instruction* i = e.inst;
        const auto operand = [&](size_t k) { return coerce_width(c_, e.vals->at(i->operand(k)), 64, false); };
        if (i->opcode() == brass::Opcode::store) {
            written_.push_back({all(callCond_, e.cond), operand(0), i->offset(), e.vals->at(i->operand(1))});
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
                const auto said = bits == 64 ? loaded(base, i->offset()) : std::nullopt;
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
                if (def->symbol() == "__bronze_key_map") {
                    runtimeKey_ = at->second;
                    return;
                }
                if (!row_.empty() && i->offset() == row_.begin()->first + BRONZE_ABI_IC_HOT_SLOT_OFFSET) at->second = rowWord();
                row_[i->offset()] = at->second;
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
                // The code finds the table's row before it reads it.
                if (tableAt_ == 0 && site_ != 0 && at->second == tableRow()) {
                    tableAt_ = at->second;
                    if (case_.entry == Case::kTable) entryAt_ = tableAt_;
                }
                return;
            case Opcode::eq:
                if (const auto said = equal(operand(0), operand(1))) answer(bit(*said));
                return;
            case Opcode::ne:
                if (const auto said = equal(operand(0), operand(1))) answer(bit(!*said));
                return;
            case Opcode::ult: {
                const auto k = constant(operand(1));
                if (!k || i->operand(0)->type() == brass::Type::i32()) return;
                if (case_.row == Case::kRowOfAnotherKind && !row_.empty() && operand(0) == rowWord() && *k == uint64_t{1} << 32) {
                    answer(bit(false));
                    return;
                }
                answer(lower(operand(0), *k));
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
    // The first call that names the site says where it is.
    void siteIs(Node site) {
        if (site_ != 0) return;
        site_ = site;
        if (case_.entry < Case::kTable) entryAt_ = site_;
    }
    void stored(const SymStore& s, Node here) {
        if (!s.is_local_alloca && !s.is_synthetic_stack_arg) stores_.push_back({all(here, s.guard), s.addr, s.val, s.num_bytes});
    }
    void require(const SymExecOutput& out, const char* what) {
        if (!out.supported || out.has_type_error || out.hit_truncation || !out.guard_exits.empty()) {
            throw Failure{std::string(what) + " cannot be executed symbolically: " + out.error_msg};
        }
    }

    // `cond` with every comparison in it a truth value of its own: more can be
    // true of that than of `cond`, so where it is impossible, `cond` is.
    bool byItsForm(Node cond) {
        BVContext plain(false);
        std::map<Node, Node> seen;
        const Node form = formOf(plain, seen, cond);
        PathExplorer solver(plain, plain.make_const(1, 1), 1000);
        const bool ok = solver.impossible(form);
        if (ok) proof_.add(solver.stats());
        return ok;
    }
    // Is `n`, of any width, nothing but 0 or 1?
    bool isTruth(Node n) const {
        const auto& x = c_.nodes()[n];
        switch (x.op) {
            case BVOp::Const: return x.width <= 64 && x.imm <= 1;
            case BVOp::ZExt: return isTruth(x.a);
            case BVOp::And:
            case BVOp::Or:
            case BVOp::Xor: return x.width == 1 || (isTruth(x.a) && isTruth(x.b));
            case BVOp::Ite: return x.width == 1 || (isTruth(x.b) && isTruth(x.c));
            default: return x.width == 1;
        }
    }
    // `a == b`, the one way it is written.
    Node equality(Node a, Node b) {
        if (constant(a)) std::swap(a, b);
        while (c_.nodes()[a].op == BVOp::ZExt && constant(b) && *constant(b) >> c_.width(c_.nodes()[a].a) == 0) {
            const uint64_t k = *constant(b);
            a = c_.nodes()[a].a;
            b = num(k, c_.width(a));
        }
        if (!constant(b) && b < a) std::swap(a, b);
        return c_.make_binary(BVOp::Eq, a, b, 1);
    }
    Node formOf(BVContext& plain, std::map<Node, Node>& seen, Node n) {
        if (const auto it = seen.find(n); it != seen.end()) return it->second;
        const auto x = c_.nodes()[n];
        const auto of = [&](Node a) { return formOf(plain, seen, a); };
        const auto no = [&](Node a) { return plain.make_unary(BVOp::Not, a, 1); };
        Node form = 0;
        if (x.op == BVOp::Const) {
            form = plain.make_const(x.imm, 1);
        } else if (x.op == BVOp::ZExt) {
            form = of(x.a);
        } else if (x.op == BVOp::Not) {
            form = no(of(x.a));
        } else if (x.op == BVOp::And || x.op == BVOp::Or || x.op == BVOp::Xor) {
            form = plain.make_binary(x.op, of(x.a), of(x.b), 1);
        } else if (x.op == BVOp::Ite) {
            form = plain.make_ite(of(x.a), of(x.b), of(x.c));
        } else if (x.op == BVOp::Extract && x.width == 1 && x.extra == 0 && isTruth(x.a)) {
            form = of(x.a);
        } else if ((x.op == BVOp::Eq || x.op == BVOp::Ne) && isTruth(x.a) && isTruth(x.b)) {
            form = plain.make_binary(BVOp::Xor, of(x.a), of(x.b), 1);
            if (x.op == BVOp::Eq) form = no(form);
        } else {
            const Node atom = x.op == BVOp::Eq || x.op == BVOp::Ne ? equality(x.a, x.b) : n;
            const auto at = seen.find(~atom);
            form = at != seen.end() ? at->second : plain.make_var("t" + std::to_string(atom), 1);
            seen[~atom] = form;
            if (x.op == BVOp::Ne) form = no(form);
        }
        return seen[n] = form;
    }
    void never(Node cond, const std::string& what) {
        cond = all(facts_, cond);
        if (constant(cond) == 0 || !asked_.insert(cond).second) return;
        // Most follow from how the tests are put together, whatever each says.
        if (byItsForm(cond)) return;
        PathExplorer solver(c_, bit(true), 200000);
        const bool ok = solver.impossible(cond);
        proof_.add(solver.stats());
        if (!ok) throw Failure{what + (solver.stats().undecided ? " (undecided)" : "")};
    }

    // Runs the function on a receiver of the case, and `more` arguments.
    SymExecOutput runCode(const std::vector<Node>& more, const std::vector<uint32_t>& depths) {
        if (fn_.param_count() != first_ + 1 + more.size()) throw Failure{"the function's parameters are not the source's"};
        callCond_ = bit(true);
        wrong_ = stray_ = bit(false);
        runtimeKey_ = c_.make_var("no_key", 32);
        if (cached()) {
            address_ = flipped(receiver_, object_ ? kObjectTag : kStringTag);
            // A String is looked up at a shape of the thread's own.
            shapeWord_ = object_ ? field(address_, BRONZE_ABI_OBJ_SHAPE_OFFSET) : tls(BRONZE_TLS_STRING_IC_SHAPE_OFF);
            const Node slot = c_.make_var("slot", 32);
            if (case_.depth) {
                word_ = c_.make_concat(num(*case_.depth, 32), slot);
            } else {
                word_ = c_.make_concat(c_.make_var("depth", 32), slot);
                for (const uint32_t depth : depths) facts_ = all(facts_, isnt(is(c_.nodes()[word_].a, depth)));
            }
            entryOffset_ = case_.entry < Case::kTable ? case_.entry * int64_t{BRONZE_ABI_IC_ENTRY_SIZE} : 0;
        }
        std::vector<Node> params;
        for (size_t p = 0; p < first_; ++p) params.push_back(num(BRONZE_ABI_UNDEFINED_BITS, type_bv_width(fn_.param_type(p))));
        params.push_back(receiver_);
        params.insert(params.end(), more.begin(), more.end());
        config_.forbid_solver_rewrites = true;
        config_.model_call_with_mem = [this](const brass::Instruction* call, const std::vector<Node>& args, Node& cond,
                                             std::vector<SymStore>& stores, Node& scalar, std::vector<Node>&) {
            return modelCall(call, args, cond, stores, scalar);
        };
        config_.value_given = [this](const brass::Instruction* load, Node base) {
            // Every load but the frame's own (ran).
            const auto fixed = constant(base);
            return load->opcode() == brass::Opcode::load_indexed || !fixed || *fixed < kSymAllocaRegionBase || *fixed == kTlsBase;
        };
        config_.on_instruction = [this](SymInstEvent& e) { ran(e); };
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
        if (object_ && (row_.size() != 2 || row_.rbegin()->first - row_.begin()->first != BRONZE_ABI_IC_HOT_SLOT_OFFSET)) {
            throw Failure{"reads something else than a site's packed row"};
        }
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
    bool cached() const { return object_ || shape_ == OperatorWorld::kStringShape; }

    struct Stored {
        Node when;
        Node at;
        Node value;
        uint32_t bytes;
    };

    const brass::Function& fn_;
    size_t first_;
    size_t shape_;
    bool object_;
    Case case_;
    int ways_;
    uint32_t keyBits_;
    OperatorProof& proof_;
    BVContext c_;
    InitMemEnv memory_;
    EquivOptions options_;
    SymExecRegionConfig config_;
    Node receiver_ = 0;
    Node address_ = 0;     // of the receiver, a heap value's
    Node shapeWord_ = 0;   // the shape it is looked up at
    Node runtimeKey_ = 0;
    Node site_ = 0;
    Node tableAt_ = 0;     // the thread's table's row for the receiver
    Node word_ = 0;        // the case's entry's slot word
    std::optional<Node> entryAt_;  // that entry's address is entryOffset_ past this
    int64_t entryOffset_ = 0;
    std::map<int64_t, Node> row_;  // the words read of the site's packed row
    Node facts_ = 0;
    Node callCond_ = 0;
    Node wrong_ = 0;
    Node stray_ = 0;
    std::string strayNames_;
    std::vector<Written> written_;
    std::vector<Stored> barriers_;
    bool rowKindSaid_ = false;
    std::set<Node> asked_;  // what `never` has shown
    std::vector<Stored> stores_;  // what was written, but to the frame
    uint64_t depth_ = 0;
};
};


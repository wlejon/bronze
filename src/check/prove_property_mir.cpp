// A compiled read of a named property against the standard's:
// prove_property_read.h's second proof.
//
// The code is run once for each thing its caches can say: which entry is the
// first at the receiver's shape, how many links up that entry's holder is and
// what it holds there, whether the epoch stands. A case fixes those words and
// the tests of them, so each run is a short one; the cases together are every
// memory there is.

#include "check/prove_property_read.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/mir/types.hpp>
#include <verify/mir_sym_exec.hpp>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

namespace {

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
    // The packed copy of way 0, an own data property's.
    enum Row { kRowAnswers, kRowOfAnotherShape, kRowOfAnotherKind };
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

std::vector<uint32_t> listedDepths() {
    std::vector<uint32_t> all = {BRONZE_ABI_IC_DEPTH_ABSENT_FLAG};
    for (uint32_t links = 0; links <= kWalk; ++links) {
        all.push_back(links);
        all.push_back(links | BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG);
    }
    return all;
}

std::vector<Case> casesOf(size_t shape) {
    if (shape != OperatorWorld::kObjectShape && shape != OperatorWorld::kStringShape) return {Case{}};
    const bool object = shape == OperatorWorld::kObjectShape;
    std::vector<Case> all;
    if (object) all.push_back({.row = Case::kRowAnswers});
    else all.push_back({.entry = Case::kNoShape});
    for (const Case::Row row : {Case::kRowOfAnotherShape, Case::kRowOfAnotherKind}) {
        // A String is no receiver of the packed row's.
        if (!object && row == Case::kRowOfAnotherKind) break;
        for (const int none : {Case::kNothing, Case::kOtherKey}) all.push_back({.entry = none, .row = row});
        for (int entry = Case::kWay0; entry <= Case::kTable; ++entry) {
            for (const bool stands : {true, false}) {
                for (const uint32_t depth : listedDepths()) {
                    // What a String has itself no entry says.
                    if (!object && (depth & ~BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG) == 0) continue;
                    all.push_back({entry, depth, stands, row});
                }
                all.push_back({entry, std::nullopt, stands, row});
            }
        }
    }
    return all;
}

class CompiledRead {
public:
    CompiledRead(const brass::Function& fn, size_t first, size_t shape, const Case& one, ReadKey key, ReadProof& proof)
        : fn_(fn), first_(first), shape_(shape), object_(shape == OperatorWorld::kObjectShape), case_(one), key_(key),
          proof_(proof), c_(false) {}

    void run() {
        try {
            prove();
        } catch (const Failure& f) {
            proof_.failure = f.what + " (" + OperatorWorld::shapeName(shape_) + ", " + case_.name() + ")";
        }
    }

private:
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
    Node masked(Node a, uint64_t mask) {
        const auto h = halves(a);
        if (h && (mask & ((uint64_t{1} << h->lowBits) - 1)) == (uint64_t{1} << h->lowBits) - 1) {
            return joined(h->high & (mask >> h->lowBits), *h);
        }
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
        return c_.make_binary(BVOp::LShr, a, num(by), 64);
    }
    Node lower(Node a, uint64_t limit) {
        const auto h = halves(a);
        if (h && (limit & ((uint64_t{1} << h->lowBits) - 1)) == 0) return bit(h->high < limit >> h->lowBits);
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
    void readIs(Node when, Node value) { given(when, same(read_, value)); }

    // What the first proof shows of the case's entry: the read answers as it says.
    void entrySays() {
        if (!case_.found() || !case_.depth) return;
        const uint32_t links = *case_.depth & ~BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG;
        const bool absent = *case_.depth == BRONZE_ABI_IC_DEPTH_ABSENT_FLAG;
        if ((absent || links > 0) && !case_.epochStands) return;
        if (absent) return readIs(bit(true), num(BRONZE_ABI_UNDEFINED_BITS));
        Node holder = address_;
        Node at = shapeWord_;
        for (uint32_t link = 0; link < links; ++link) {
            if (link > 0) at = field(holder, BRONZE_ABI_OBJ_SHAPE_OFFSET);
            holder = flipped(field(field(at, BRONZE_ABI_SHAPE_ROOT_OFFSET), BRONZE_ABI_SHAPE_PROTO_OFFSET), kObjectTag);
        }
        const Node held = slotOf(holder, masked(word_, kSlotMask));
        if (*case_.depth == links) return readIs(bit(true), held);
        readIs(is(held, BRONZE_ABI_UNDEFINED_BITS), num(BRONZE_ABI_UNDEFINED_BITS));
        getterSays(held);
    }

    // The read is a call of the getter `held` on the receiver. A function
    // whose flags word lets compiled code in (runtime/fn.h) is called by
    // entering its code with its environment.
    void getterSays(Node held) {
        const Node fn = flipped(held, kObjectTag);
        const Node isFunction = all(below(fn, uint64_t{1} << kAddressBits),
                                    is(field(fn, 0, 32), (uint32_t{BRONZE_ABI_OBJ_FLAGS_FUNCTION} << 16) | BRONZE_ABI_TAG_OBJECT));
        const Node flags = field(fn, BRONZE_ABI_FN_FLAGS_WORD_OFFSET);
        const auto realmOf = [&](Node word) { return shifted(word, BRONZE_ABI_FN_REALM_SHIFT); };
        const auto has = [&](uint64_t flag) { return isnt(is(masked(flags, flag), 0)); };
        const Node ours = c_.make_binary(BVOp::Shl, tls(BRONZE_TLS_REALM_SLOT_OFF), num(BRONZE_ABI_FN_REALM_SHIFT), 64);
        const Node native = all(is(realmOf(flags), 0), is(field(fn, BRONZE_ABI_FN_ARITY_OFFSET, 32), 0));
        const Node enterable = all(all(has(BRONZE_ABI_FN_FLAG_DIRECT_CALL), isnt(has(BRONZE_ABI_FN_FLAG_CLASS_CTOR))),
                                   c_.make_ite(has(BRONZE_ABI_FN_FLAG_NATIVE), native, same(realmOf(flags), realmOf(ours))));
        readIs(all(isFunction, enterable),
               entered(field(fn, BRONZE_ABI_FN_CODE_OFFSET), field(fn, BRONZE_ABI_FN_ENV_OFFSET), receiver_));
    }
    Node entered(Node code, Node env, Node self) { return c_.make_uf("entered", {code, env, self}, 64); }

    // `length` of an Array, of a String and of a typed array whose prototypes
    // are as they were made is the count their headers hold.
    void lengthSays() {
        const auto number = [&](int64_t offset) {
            return c_.make_unary(BVOp::SiToFp, c_.make_zext(field(address_, offset, 32), 32), 64);
        };
        if (!object_) return readIs(bit(true), number(BRONZE_ABI_STRING_LENGTH_OFFSET));
        const Node header = field(address_, 0, 32);
        readIs(is(header, (uint32_t{BRONZE_ABI_OBJ_FLAGS_ARRAY} << 16) | BRONZE_ABI_TAG_OBJECT), number(BRONZE_ABI_ARRAY_LENGTH_OFFSET));
        const Node latch = tls(BRONZE_TLS_TA_LENGTH_TBL_OFF);
        const Node kind = c_.make_zext(field(address_, BRONZE_ABI_TA_KIND_OFFSET, 32), 32);
        const Node of = c_.make_binary(BVOp::Add, latch, c_.make_binary(BVOp::Shl, kind, num(3), 64), 64);
        const Node pristine = all(same(shapeWord_, field(of, BRONZE_ABI_TA_LENGTH_TBL_SHAPES_OFFSET)),
                                  same(field(latch, BRONZE_ABI_TA_LENGTH_TBL_EPOCH_OFFSET), tls(BRONZE_TLS_PROTO_EPOCH_OFF)));
        readIs(all(is(header, (uint32_t{BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY} << 16) | BRONZE_ABI_TAG_OBJECT), pristine),
               number(BRONZE_ABI_TA_LENGTH_OFFSET));
    }

    // -- the code -------------------------------------------------------------------
    // Where the thread's table keeps the entry of the receiver's shape and the key.
    Node tableRow() {
        const Node mul = num(BRONZE_ABI_MEGA_PROP_HASH_MUL);
        const Node hash = c_.make_zext(field(shapeWord_, BRONZE_ABI_SHAPE_MEGA_HASH_OFFSET, 32), 32);
        const Node h = product(c_.make_binary(BVOp::Xor, hash, product(c_.make_zext(runtimeKey_, 32), mul), 64), mul);
        const Node index = shifted(h, 64 - BRONZE_ABI_MEGA_PROP_BITS);
        const Node row = c_.make_binary(BVOp::Add, c_.make_binary(BVOp::Shl, index, num(5), 64), num(BRONZE_TLS_MEGA_PROP_OFF), 64);
        return c_.make_binary(BVOp::Add, num(kTlsBase), row, 64);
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
                for (int way = 0; site_ != 0 && way < BRONZE_ABI_IC_WAYS; ++way) {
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
                a == c_.make_zext(runtimeKey_, 32)) {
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
        const auto at = i->result() ? e.vals->find(i->result()) : e.vals->end();
        if (at == e.vals->end()) return;
        const auto operand = [&](size_t k) { return coerce_width(c_, e.vals->at(i->operand(k)), 64, false); };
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
                const brass::Value* from = i->operand(0);
                const brass::Instruction* def = from->is_instruction() ? from->defining_instruction() : nullptr;
                if (!def || def->opcode() != Opcode::func_addr) return;
                if (def->symbol() == "__bronze_key_map") runtimeKey_ = at->second;
                else row_[i->offset()] = at->second;
                return;
            }
            case Opcode::load_indexed:
                at->second = element(operand(0), operand(1), i->offset(), i->scale(), bits);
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
                const bool packed = row_.size() == 2 && operand(0) == row_.rbegin()->second;
                if (packed && *k == uint64_t{1} << 32 && case_.row != Case::kRowOfAnotherShape) {
                    answer(bit(case_.row == Case::kRowAnswers));
                } else {
                    answer(lower(operand(0), *k));
                }
                return;
            }
            default: return;
        }
    }

    bool modelCall(const brass::Instruction* call, const std::vector<Node>& args, Node& cond, std::vector<SymStore>& stores,
                   Node& result) {
        const Node here = all(callCond_, cond);
        if (call->opcode() == brass::Opcode::call_indirect) {
            // code(env, this, argc, argv)
            if (args.size() != 5) return false;
            result = entered(args[0], args[1], args[2]);
            wrong_ = any(wrong_, all(here, isnt(all(is(args[3], 0), is(args[4], 0)))));
            return true;
        }
        const std::string_view name = call->symbol();
        const brass::Module* module = fn_.parent();
        const brass::Function* callee = module && !name.empty() ? module->get_function(name) : nullptr;
        const bool stub = callee && !callee->blocks().empty() && args.size() == callee->param_count();
        if ((name == "bronze_prop_get" || stub) && args.size() == 3) {
            // The object, the key and the site, whichever answers.
            if (site_ == 0) {
                site_ = args[2];
                if (case_.entry < Case::kTable) entryAt_ = site_;
            }
            wrong_ = any(wrong_, all(here, isnt(all(same(args[0], receiver_),
                                                    all(same(args[1], runtimeKey_), same(args[2], site_))))));
        }
        if (name == "bronze_prop_get") {
            result = read_;
            return true;
        }
        if (!stub || depth_ == 4) {
            stray_ = any(stray_, here);
            strayNames_ += (strayNames_.empty() ? "" : ", ") + std::string(name);
            result = call->type().is_void() ? UINT32_MAX : num(0, type_bv_width(call->type()));
            return true;
        }
        SymExecRegionConfig config = config_;
        config.initial_stores = stores;
        config.initial_alloca_addr = kSymAllocaRegionBase + ++depth_ * 0x100000ULL;
        const Node outer = std::exchange(callCond_, here);
        const SymExecOutput out = symbolically_execute_mir_region(c_, *callee, args, memory_, options_, config);
        callCond_ = outer;
        --depth_;
        require(out, "the stub");
        wrong_ = any(wrong_, all(here, isnt(out.returned)));
        for (size_t i = stores.size(); i < out.stores.size(); ++i) noteStore(out.stores[i], here);
        result = out.ret_val;
        return true;
    }
    void noteStore(const SymStore& s, Node here) {
        if (!s.is_local_alloca && !s.is_synthetic_stack_arg) wrong_ = any(wrong_, all(here, s.guard));
    }
    void require(const SymExecOutput& out, const char* what) {
        if (!out.supported || out.has_type_error || out.hit_truncation || !out.guard_exits.empty()) {
            throw Failure{std::string(what) + " cannot be executed symbolically: " + out.error_msg};
        }
    }

    void never(Node cond, const std::string& what) {
        cond = all(facts_, cond);
        if (constant(cond) == 0) return;
        PathExplorer solver(c_, bit(true), 200000);
        const bool ok = solver.impossible(cond);
        proof_.add(solver.stats());
        if (!ok) throw Failure{what + (solver.stats().undecided ? " (undecided)" : "")};
    }

    void prove() {
        if (fn_.param_count() != first_ + 1) throw Failure{"the function's parameters are not the source's"};
        if (type_bv_width(fn_.return_type()) != 64) throw Failure{"does not return a value"};
        facts_ = callCond_ = bit(true);
        wrong_ = stray_ = bit(false);
        receiver_ = OperatorWorld::ofShape(c_, shape_, "receiver", facts_);
        read_ = c_.make_var("read", 64);
        runtimeKey_ = c_.make_var("no_key", 32);
        const bool cached = object_ || shape_ == OperatorWorld::kStringShape;
        if (cached) {
            address_ = flipped(receiver_, object_ ? kObjectTag : kStringTag);
            // A String is looked up at a shape of the thread's own.
            shapeWord_ = object_ ? field(address_, BRONZE_ABI_OBJ_SHAPE_OFFSET) : tls(BRONZE_TLS_STRING_IC_SHAPE_OFF);
            const Node slot = c_.make_var("slot", 32);
            if (case_.depth) {
                word_ = c_.make_concat(num(*case_.depth, 32), slot);
            } else {
                word_ = c_.make_concat(c_.make_var("depth", 32), slot);
                for (const uint32_t depth : listedDepths()) facts_ = all(facts_, isnt(is(c_.nodes()[word_].a, depth)));
            }
            entryOffset_ = case_.entry < Case::kTable ? case_.entry * int64_t{BRONZE_ABI_IC_ENTRY_SIZE} : 0;
        }
        std::vector<Node> params;
        for (size_t p = 0; p < first_; ++p) params.push_back(num(BRONZE_ABI_UNDEFINED_BITS, type_bv_width(fn_.param_type(p))));
        params.push_back(receiver_);
        config_.forbid_solver_rewrites = true;
        config_.model_call_with_mem = [this](const brass::Instruction* call, const std::vector<Node>& args, Node& cond,
                                             std::vector<SymStore>& stores, Node& scalar, std::vector<Node>&) {
            return modelCall(call, args, cond, stores, scalar);
        };
        config_.on_instruction = [this](SymInstEvent& e) { ran(e); };
        const SymExecOutput out = symbolically_execute_mir_region(c_, fn_, params, memory_, options_, config_);
        require(out, "the function");
        for (const SymStore& s : out.stores) noteStore(s, bit(true));
        never(stray_, "reaches a call the proof does not cover: " + strayNames_);
        never(any(wrong_, isnt(out.returned)), "writes memory, does not return, or asks for some other read");

        if (cached) {
            if (object_ && (row_.size() != 2 || row_.rbegin()->first - row_.begin()->first != BRONZE_ABI_IC_HOT_SLOT_OFFSET)) {
                throw Failure{"reads something else than a site's packed row"};
            }
            // `length` of an Array or a String is no entry's.
            if (key_ == ReadKey::Length) lengthSays();
            if (case_.row == Case::kRowAnswers) readIs(bit(true), slotOf(address_, row_.rbegin()->second));
            else entrySays();
        }
        never(isnt(same(out.ret_val, read_)), "answers other than the standard");
        if (out.ret_val != read_) ++proof_.answered;
    }

    const brass::Function& fn_;
    size_t first_;
    size_t shape_;
    bool object_;
    Case case_;
    ReadKey key_;
    ReadProof& proof_;
    BVContext c_;
    InitMemEnv memory_;
    EquivOptions options_;
    SymExecRegionConfig config_;
    Node receiver_ = 0;
    Node address_ = 0;     // of the receiver, a heap value's
    Node shapeWord_ = 0;   // the shape it is looked up at
    Node read_ = 0;        // what the standard's read of the receiver is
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
    uint64_t depth_ = 0;
};

}  // namespace

ReadProof proveCompiledRead(const brass::Function& mir, size_t firstSourceParam, ReadKey key) {
    ReadProof proof;
    for (size_t shape = 0; shape < OperatorWorld::kShapes; ++shape) {
        for (const Case& one : casesOf(shape)) {
            CompiledRead(mir, firstSourceParam, shape, one, key, proof).run();
            if (!proof.failure.empty()) return proof;
        }
    }
    proof.proven = true;
    return proof;
}

}  // namespace bronze::check

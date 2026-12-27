// Shared operations: in a lazily lowered module that keeps type evidence (a
// program's first tiers), an operation's inline path with everything it
// records is lowered ONCE per module, into a function the operation's sites
// call with their numbers. Most bodies of a program run once or a few times:
// what they pay is building, compiling to bytecode and holding their MIR,
// where a named read inline is some seventy instructions and its call four.
// The evidence is the same words, written by the same lowering, so tier 2,
// which starts from the IL, builds the code it did.

#include "il_abi.h"
#include "il_call_entry.h"
#include "il_lowering.h"
#include "il_lowering_dynamic.h"

#include <initializer_list>
#include <iterator>

namespace il2mir {

namespace {

constexpr uint32_t arms(std::initializer_list<uint32_t> list) {
    uint32_t mask = 0;
    for (const uint32_t arm : list) mask |= 1u << arm;
    return mask;
}

// What a site gives after the operands and its slow site's number.
enum : uint32_t {
    kCache = 1,  // an inline cache's number and a key constant's
    kCell = 2,   // an element cell's number
    kMode = 4,   // a write's mode
    kArgs = 8,   // staged arguments and their count
};

// One operation: its function's name, its operands (each an i64), what else
// its sites give (the flags above, in their order, each an i32 but the
// staged arguments' address), and the words of its slow site it writes (word
// 0 is the slow arm's). `build_shared_body` checks the last.
struct SharedSpec {
    const char* name;
    uint32_t operands;
    uint32_t takes;
    uint32_t armed;
    Type result = Type::i64();
};

const SharedSpec& spec_of(SharedOp op) {
    static const uint32_t kNamed = arms({0, kShapeTurnArm});
    static const uint32_t kArith =
        arms({0, kArithArmNumbers, kArithArmDouble0, kArithArmDouble1, kArithArmResultDouble});
    static const uint32_t kElem =
        arms({0, kElemArmArray, kElemArmView, kElemArmMiss, kElemArmKindBit0, kElemArmKindBit1, kElemArmKindBit2});
    static const SharedSpec specs[] = {
        {"__bronze_shared_prop_get", 1, kCache, kNamed},
        {"__bronze_shared_length_get", 1, kCache, kNamed | arms({kLengthArmArray, kLengthArmString, kLengthArmView})},
        {"__bronze_shared_prop_set", 2, kCache | kMode, kNamed, Type::void_type()},
        {"__bronze_shared_elem_get", 2, kCell, kElem},
        {"__bronze_shared_elem_set", 3, kMode, kElem | arms({kElemArmGrow}), Type::void_type()},
        {"__bronze_shared_add", 2, 0, kArith},
        {"__bronze_shared_sub", 2, 0, kArith},
        {"__bronze_shared_mul", 2, 0, kArith},
        {"__bronze_shared_div", 2, 0, kArith},
        {"__bronze_shared_truthy", 1, 0, arms({0, 1, 2, 3, 4}), Type::i32()},
        {"__bronze_shared_strict_eq", 2, 0, arms({0, 1, 2, 3, 4, 5, 6}), Type::i32()},
        {"__bronze_shared_call", 2, kArgs, kNamed},
        {"__bronze_shared_method_call", 1, kCache | kArgs, kNamed},
        {"__bronze_shared_construct", 1, kArgs, kNamed | arms({kAllocCountArm, kAllocTenuredArm})},
        // The literal's number, its inline slots (0 for the default root) and
        // its positions of double slots; the arguments are its values and
        // then its key constants, two to a word.
        {"__bronze_shared_object_literal", 3, kArgs, arms({kAllocCountArm, kAllocTenuredArm})},
    };
    static_assert(std::size(specs) == static_cast<size_t>(SharedOp::Count));
    return specs[static_cast<size_t>(op)];
}

Value* inline_arith(PropertyLoweringHelper& prop, Builder& b, BronzeOp op, Value* lhs, Value* rhs) {
    return lower_dynamic_arith(prop, b, op, lhs, rhs,
                               op == BronzeOp::Add   ? "bronze_dynamic_add"
                               : op == BronzeOp::Sub ? "bronze_dynamic_sub"
                               : op == BronzeOp::Mul ? "bronze_dynamic_mul"
                                                     : "bronze_dynamic_div");
}

}  // namespace

Value* IlLowering::dynamic_arith(Builder& b, BronzeOp op, Value* lhs, Value* rhs) {
    const SharedOp shared = op == BronzeOp::Add   ? SharedOp::Add
                            : op == BronzeOp::Sub ? SharedOp::Sub
                            : op == BronzeOp::Mul ? SharedOp::Mul
                                                  : SharedOp::Div;
    if (Value* called = call_shared(b, shared, {lhs, rhs})) return called;
    return inline_arith(prop_lowering_, b, op, lhs, rhs);
}

Value* IlLowering::elem_get(Builder& b, Value* obj, Value* index) {
    if (shares_operations()) {
        if (Value* called = call_shared(b, SharedOp::ElemGet, {obj, boxed_elem_key(b, index)})) return called;
    }
    return prop_lowering_.lower_elem_get(b, obj, index);
}

void IlLowering::elem_set(Builder& b, Value* obj, Value* index, Value* val, uint32_t mode) {
    if (shares_operations() && mode < kDefineWriteMode) {
        if (call_shared(b, SharedOp::ElemSet, {obj, boxed_elem_key(b, index), val}, {.mode = mode})) return;
    }
    prop_lowering_.lower_elem_set(b, obj, index, val, mode);
}

Value* IlLowering::dynamic_strict_eq(Builder& b, Value* lhs, Value* rhs) {
    // Against such a constant it is one compare.
    if (!is_bits_identity_constant(lhs) && !is_bits_identity_constant(rhs)) {
        if (Value* called = call_shared(b, SharedOp::StrictEq, {lhs, rhs})) return called;
    }
    return lower_dynamic_strict_eq(b, lhs, rhs, &prop_lowering_);
}

bool IlLowering::shares_operations() const {
    return options_.lazy_bodies && options_.cache_evidence && !options_.companion && !options_.skip_module_stubs;
}

void IlLowering::declare_shared_ops(Module& mod) {
    if (!shares_operations()) return;
    for (size_t i = 0; i < static_cast<size_t>(SharedOp::Count); ++i) {
        const SharedSpec& spec = spec_of(static_cast<SharedOp>(i));
        std::vector<Type> params(spec.operands, Type::i64());
        const uint32_t numbers = 1 + ((spec.takes & kCache) ? 2 : 0) + ((spec.takes & kCell) ? 1 : 0) +
                                 ((spec.takes & kMode) ? 1 : 0);
        params.insert(params.end(), numbers, Type::i32());
        if (spec.takes & kArgs) params.insert(params.end(), {Type::ptr(), Type::i32()});
        Function* fn = mod.create_function(module_sym(spec.name), spec.result,
                                           Span<const Type>(params.data(), params.size()));
        fn->set_allow_tail_calls(true);
        fn->mark_lazy();
        LazyBody lazy;
        lazy.shared = static_cast<SharedOp>(i);
        lazy_bodies_.emplace(fn, std::move(lazy));
    }
}

Value* IlLowering::call_shared(Builder& b, SharedOp op, std::initializer_list<Value*> operands,
                               const SharedArgs& given) {
    if (!shares_operations() || prop_lowering_.cold_code() || prop_lowering_.shared_site() ||
        !prop_lowering_.evidence_marked()) {
        return nullptr;
    }
    const SharedSpec& spec = spec_of(op);
    const uint32_t site = prop_lowering_.slow_site();
    uint32_t cell = 0;
    if ((spec.takes & kCache) && (given.ic_index >= prop_lowering_.ic_site_count() ||
                                  given.key_index == PropertyLoweringHelper::kNoKey)) {
        return nullptr;
    }
    if ((spec.takes & kCell) && !prop_lowering_.elem_cell_number(cell)) return nullptr;
    for (uint32_t arm = 0; arm < kSlowSiteArms; ++arm) {
        if (((spec.armed >> arm) & 1u) && options_.slow_armed) options_.slow_armed->mark(site + arm);
    }
    std::vector<Value*> args(operands);
    const auto number = [&](uint32_t n) { args.push_back(b.build_iconst_i32(static_cast<int32_t>(n))); };
    number(site);
    if (spec.takes & kCache) {
        number(given.ic_index);
        number(given.key_index);
    }
    if (spec.takes & kCell) number(cell);
    if (spec.takes & kMode) number(given.mode);
    if (spec.takes & kArgs) {
        args.push_back(given.args.argv);
        number(given.args.argc);
    }
    Value* result = b.build_call(module_sym(spec.name), spec.result, Span<Value* const>(args.data(), args.size()));
    return spec.result.is_void() ? args[0] : result;
}

bool IlLowering::build_shared_body(Function& fn, SharedOp op) {
    const SharedSpec& spec = spec_of(op);
    prop_lowering_.set_cold_code(false);
    in_protected_block_ = false;
    current_module_delta_ = nullptr;
    current_module_env_addr_ = nullptr;
    current_module_env_block_ = nullptr;
    argv_block_ = nullptr;
    argv_block_words_ = 0;

    Builder b(*fn.parent());
    b.set_function(&fn);
    BasicBlock* entry = b.append_block("entry");
    std::vector<Value*> params;
    for (const Type& t : fn.param_types()) params.push_back(b.add_block_param(entry, t));
    b.position_at_end(entry);

    // The sites' addresses from their numbers, as a body has them as offsets.
    size_t next = spec.operands;
    const auto at = [&](Value* base, int64_t offset, Value* number, int64_t bytes) {
        return b.build_add(b.build_add(base, b.build_iconst_i64(offset)),
                           b.build_mul(b.build_zext_i64(number), b.build_iconst_i64(bytes)));
    };
    Value* table = module_data_addr(b, "__bronze_ic_table");
    SharedSite shared;
    const auto words_in = [&](Value* base) {
        return at(base, ic_slow_count_offset(0, options_.slow_site_count), params[spec.operands], sizeof(uint64_t));
    };
    ++next;
    shared.words = words_in(table);
    if (op == SharedOp::Construct || op == SharedOp::ObjectLiteral) {
        shared.image_words = words_in(b.build_func_addr(module_sym("__bronze_ic_table")));
    }
    IcSite& site = shared.cache;
    if (spec.takes & kCache) {
        Value* number = params[next++];
        site.base = at(table, 0, number, kBronzeIcSiteSize);
        site.hot = at(table, ic_hot_table_offset(prop_lowering_.ic_site_count()), number, BRONZE_ABI_IC_HOT_ENTRY_SIZE);
        shared.key = b.build_load_indexed(Type::i32(), b.build_func_addr(prop_lowering_.key_map_sym()),
                                          b.build_zext_i64(params[next++]), sizeof(uint32_t));
    }
    if (spec.takes & kCell) shared.cell = prop_lowering_.elem_cell_at(b, params[next++]);
    if (spec.takes & kMode) shared.mode = params[next++];
    StagedArgs staged;
    if (spec.takes & kArgs) staged = {params[next], params[next + 1]};

    prop_lowering_.set_slow_sites({0});
    prop_lowering_.set_shared_site(&shared);
    Value* result = nullptr;
    const auto arith = [&](BronzeOp which) { return inline_arith(prop_lowering_, b, which, params[0], params[1]); };
    switch (op) {
        case SharedOp::PropGet: result = prop_lowering_.lower_prop_get_mono(b, params[0], 0, site); break;
        case SharedOp::LengthGet: result = prop_lowering_.lower_length_get(b, params[0], 0, site); break;
        case SharedOp::PropSet:
            prop_lowering_.lower_prop_set_mono(b, params[0], 0, params[1], 0, site, /*val_is_primitive=*/false,
                                               /*is_length=*/false);
            break;
        case SharedOp::ElemSet: prop_lowering_.lower_elem_set(b, params[0], params[1], params[2], 0); break;
        case SharedOp::Truthy: result = lower_dynamic_truthy(b, params[0], &prop_lowering_); break;
        case SharedOp::StrictEq: result = lower_dynamic_strict_eq(b, params[0], params[1], &prop_lowering_); break;
        case SharedOp::CallDynamic:
            result = lower_call_dynamic_inline(this, b, params[0], params[1], {}, &staged);
            break;
        case SharedOp::MethodCall:
            result = lower_method_call_inline(this, b, params[0], shared.key, PropertyLoweringHelper::kNoKey, {}, 0,
                                              &staged);
            break;
        case SharedOp::Construct: result = lower_construct_inline(this, b, params[0], {}, 0, &staged); break;
        case SharedOp::ObjectLiteral:
            result = shared_object_literal_body(b, params[0], params[1], params[2], staged.argv, staged.argc);
            break;
        case SharedOp::ElemGet: result = prop_lowering_.lower_elem_get(b, params[0], params[1]); break;
        case SharedOp::Add: result = arith(BronzeOp::Add); break;
        case SharedOp::Sub: result = arith(BronzeOp::Sub); break;
        case SharedOp::Mul: result = arith(BronzeOp::Mul); break;
        case SharedOp::Div: result = arith(BronzeOp::Div); break;
        case SharedOp::Count: break;
    }
    prop_lowering_.set_shared_site(nullptr);
    prop_lowering_.set_slow_sites({});
    if (spec.result.is_void()) {
        b.build_ret_void();
    } else {
        b.build_ret(result);
    }
    fn.rebuild_cfg_predecessors();
    // What the callers told the harvest is counted is what this counts.
    if (shared.armed != spec.armed) {
        if (diag_) {
            diag_->error(std::string(spec.name) + " writes site words " + std::to_string(shared.armed) +
                         " where its sites say " + std::to_string(spec.armed));
        }
        return false;
    }
    return true;
}

}  // namespace il2mir

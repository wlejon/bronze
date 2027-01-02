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

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <string_view>

namespace il2mir {

namespace {

constexpr uint32_t arms(std::initializer_list<uint32_t> list) {
    uint32_t mask = 0;
    for (const uint32_t arm : list) mask |= 1u << arm;
    return mask;
}

// What a site gives after the operands and its slow site's number.
enum : uint32_t {
    kCache = 1,    // an inline cache's number and a key constant's
    kCell = 2,     // an element cell's number (harvest runs)
    kMode = 4,     // a write's mode
    kArgs = 8,     // staged arguments and their count
    kAotCell = 16, // an element cell's number (AOT and harvest)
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
        {"__bronze_shared_elem_define", 3, 0, 0, Type::void_type()},
        {"__bronze_shared_add", 2, 0, kArith},
        {"__bronze_shared_sub", 2, 0, kArith},
        {"__bronze_shared_mul", 2, 0, kArith},
        {"__bronze_shared_div", 2, 0, kArith},
        {"__bronze_shared_mod", 2, 0, 0},
        {"__bronze_shared_bitand", 2, 0, 0},
        {"__bronze_shared_bitor", 2, 0, 0},
        {"__bronze_shared_bitxor", 2, 0, 0},
        {"__bronze_shared_shl", 2, 0, 0},
        {"__bronze_shared_shr", 2, 0, 0},
        {"__bronze_shared_ushr", 2, 0, 0},
        {"__bronze_shared_rel_lt", 2, 0, 0, Type::i32()},
        {"__bronze_shared_rel_le", 2, 0, 0, Type::i32()},
        {"__bronze_shared_rel_gt", 2, 0, 0, Type::i32()},
        {"__bronze_shared_rel_ge", 2, 0, 0, Type::i32()},
        {"__bronze_shared_truthy", 1, 0, arms({0, 1, 2, 3, 4}), Type::i32()},
        {"__bronze_shared_strict_eq", 2, 0, arms({0, 1, 2, 3, 4, 5, 6}), Type::i32()},
        {"__bronze_shared_in", 2, kAotCell, 0, Type::i32()},
        {"__bronze_shared_instanceof", 2, kAotCell, 0, Type::i32()},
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

Value* IlLowering::dynamic_mod(Builder& b, Value* lhs, Value* rhs) {
    if (Value* called = call_shared(b, SharedOp::Mod, {lhs, rhs})) return called;
    return lower_dynamic_mod(prop_lowering_, b, lhs, rhs);
}

Value* IlLowering::dynamic_bitwise(Builder& b, BronzeOp op, Value* lhs, Value* rhs) {
    SharedOp shared = SharedOp::UShr;
    const char* helper = "bronze_dynamic_ushr";
    switch (op) {
        case BronzeOp::BitAnd: shared = SharedOp::BitAnd; helper = "bronze_dynamic_bitand"; break;
        case BronzeOp::BitOr:  shared = SharedOp::BitOr;  helper = "bronze_dynamic_bitor";  break;
        case BronzeOp::BitXor: shared = SharedOp::BitXor; helper = "bronze_dynamic_bitxor"; break;
        case BronzeOp::Shl:    shared = SharedOp::Shl;    helper = "bronze_dynamic_shl";    break;
        case BronzeOp::Shr:    shared = SharedOp::Shr;    helper = "bronze_dynamic_shr";    break;
        default: break;
    }
    if (Value* called = call_shared(b, shared, {lhs, rhs})) return called;
    return lower_dynamic_bitwise(prop_lowering_, b, op, lhs, rhs, helper);
}

Value* IlLowering::dynamic_relational(Builder& b, BronzeOp op, Value* lhs, Value* rhs) {
    const SharedOp shared = op == BronzeOp::RelLt   ? SharedOp::RelLt
                            : op == BronzeOp::RelLe ? SharedOp::RelLe
                            : op == BronzeOp::RelGt ? SharedOp::RelGt
                                                    : SharedOp::RelGe;
    if (Value* called = call_shared(b, shared, {lhs, rhs})) return called;
    const char* helper = op == BronzeOp::RelLt   ? "bronze_rel_lt"
                         : op == BronzeOp::RelLe ? "bronze_rel_le"
                         : op == BronzeOp::RelGt ? "bronze_rel_gt"
                                                 : "bronze_rel_ge";
    return lower_dynamic_relational(prop_lowering_, b, op, lhs, rhs, helper);
}

Value* IlLowering::elem_get(Builder& b, Value* obj, Value* index) {
    if (use_shared_ops()) {
        if (Value* called = call_shared(b, SharedOp::ElemGet, {obj, boxed_elem_key(b, index)})) return called;
    }
    return prop_lowering_.lower_elem_get(b, obj, index);
}

void IlLowering::elem_set(Builder& b, Value* obj, Value* index, Value* val, uint32_t mode) {
    if (use_shared_ops() && mode < kDefineWriteMode) {
        if (call_shared(b, SharedOp::ElemSet, {obj, boxed_elem_key(b, index), val}, {.mode = mode})) return;
    }
    prop_lowering_.lower_elem_set(b, obj, index, val, mode);
}

void IlLowering::elem_define(Builder& b, Value* obj, Value* index, Value* val) {
    if (can_share_op(SharedOp::ElemDefine) && use_shared_ops() && !prop_lowering_.cold_code()) {
        if (call_shared(b, SharedOp::ElemDefine, {obj, boxed_elem_key(b, index), val})) return;
    }
    prop_lowering_.lower_elem_set(b, obj, index, val, kDefineWriteMode);
}

Value* IlLowering::dynamic_in(Builder& b, Value* obj, Value* key) {
    if (can_share_op(SharedOp::In) && use_shared_ops() && !prop_lowering_.cold_code()) {
        if (Value* called = call_shared(b, SharedOp::In, {obj, boxed_elem_key(b, key)})) return called;
    }
    return prop_lowering_.lower_has_elem(b, obj, key);
}

Value* IlLowering::dynamic_instanceof(Builder& b, Value* obj, Value* ctor) {
    if (Value* called = call_shared(b, SharedOp::InstanceOf, {obj, ctor})) return called;
    return prop_lowering_.lower_instanceof(b, obj, ctor);
}

Value* IlLowering::dynamic_strict_eq(Builder& b, Value* lhs, Value* rhs) {
    // Against such a constant it is one compare.
    if (!is_bits_identity_constant(lhs) && !is_bits_identity_constant(rhs)) {
        if (Value* called = call_shared(b, SharedOp::StrictEq, {lhs, rhs})) return called;
    }
    return lower_dynamic_strict_eq(b, lhs, rhs, &prop_lowering_);
}

namespace {
bool aot_shared_ops_enabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BRONZE_NO_AOT_SHARED_OPS");
        return !(env != nullptr && std::string_view(env) == "1");
    }();
    return enabled;
}
}  // namespace

bool IlLowering::jit_shares_operations() const {
    return options_.lazy_bodies && options_.cache_evidence && !options_.companion && !options_.skip_module_stubs;
}

bool IlLowering::aot_shares_operations() const {
    return !options_.lazy_bodies && !options_.in_process && !options_.cache_evidence && !options_.companion &&
           !options_.skip_module_stubs && aot_shared_ops_enabled();
}

bool IlLowering::shares_operations() const {
    return jit_shares_operations() || aot_shares_operations();
}

bool IlLowering::can_share_op(SharedOp op) const {
    if (!shares_operations()) return false;
    const bool is_aot_only =
        op == SharedOp::RelLt || op == SharedOp::RelLe || op == SharedOp::RelGt || op == SharedOp::RelGe ||
        op == SharedOp::ElemDefine || op == SharedOp::Mod ||
        op == SharedOp::BitAnd || op == SharedOp::BitOr || op == SharedOp::BitXor ||
        op == SharedOp::Shl || op == SharedOp::Shr || op == SharedOp::UShr ||
        op == SharedOp::In || op == SharedOp::InstanceOf;
    if (is_aot_only && options_.cache_evidence) return false;
    if (!options_.cache_evidence) {
        const SharedSpec& spec = spec_of(op);
        if ((spec.takes & kCache) && prop_lowering_.ic_site_count() == 0) return false;
        if ((spec.takes & kAotCell) && options_.elem_cell_sites.empty()) return false;
        if (op == SharedOp::ObjectLiteral && options_.object_literals.empty()) return false;
    }
    return true;
}

void IlLowering::declare_shared_ops(Module& mod) {
    if (!shares_operations()) return;
    const bool ev = options_.cache_evidence;
    for (size_t i = 0; i < static_cast<size_t>(SharedOp::Count); ++i) {
        const SharedOp op = static_cast<SharedOp>(i);
        if (!can_share_op(op)) continue;
        const SharedSpec& spec = spec_of(op);
        const bool pass_cell = (ev && (spec.takes & kCell)) || (spec.takes & kAotCell);
        std::vector<Type> params(spec.operands, Type::i64());
        const uint32_t numbers = (ev ? 1u : 0u) + ((spec.takes & kCache) ? 2u : 0u) +
                                 (pass_cell ? 1u : 0u) + ((spec.takes & kMode) ? 1u : 0u);
        params.insert(params.end(), numbers, Type::i32());
        if (spec.takes & kArgs) params.insert(params.end(), {Type::ptr(), Type::i32()});
        Function* fn = mod.create_function(module_sym(spec.name), spec.result,
                                           Span<const Type>(params.data(), params.size()));
        fn->set_allow_tail_calls(true);
        if (options_.lazy_bodies) {
            fn->mark_lazy();
            LazyBody lazy;
            lazy.shared = op;
            lazy_bodies_.emplace(fn, std::move(lazy));
        } else {
            brass::FunctionWorkScope scope(*fn);
            if (!build_shared_body(*fn, op)) has_error_ = true;
        }
    }
}

Value* IlLowering::call_shared(Builder& b, SharedOp op, std::initializer_list<Value*> operands,
                               const SharedArgs& given) {
    if (!can_share_op(op) || !use_shared_ops() || prop_lowering_.cold_code() || prop_lowering_.shared_site()) {
        return nullptr;
    }
    const bool ev = options_.cache_evidence;
    if (ev && !prop_lowering_.evidence_marked()) return nullptr;
    const SharedSpec& spec = spec_of(op);
    uint32_t site = 0;
    uint32_t cell = 0;
    if ((spec.takes & kCache) && (given.ic_index >= prop_lowering_.ic_site_count() ||
                                  given.key_index == PropertyLoweringHelper::kNoKey)) {
        return nullptr;
    }
    const bool pass_cell = (ev && (spec.takes & kCell)) || (spec.takes & kAotCell);
    if (pass_cell && !prop_lowering_.elem_cell_number(cell)) return nullptr;
    if (ev) {
        site = prop_lowering_.slow_site();
        for (uint32_t arm = 0; arm < kSlowSiteArms; ++arm) {
            if (((spec.armed >> arm) & 1u) && options_.slow_armed) options_.slow_armed->mark(site + arm);
        }
    }
    std::vector<Value*> args(operands);
    const auto number = [&](uint32_t n) { args.push_back(b.build_iconst_i32(static_cast<int32_t>(n))); };
    if (ev) number(site);
    if (spec.takes & kCache) {
        number(given.ic_index);
        number(given.key_index);
    }
    if (pass_cell) number(cell);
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
    const bool ev = options_.cache_evidence;
    const bool prev_use_shared = use_shared_ops_;
    use_shared_ops_ = false;
    struct RestoreUseShared {
        bool& slot;
        bool prev;
        ~RestoreUseShared() { slot = prev; }
    } restore_shared{use_shared_ops_, prev_use_shared};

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
    SharedSite shared;
    Value* table = (ev || (spec.takes & kCache)) ? module_data_addr(b, "__bronze_ic_table") : nullptr;
    if (ev) {
        const auto words_in = [&](Value* base) {
            return at(base, ic_slow_count_offset(0, options_.slow_site_count), params[spec.operands], sizeof(uint64_t));
        };
        ++next;
        shared.words = words_in(table);
        if (op == SharedOp::Construct || op == SharedOp::ObjectLiteral) {
            shared.image_words = words_in(b.build_func_addr(module_sym("__bronze_ic_table")));
        }
    }
    IcSite& site = shared.cache;
    if (spec.takes & kCache) {
        Value* number = params[next++];
        site.base = at(table, 0, number, kBronzeIcSiteSize);
        site.hot = at(table, ic_hot_table_offset(prop_lowering_.ic_site_count()), number, BRONZE_ABI_IC_HOT_ENTRY_SIZE);
        shared.key = b.build_load_indexed(Type::i32(), b.build_func_addr(prop_lowering_.key_map_sym()),
                                          b.build_zext_i64(params[next++]), sizeof(uint32_t));
    }
    const bool pass_cell = (ev && (spec.takes & kCell)) || (spec.takes & kAotCell);
    if (pass_cell) shared.cell = prop_lowering_.elem_cell_at(b, params[next++]);
    if (spec.takes & kMode) shared.mode = params[next++];
    StagedArgs staged;
    if (spec.takes & kArgs) staged = {params[next], params[next + 1]};

    prop_lowering_.set_slow_sites(ev ? std::vector<uint32_t>{0} : std::vector<uint32_t>{});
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
        case SharedOp::ElemDefine:
            prop_lowering_.lower_elem_set(b, params[0], params[1], params[2], kDefineWriteMode);
            break;
        case SharedOp::Truthy: result = lower_dynamic_truthy(b, params[0], &prop_lowering_); break;
        case SharedOp::StrictEq: result = lower_dynamic_strict_eq(b, params[0], params[1], &prop_lowering_); break;
        case SharedOp::In: result = prop_lowering_.lower_has_elem(b, params[0], params[1]); break;
        case SharedOp::InstanceOf: result = prop_lowering_.lower_instanceof(b, params[0], params[1]); break;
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
        case SharedOp::Mod: result = lower_dynamic_mod(prop_lowering_, b, params[0], params[1]); break;
        case SharedOp::BitAnd:
            result = lower_dynamic_bitwise(prop_lowering_, b, BronzeOp::BitAnd, params[0], params[1], "bronze_dynamic_bitand");
            break;
        case SharedOp::BitOr:
            result = lower_dynamic_bitwise(prop_lowering_, b, BronzeOp::BitOr, params[0], params[1], "bronze_dynamic_bitor");
            break;
        case SharedOp::BitXor:
            result = lower_dynamic_bitwise(prop_lowering_, b, BronzeOp::BitXor, params[0], params[1], "bronze_dynamic_bitxor");
            break;
        case SharedOp::Shl:
            result = lower_dynamic_bitwise(prop_lowering_, b, BronzeOp::Shl, params[0], params[1], "bronze_dynamic_shl");
            break;
        case SharedOp::Shr:
            result = lower_dynamic_bitwise(prop_lowering_, b, BronzeOp::Shr, params[0], params[1], "bronze_dynamic_shr");
            break;
        case SharedOp::UShr:
            result = lower_dynamic_bitwise(prop_lowering_, b, BronzeOp::UShr, params[0], params[1], "bronze_dynamic_ushr");
            break;
        case SharedOp::RelLt:
            result = lower_dynamic_relational(prop_lowering_, b, BronzeOp::RelLt, params[0], params[1], "bronze_rel_lt");
            break;
        case SharedOp::RelLe:
            result = lower_dynamic_relational(prop_lowering_, b, BronzeOp::RelLe, params[0], params[1], "bronze_rel_le");
            break;
        case SharedOp::RelGt:
            result = lower_dynamic_relational(prop_lowering_, b, BronzeOp::RelGt, params[0], params[1], "bronze_rel_gt");
            break;
        case SharedOp::RelGe:
            result = lower_dynamic_relational(prop_lowering_, b, BronzeOp::RelGe, params[0], params[1], "bronze_rel_ge");
            break;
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
    if (ev && shared.armed != spec.armed) {
        if (diag_) {
            diag_->error(std::string(spec.name) + " writes site words " + std::to_string(shared.armed) +
                         " where its sites say " + std::to_string(spec.armed));
        }
        return false;
    }
    return true;
}

bool IlLowering::aot_fast_compile_enabled() const {
    static const bool enabled = [] {
        const char* env = std::getenv("BRONZE_NO_AOT_FAST_COMPILE");
        return !(env != nullptr && std::string_view(env) == "1");
    }();
    return enabled && !options_.lazy_bodies && !options_.in_process && !options_.cache_evidence &&
           !options_.companion && !options_.skip_module_stubs;
}

bool IlLowering::aot_shared_eligible_for(const BronzeFunction& fn_ast) const {
    if (!aot_shares_operations() || fn_ast.is_specialized || fn_ast.is_hot || is_cold_function(fn_ast) ||
        (fn_ast.is_toplevel && fn_ast.name.rfind("main.seg", 0) != 0)) {
        return false;
    }
    constexpr size_t kDefaultAotSharedMinInsts = 24;
    static const size_t min_insts = []() -> size_t {
        const char* env = std::getenv("BRONZE_AOT_SHARED_MIN_INSTS");
        if (env != nullptr && std::isdigit(static_cast<unsigned char>(env[0]))) {
            errno = 0;
            char* end = nullptr;
            const unsigned long long val = std::strtoull(env, &end, 10);
            if (errno == 0 && end != env && *end == '\0') return static_cast<size_t>(val);
        }
        return kDefaultAotSharedMinInsts;
    }();
    size_t total = 0;
    for (const BronzeBlock& blk : fn_ast.blocks) {
        total += blk.instructions.size();
        if (total >= min_insts) return true;
    }
    return false;
}

bool IlLowering::aot_shared_loop_free(const BronzeFunction& fn_ast) const {
    if (!aot_fast_compile_enabled() || !aot_shared_eligible_for(fn_ast)) return false;
    const std::vector<uint8_t> in_loop = compute_blocks_in_loop(fn_ast);
    for (uint8_t f : in_loop) {
        if (f != 0) return false;
    }
    return true;
}

std::vector<uint8_t> IlLowering::compute_blocks_in_loop(const BronzeFunction& fn_ast) const {
    const size_t n = fn_ast.blocks.size();
    std::vector<uint8_t> in_loop(n, 0);
    if (n == 0) return in_loop;
    std::unordered_map<uint32_t, size_t> id_to_idx;
    id_to_idx.reserve(n);
    for (size_t i = 0; i < n; ++i) id_to_idx[fn_ast.blocks[i].id] = i;

    std::vector<std::vector<size_t>> succs(n);
    for (size_t i = 0; i < n; ++i) {
        const BronzeBlock& blk = fn_ast.blocks[i];
        auto add = [&](uint32_t dst) {
            if (auto it = id_to_idx.find(dst); it != id_to_idx.end()) succs[i].push_back(it->second);
        };
        if (blk.handler_id != UINT32_MAX) add(blk.handler_id);
        if (blk.instructions.empty()) continue;
        const BronzeInstruction& term = blk.instructions.back();
        if (term.op == BronzeOp::Jump) {
            add(term.target.block_id);
        } else if (term.op == BronzeOp::Branch) {
            add(term.target.block_id);
            add(term.else_target.block_id);
        }
    }

    constexpr size_t kDefaultMaxInlineLoopInsts = 200;
    static const size_t max_inline_loop_insts = []() -> size_t {
        const char* env = std::getenv("BRONZE_AOT_INLINE_LOOP_MAX");
        if (env != nullptr && env[0] != '\0' && env[0] != '-') {
            char* end = nullptr;
            const unsigned long long val = std::strtoull(env, &end, 10);
            if (end != env && *end == '\0') return static_cast<size_t>(val);
        }
        return kDefaultMaxInlineLoopInsts;
    }();
    constexpr size_t kUnvisited = SIZE_MAX;
    std::vector<size_t> disc(n, kUnvisited), low(n, 0), scc_stack;
    std::vector<uint8_t> on_stack(n, 0);
    scc_stack.reserve(n);
    size_t timer = 0;
    struct Frame { size_t u, ei; };
    std::vector<Frame> dfs;
    for (size_t root = 0; root < n; ++root) {
        if (disc[root] != kUnvisited) continue;
        disc[root] = low[root] = timer++;
        scc_stack.push_back(root);
        on_stack[root] = 1;
        dfs.push_back({root, 0});
        while (!dfs.empty()) {
            Frame& f = dfs.back();
            if (f.ei < succs[f.u].size()) {
                const size_t v = succs[f.u][f.ei++];
                if (disc[v] == kUnvisited) {
                    disc[v] = low[v] = timer++;
                    scc_stack.push_back(v);
                    on_stack[v] = 1;
                    dfs.push_back({v, 0});
                } else if (on_stack[v]) {
                    if (disc[v] < low[f.u]) low[f.u] = disc[v];
                }
                continue;
            }
            const size_t u = f.u;
            dfs.pop_back();
            if (!dfs.empty() && low[u] < low[dfs.back().u]) low[dfs.back().u] = low[u];
            if (low[u] == disc[u]) {
                size_t begin = scc_stack.size();
                while (begin > 0) {
                    --begin;
                    on_stack[scc_stack[begin]] = 0;
                    if (scc_stack[begin] == u) break;
                }
                bool cyclic = (scc_stack.size() - begin) > 1;
                if (!cyclic) {
                    for (size_t v : succs[u]) {
                        if (v == u) { cyclic = true; break; }
                    }
                }
                if (cyclic) {
                    size_t scc_insts = 0;
                    for (size_t k = begin; k < scc_stack.size(); ++k) {
                        scc_insts += fn_ast.blocks[scc_stack[k]].instructions.size();
                    }
                    const uint8_t cls = (scc_insts >= max_inline_loop_insts) ? 1 : 2;
                    for (size_t k = begin; k < scc_stack.size(); ++k) in_loop[scc_stack[k]] = cls;
                }
                scc_stack.resize(begin);
            }
        }
    }
    return in_loop;
}

}  // namespace il2mir

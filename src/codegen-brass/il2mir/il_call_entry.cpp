// Calls as a baseline JIT makes them: the callee tested inline and entered
// without the runtime when it may be, the runtime's helper behind each test.
//
// What lets compiled code enter a function's code itself is one word of the
// function object (bronze_abi.h, BRONZE_ABI_FN_FLAG_DIRECT_CALL, the flags
// word at BRONZE_ABI_FN_FLAGS_WORD_OFFSET): the direct-call bit, no class
// constructor bit for a call, and the function's realm the thread's. Every
// call shape here ends in the same entry: `code(env, this, argc, argv)` with
// the arguments in the function's argv block, which roots them. A short call
// needs no padding: a compiled wrapper reads an absent argument as undefined.
//
// Before this, every call went through bronze_call_dynamic_N /
// bronze_call_method / bronze_construct_N, and the runtime's entry (realm
// scope, new.target scope, the generated-code entry scope) was most of a
// small function's call.
#include "il_call_entry.h"

#include "il_abi.h"
#include "il_lowering.h"
#include "il_prop_stubs.h"

#include <brass/mir/module.hpp>

namespace il2mir {

namespace {

constexpr int32_t kWord = 8;
constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << 48;
constexpr int64_t kPayloadLimit = int64_t{1} << 48;
constexpr int32_t kPlainHeaderLow = (BRONZE_ABI_OBJ_FLAGS_PLAIN << 16) | BRONZE_ABI_TAG_OBJECT;
constexpr int32_t kArrayHeaderLow = (BRONZE_ABI_OBJ_FLAGS_ARRAY << 16) | BRONZE_ABI_TAG_OBJECT;
constexpr int32_t kFunctionHeaderLow = (BRONZE_ABI_OBJ_FLAGS_FUNCTION << 16) | BRONZE_ABI_TAG_OBJECT;
constexpr uint64_t kRealmMask = ~uint64_t{0} << BRONZE_ABI_FN_REALM_SHIFT;
// A call: direct-call bit set, class-constructor bit clear, and either a
// compiled function of the caller's realm or a native (realm 0, every
// realm's) whose arity the arguments cover — C++ reads argv up to its arity,
// where a compiled function's wrapper pads (bronze_abi.h).
constexpr uint64_t kCallMask =
    kRealmMask | BRONZE_ABI_FN_FLAG_DIRECT_CALL | BRONZE_ABI_FN_FLAG_CLASS_CTOR | BRONZE_ABI_FN_FLAG_NATIVE;
constexpr uint64_t kCallBits = BRONZE_ABI_FN_FLAG_DIRECT_CALL;
constexpr uint64_t kNativeCallBits = BRONZE_ABI_FN_FLAG_DIRECT_CALL | BRONZE_ABI_FN_FLAG_NATIVE;
// A `new`: a compiled function with the direct-call bit and the
// construct-vetted byte (set only once bronze_construct took its plain path
// for the function), the realm. A class constructor may be entered by `new`;
// a native never here (its `new` makes its own object).
constexpr int kVetShift = (BRONZE_ABI_FN_CTOR_VETTED_OFFSET - BRONZE_ABI_FN_FLAGS_WORD_OFFSET) * 8;
constexpr uint64_t kConstructMask = kRealmMask | (uint64_t{0xFF} << kVetShift) | BRONZE_ABI_FN_FLAG_DIRECT_CALL |
                                    BRONZE_ABI_FN_FLAG_NATIVE;
constexpr uint64_t kConstructBits = (uint64_t{1} << kVetShift) | BRONZE_ABI_FN_FLAG_DIRECT_CALL;

static_assert(BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT == (uint64_t{1} << 31) && BRONZE_ABI_METHOD_IC_SLOT_SHIFT == 32,
              "a DIRECT arity word is the arity with bit 31 set and a zero high half");

Value* imm(Builder& b, int64_t v) { return b.build_iconst_i64(v); }

std::string prefix_of(Builder& b, const char* what) {
    return std::string(what) + "_" + std::to_string(b.current_block()->parent()->next_block_id());
}

Value* tls(Builder& b) {
    Module* mod = b.current_block()->parent()->parent();
    return (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                               : b.build_call("bronze_tls_block_addr", Type::i64(), {});
}

// `code(env, this, argc, argv)`: through a register, or in a protected block
// through the module's trampoline (il_call_entry.h).
Value* enter_code(IlLowering* lowering, Builder& b, Value* code, Value* env, Value* this_val, Value* n,
                  Value* argv) {
    if (lowering->in_protected_block()) {
        return b.build_call(lowering->module_sym(kEnterCodeTrampoline), Type::i64(), {code, env, this_val, n, argv});
    }
    return b.build_call_indirect(code, Type::i64(), {env, this_val, n, argv});
}

// The callee test as branches: `callee` an object, its header a function's,
// then `(flags word & mask) == realm | bits`, or with `native_argc` given, the
// native form of a call (kNativeCallBits, arity <= argc) once that fails.
// Leaves the builder where a test held and returns the function's payload;
// each failure goes to `miss`. A non-function's words past its header are
// never read.
Value* function_entry_test(Builder& b, Value* callee, uint64_t mask, uint64_t bits, BasicBlock* miss,
                           Value* native_argc = nullptr) {
    const std::string p = prefix_of(b, "fntest");
    BasicBlock* cur = b.current_block();
    BasicBlock* obj = b.append_block(p + "_obj");
    BasicBlock* fn = b.append_block(p + "_fn");
    BasicBlock* native = native_argc ? b.append_block(p + "_native") : nullptr;
    BasicBlock* ok = b.append_block(p + "_ok");
    b.position_at_end(cur);
    Value* ptr = b.build_xor(callee, imm(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(ptr, imm(b, kPayloadLimit)), obj, miss);
    b.position_at_end(obj);
    b.build_br_if(b.build_eq(b.build_load(Type::i32(), ptr, 0), b.build_iconst_i32(kFunctionHeaderLow)), fn, miss);
    b.position_at_end(fn);
    Value* word = b.build_load(Type::i64(), ptr, BRONZE_ABI_FN_FLAGS_WORD_OFFSET);
    Value* realm = b.build_shl(b.build_load(Type::i64(), tls(b), BRONZE_TLS_REALM_SLOT_OFF),
                               imm(b, BRONZE_ABI_FN_REALM_SHIFT));
    Value* masked = b.build_and(word, imm(b, static_cast<int64_t>(mask)));
    Value* flags_ok = b.build_eq(masked, b.build_or(realm, imm(b, static_cast<int64_t>(bits))));
    b.build_br_if(flags_ok, ok, native ? native : miss);
    if (native) {
        b.position_at_end(native);
        Value* arity = b.build_load(Type::i32(), ptr, BRONZE_ABI_FN_ARITY_OFFSET);
        Value* native_ok = b.build_and(b.build_eq(masked, imm(b, static_cast<int64_t>(kNativeCallBits))),
                                       b.build_ule(arity, native_argc));
        b.build_br_if(native_ok, ok, miss);
    }
    b.position_at_end(ok);
    return ptr;
}

// A function payload's code and env, entered.
// In a build made to be harvested, a call or `new` with a slow site of its own
// keeps the callee it entered (il_property.h count_callee_turn).
Value* enter_function(IlLowering* lowering, Builder& b, Value* fn, Value* this_val, Value* argc, Value* argv) {
    Value* code = b.build_load(Type::ptr(), fn, BRONZE_ABI_FN_CODE_OFFSET);
    lowering->prop_lowering().count_callee_turn(b, b.build_load(Type::i64(), fn, BRONZE_ABI_FN_CODE_OFFSET));
    Value* env = b.build_load(Type::i64(), fn, BRONZE_ABI_FN_ENV_OFFSET);
    return enter_code(lowering, b, code, env, this_val, argc, argv);
}

Value* enter_function(IlLowering* lowering, Builder& b, Value* fn, Value* this_val, uint32_t argc, Value* argv) {
    return enter_function(lowering, b, fn, this_val, b.build_iconst_i32(static_cast<int32_t>(argc)), argv);
}

}  // namespace

Value* direct_callee(Builder& b, Value* callee, Value* argc, BasicBlock* miss) {
    return function_entry_test(b, callee, kCallMask, kCallBits, miss, argc);
}

Value* call_function_code(Builder& b, Value* fn, Value* this_val, Value* argc, Value* argv) {
    Value* code = b.build_load(Type::ptr(), fn, BRONZE_ABI_FN_CODE_OFFSET);
    Value* env = b.build_load(Type::i64(), fn, BRONZE_ABI_FN_ENV_OFFSET);
    return b.build_call_indirect(code, Type::i64(), {env, this_val, argc, argv});
}

void build_enter_code_trampoline(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* code = b.add_block_param(entry, Type::ptr());
    Value* env = b.add_block_param(entry, Type::i64());
    Value* this_val = b.add_block_param(entry, Type::i64());
    Value* argc = b.add_block_param(entry, Type::i32());
    Value* argv = b.add_block_param(entry, Type::ptr());
    b.position_at_end(entry);
    b.build_ret(b.build_call_indirect(code, Type::i64(), {env, this_val, argc, argv}));
    fn->rebuild_cfg_predecessors();
}

Value* lower_call_dynamic_inline(IlLowering* lowering, Builder& b, Value* callee, Value* this_val,
                                 const std::vector<Value*>& args, const StagedArgs* staged) {
    const uint32_t argc = static_cast<uint32_t>(args.size());
    Value* argv = staged ? staged->argv : lowering->stage_argv(b, args);
    const auto count = [&] { return staged ? staged->argc : b.build_iconst_i32(static_cast<int32_t>(argc)); };
    if (!staged) {
        if (Value* called = lowering->call_shared(b, SharedOp::CallDynamic, {callee, this_val}, {.args = {argv, argc}})) {
            return called;
        }
    }
    if (lowering->prop_lowering().cold_code()) {
        lowering->prop_lowering().slow_arm(b);
        return b.build_call("bronze_call_dynamic_n", Type::i64(),
                            {callee, this_val, count(), argv});
    }
    const std::string p = prefix_of(b, "call");
    BasicBlock* cur = b.current_block();
    BasicBlock* slow = b.append_block(p + "_slow");
    BasicBlock* merge = b.append_block(p + "_merge");
    Value* result = b.add_block_param(merge, Type::i64());
    slow->set_cold();

    b.position_at_end(cur);
    Value* fn = function_entry_test(b, callee, kCallMask, kCallBits, slow, count());
    b.build_br(merge, {enter_function(lowering, b, fn, this_val, count(), argv)});

    b.position_at_end(slow);
    lowering->prop_lowering().slow_arm(b);
    b.build_br(merge, {b.build_call("bronze_call_dynamic_n", Type::i64(),
                                    {callee, this_val, count(), argv})});
    b.position_at_end(merge);
    return result;
}

// The method site's words (bronze_abi_layout.h, the method-site contract)
// read at the call: a plain receiver of way 0's shape and
//   - a DIRECT entry (arity word bit 31, no slot form) of the thread's
//     epoch, latched for a callee that takes `argc` arguments without
//     padding: its code and env words entered;
//   - a SLOT entry (the arity word's high half the own slot plus one): the
//     callee read from the receiver's slot, then entered as a call enters
//     it.
// Everything else — way 1, the thread's megamorphic table, the EXOTIC and
// PRIMITIVE forms, a function receiver, an unfilled site — is the module's
// method stub (il_prop_stubs.cpp), with bronze_call_method behind it.
namespace {

enum class ArrayMethod { None, Push, Pop, Call, Apply, CharCodeAt };

// A method call the inline path answers for a receiver that is no plain
// object, by the key's name: `push` with one argument and `pop` with none on
// an Array (at the bare array shape the name can only be %Array.prototype%'s
// builtin), `call` / `apply` with a `this` argument on a function (at
// the latched bare function shape it can only be %Function.prototype%'s), and
// `charCodeAt(i)` on a primitive String (%String.prototype% is frozen by
// lockdown too).
ArrayMethod array_method_of(IlLowering* lowering, uint32_t key_index, uint32_t argc) {
    const std::vector<std::string>& keys = lowering->options().key_constants;
    if (key_index >= keys.size()) return ArrayMethod::None;
    // Do not bypass the method IC for `push` during harvest runs: recording
    // `"native"` `"array"` unlocks speculative `ArrayPush` on parameter arrays.
    if (argc >= 1 && argc <= 8 && keys[key_index] == "push" && !lowering->options().cache_evidence) {
        return ArrayMethod::Push;
    }
    if (argc == 0 && keys[key_index] == "pop") return ArrayMethod::Pop;
    if (argc >= 1 && keys[key_index] == "call") return ArrayMethod::Call;
    if (argc <= 16 && keys[key_index] == "apply" && !lowering->options().cache_evidence) return ArrayMethod::Apply;
    if (argc == 1 && keys[key_index] == "charCodeAt" && !lowering->options().cache_evidence) {
        return ArrayMethod::CharCodeAt;
    }
    return ArrayMethod::None;
}

// The method site's way 0 as the runtime latches `f.call` on a function at
// the bare function shape (rt_method_call.cpp, the EXOTIC form with a shape
// guard): the shape offset, the function kind, the exotic bit.
constexpr uint64_t kFunctionShapeLatch = (uint64_t{BRONZE_ABI_OBJ_SHAPE_OFFSET} << BRONZE_ABI_METHOD_IC_BOX_SHIFT) |
                                         (uint64_t{BRONZE_ABI_OBJ_FLAGS_FUNCTION} << BRONZE_ABI_METHOD_IC_KIND_SHIFT) |
                                         BRONZE_ABI_METHOD_IC_EXOTIC_BIT;

}  // namespace

Value* lower_method_call_inline(IlLowering* lowering, Builder& b, Value* recv, Value* key_id, uint32_t key_index,
                                const std::vector<Value*>& args, uint32_t ic_index, const StagedArgs* staged) {
    PropertyLoweringHelper& pl = lowering->prop_lowering();
    const IcSite site = pl.ic_site_ref(b, ic_index);
    const uint32_t argc = static_cast<uint32_t>(args.size());
    const auto count = [&] { return staged ? staged->argc : b.build_iconst_i32(static_cast<int32_t>(argc)); };
    const auto stage = [&] { return staged ? staged->argv : lowering->stage_argv(b, args); };
    const ArrayMethod array_method = array_method_of(lowering, key_index, argc);
    if (!staged && array_method == ArrayMethod::None && lowering->shares_operations()) {
        Value* argv = lowering->stage_argv(b, args);
        if (Value* called = lowering->call_shared(b, SharedOp::MethodCall, {recv},
                                                  {.ic_index = ic_index, .key_index = key_index, .args = {argv, argc}})) {
            return called;
        }
    }
    if (lowering->prop_lowering().cold_code()) {
        pl.slow_arm(b);
        Value* argv = lowering->stage_argv(b, args);
        return b.build_call(lowering->module_sym(kMethodCallStub), Type::i64(),
                            {recv, key_id, b.build_iconst_i32(static_cast<int32_t>(argc)), argv, pl.site_ptr(b, site)});
    }
    const std::string p = prefix_of(b, "mcall");
    BasicBlock* cur = b.current_block();
    BasicBlock* object = b.append_block(p + "_object");
    BasicBlock* way0 = b.append_block(p + "_way0");
    BasicBlock* direct = b.append_block(p + "_direct");
    BasicBlock* slot_test = b.append_block(p + "_slot_test");
    BasicBlock* slot = b.append_block(p + "_slot");
    BasicBlock* helper = b.append_block(p + "_helper");
    BasicBlock* merge = b.append_block(p + "_merge");
    Value* result = b.add_block_param(merge, Type::i64());
    helper->set_cold();
    auto word = [&](int32_t w) { return b.build_load(Type::i64(), site.base, site.off + w * kWord); };

    BasicBlock* not_obj = array_method == ArrayMethod::CharCodeAt ? b.append_block(p + "_notobj") : helper;

    b.position_at_end(cur);
    b.build_br_if(b.build_eq(b.build_lshr(recv, imm(b, 48)), imm(b, BRONZE_ABI_TAG_OBJECT)), object, not_obj);

    if (array_method == ArrayMethod::CharCodeAt) {
        // String.prototype is frozen by lockdown: for a primitive String and
        // an in-range integer index, load the Latin-1 or UTF-16 code unit inline.
        constexpr uint64_t kStrTagBits = uint64_t{BRONZE_ABI_TAG_STRING} << 48;
        constexpr uint64_t kStrPayloadLimit = uint64_t{1} << 48;
        BasicBlock* str_idx = b.append_block(p + "_str_idx");
        BasicBlock* str_view = b.append_block(p + "_str_view");
        BasicBlock* str_flat = b.append_block(p + "_str_flat");
        Value* data_str = b.add_block_param(str_flat, Type::i64());
        BasicBlock* str_l1 = b.append_block(p + "_str_l1");
        BasicBlock* str_u16 = b.append_block(p + "_str_u16");

        b.position_at_end(not_obj);
        Value* sptr = b.build_xor(recv, imm(b, static_cast<int64_t>(kStrTagBits)));
        Value* is_str = b.build_ult(sptr, imm(b, static_cast<int64_t>(kStrPayloadLimit)));
        Value* arg0 = args[0];
        Value* idx = nullptr;
        Value* idx_ok = nullptr;
        if (arg0->type() == Type::i32()) {
            idx = arg0;
            idx_ok = is_str;
        } else if (arg0->type() == Type::f64()) {
            idx = b.build_fptosi_i32(arg0);
            idx_ok = b.build_and(is_str, b.build_eq(b.build_sitofp_f64_i32(idx), arg0));
        } else {
            Value* bits = arg0->type().is_tagged() ? b.build_bitcast_tagged_i64(arg0) : arg0;
            Value* f = b.build_bitcast_f64_i64(bits);
            idx = b.build_fptosi_i32(f);
            Value* is_num = b.build_ule(bits, imm(b, static_cast<int64_t>(kBronzeNumberMaxBits)));
            idx_ok = b.build_and(is_str, b.build_and(is_num, b.build_eq(b.build_sitofp_f64_i32(idx), f)));
        }
        b.build_br_if(idx_ok, str_idx, helper);

        b.position_at_end(str_idx);
        Value* slen = b.build_load(Type::i32(), sptr, BRONZE_ABI_STRING_LENGTH_OFFSET);
        Value* hdr0 = b.build_load(Type::i32(), sptr, 0);
        Value* is_view = b.build_ne(b.build_and(hdr0, b.build_iconst_i32(BRONZE_ABI_STRING_VIEW_BIT << 16)),
                                    b.build_iconst_i32(0));
        BasicBlock* str_in = b.append_block(p + "_str_in");
        b.position_at_end(str_idx);
        b.build_br_if(b.build_ult(idx, slen), str_in, helper);
        b.position_at_end(str_in);
        b.build_br_if(is_view, str_view, {}, str_flat, {sptr});

        b.position_at_end(str_view);
        Value* buf = b.build_xor(b.build_load(Type::i64(), sptr, BRONZE_ABI_STRING_DATA_OFFSET),
                                 imm(b, static_cast<int64_t>(kStrTagBits)));
        b.build_br(str_flat, {buf});

        b.position_at_end(str_flat);
        Value* sflags = b.build_load(Type::i32(), data_str, BRONZE_ABI_STRING_FLAGS_OFFSET);
        Value* is_l1 = b.build_eq(b.build_and(sflags, b.build_iconst_i32(BRONZE_ABI_STRING_UTF16_BIT)),
                                  b.build_iconst_i32(0));
        Value* idx64 = b.build_zext_i64(idx);
        b.build_br_if(is_l1, str_l1, str_u16);

        b.position_at_end(str_l1);
        Value* c8 = b.build_zext_i64(b.build_load(Type::i8(), b.build_add(data_str, idx64),
                                                  BRONZE_ABI_STRING_DATA_OFFSET));
        b.build_br(merge, {b.build_bitcast_i64_f64(b.build_sitofp_f64_i64(c8))});

        b.position_at_end(str_u16);
        Value* c16 = b.build_zext_i64(b.build_load(Type::i16(), b.build_add(data_str, b.build_shl(idx64, imm(b, 1))),
                                                   BRONZE_ABI_STRING_DATA_OFFSET));
        b.build_br(merge, {b.build_bitcast_i64_f64(b.build_sitofp_f64_i64(c16))});
    }

    b.position_at_end(object);
    Value* ptr = b.build_lshr(b.build_shl(recv, imm(b, 16)), imm(b, 16));
    Value* header = b.build_load(Type::i32(), ptr, 0);
    if (array_method == ArrayMethod::None || array_method == ArrayMethod::CharCodeAt) {
        b.build_br_if(b.build_eq(header, b.build_iconst_i32(kPlainHeaderLow)), way0, helper);
    } else if (array_method == ArrayMethod::Call) {
        // `f.call(t, ...args)`: a function at the shape the site latched
        // for %Function.prototype.call% is called itself, with `t` as this
        // and the rest as its arguments; every other receiver, and a callee
        // compiled code may not enter, takes the method stub.
        BasicBlock* not_plain = b.append_block(p + "_notplain");
        BasicBlock* fn_test = b.append_block(p + "_fncall");
        b.position_at_end(object);
        b.build_br_if(b.build_eq(header, b.build_iconst_i32(kPlainHeaderLow)), way0, not_plain);
        b.position_at_end(not_plain);
        Value* latched = b.build_and(b.build_eq(word(0), imm(b, static_cast<int64_t>(kFunctionShapeLatch))),
                                     b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET),
                                                word(BRONZE_ABI_METHOD_IC_AUX_WORD)));
        Value* epoch_ok = b.build_eq(word(BRONZE_ABI_METHOD_IC_EPOCH_WORD),
                                     b.build_load(Type::i64(), tls(b), BRONZE_TLS_PROTO_EPOCH_OFF));
        Value* parent_ok = b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_FN_PARENT_OFFSET),
                                      imm(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS)));
        Value* fn_ok = b.build_and(b.build_eq(header, b.build_iconst_i32(kFunctionHeaderLow)),
                                   b.build_and(latched, b.build_and(epoch_ok, parent_ok)));
        b.build_br_if(fn_ok, fn_test, helper);
        b.position_at_end(fn_test);
        Value* fn = function_entry_test(b, recv, kCallMask, kCallBits, helper,
                                        b.build_iconst_i32(static_cast<int32_t>(argc - 1)));
        std::vector<Value*> call_args(args.begin() + 1, args.end());
        Value* call_argv = lowering->stage_argv(b, call_args);
        Value* this_arg = lowering->ensure_type(args[0], Type::i64(), b);
        b.build_br(merge, {enter_function(lowering, b, fn, this_arg, argc - 1, call_argv)});
    } else if (array_method == ArrayMethod::Apply) {
        // `f.apply(thisArg, argArr)`: a function at the shape the site
        // latched for %Function.prototype.apply% (while proto_epoch and default
        // [[Prototype]] hold) dispatches directly for 0/1 args or via
        // __bronze_fn_apply_stub for dense arrays.
        BasicBlock* not_plain = b.append_block(p + "_notplain");
        BasicBlock* fn_test = b.append_block(p + "_fnapply");
        b.position_at_end(object);
        b.build_br_if(b.build_eq(header, b.build_iconst_i32(kPlainHeaderLow)), way0, not_plain);
        b.position_at_end(not_plain);
        Value* latched = b.build_and(
            b.build_eq(word(0), imm(b, static_cast<int64_t>(kFunctionShapeLatch))),
            b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET),
                       word(BRONZE_ABI_METHOD_IC_AUX_WORD)));
        Value* epoch_ok = b.build_eq(word(BRONZE_ABI_METHOD_IC_EPOCH_WORD),
                                     b.build_load(Type::i64(), tls(b), BRONZE_TLS_PROTO_EPOCH_OFF));
        Value* parent_ok = b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_FN_PARENT_OFFSET),
                                      imm(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS)));
        Value* fn_ok = b.build_and(b.build_eq(header, b.build_iconst_i32(kFunctionHeaderLow)),
                                   b.build_and(latched, b.build_and(epoch_ok, parent_ok)));
        b.build_br_if(fn_ok, fn_test, helper);
        b.position_at_end(fn_test);
        if (argc <= 1) {
            Value* fn = function_entry_test(b, recv, kCallMask, kCallBits, helper, b.build_iconst_i32(0));
            Value* this_arg = argc == 0 ? imm(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS))
                                        : lowering->ensure_type(args[0], Type::i64(), b);
            Value* empty_argv = lowering->stage_argv(b, {});
            b.build_br(merge, {enter_function(lowering, b, fn, this_arg, uint32_t{0}, empty_argv)});
        } else {
            Value* this_arg = lowering->ensure_type(args[0], Type::i64(), b);
            Value* arg_arr = lowering->ensure_type(args[1], Type::i64(), b);
            b.build_br(merge, {b.build_call(lowering->module_sym(kFnApplyStub), Type::i64(),
                                            {recv, this_arg, arg_arr})});
        }
    } else {
        // `push(v)` / `pop()` on an Array: inline at the bare array shape
        // (il_elem_lowering.cpp), the method stub otherwise.
        BasicBlock* not_plain = b.append_block(p + "_notplain");
        BasicBlock* array = b.append_block(p + "_array");
        BasicBlock* push_grow = array_method == ArrayMethod::Push ? b.append_block(p + "_push_grow") : nullptr;
        if (push_grow) push_grow->set_cold();
        b.position_at_end(object);
        b.build_br_if(b.build_eq(header, b.build_iconst_i32(kPlainHeaderLow)), way0, not_plain);
        b.position_at_end(not_plain);
        b.build_br_if(b.build_eq(header, b.build_iconst_i32(kArrayHeaderLow)), array, helper);
        b.position_at_end(array);
        Value* r = nullptr;
        if (array_method == ArrayMethod::Push) {
            std::vector<Value*> push_vals;
            push_vals.reserve(args.size());
            for (Value* a : args) push_vals.push_back(lowering->ensure_type(a, Type::i64(), b));
            r = pl.lower_array_push_n(b, ptr, push_vals, helper, /*known_number=*/false,
                                      /*already_plain=*/false, push_grow);
            b.build_br(merge, {r});
            b.position_at_end(push_grow);
            if (push_vals.size() == 1) {
                b.build_br(merge, {b.build_call("bronze_array_push1", Type::i64(), {recv, push_vals[0]})});
            } else {
                Value* push_argv = lowering->stage_argv(b, args);
                b.build_br(merge, {b.build_call("bronze_array_push", Type::i64(),
                                                {imm(b, 0), recv, b.build_iconst_i32(static_cast<int32_t>(argc)),
                                                 push_argv})});
            }
        } else {
            r = pl.lower_array_pop(b, ptr, helper);
            b.build_br(merge, {r});
        }
    }

    b.position_at_end(way0);
    b.build_br_if(b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET), word(0)), direct, helper);

    // `(arity word ^ bit 31) <= argc`, unsigned, is the whole DIRECT form
    // test: no slot form, the direct bit, and no padding owed. The latch
    // records arity 0 for a compiled callee (rt_method_call.cpp,
    // directArityWord), whose wrapper pads itself.
    b.position_at_end(direct);
    Value* arity_word = word(BRONZE_ABI_METHOD_IC_ARITY_WORD);
    Value* entry_ok = b.build_ule(b.build_xor(arity_word, imm(b, static_cast<int64_t>(BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT))),
                                  staged ? b.build_zext_i64(staged->argc) : imm(b, argc));
    Value* epoch_ok = b.build_eq(word(BRONZE_ABI_METHOD_IC_EPOCH_WORD),
                                 b.build_load(Type::i64(), tls(b), BRONZE_TLS_PROTO_EPOCH_OFF));
    BasicBlock* enter = b.append_block(p + "_enter");
    b.position_at_end(direct);
    b.build_br_if(b.build_and(entry_ok, epoch_ok), enter, slot_test);
    b.position_at_end(enter);
    {
        Value* code = b.build_load(Type::ptr(), site.base, site.off + BRONZE_ABI_METHOD_IC_CODE_WORD * kWord);
        Value* env = word(BRONZE_ABI_METHOD_IC_ENV_WORD);
        Value* enter_argv = stage();
        b.build_br(merge, {enter_code(lowering, b, code, env, recv, count(), enter_argv)});
    }

    // Re-read at every call: receivers of one shape may hold different
    // functions in the slot.
    b.position_at_end(slot_test);
    b.build_br_if(b.build_uge(arity_word, imm(b, int64_t{1} << BRONZE_ABI_METHOD_IC_SLOT_SHIFT)), slot, helper);
    b.position_at_end(slot);
    {
        Value* slot_word = b.build_sub(b.build_lshr(arity_word, imm(b, BRONZE_ABI_METHOD_IC_SLOT_SHIFT)), imm(b, 1));
        Value* callee = pl.load_slot_br(b, ptr, slot_word);
        Value* fn = function_entry_test(b, callee, kCallMask, kCallBits, helper, count());
        Value* slot_argv = stage();
        b.build_br(merge, {enter_function(lowering, b, fn, recv, count(), slot_argv)});
    }

    b.position_at_end(helper);
    pl.slow_arm(b);
    Value* helper_argv = stage();
    b.build_br(merge, {b.build_call(lowering->module_sym(kMethodCallStub), Type::i64(),
                                    {recv, key_id, count(), helper_argv,
                                     pl.site_ptr(b, site)})});
    b.position_at_end(merge);
    return result;
}

// `new`: a vetted function with the direct-call bit and an instance shape
// gets its instance bump-allocated here (what bronze_construct's plain path
// makes) and its code entered with it as `this`; an object it returns
// replaces the instance (10.2.2 step 10). Everything else is bronze_construct.
Value* lower_construct_inline(IlLowering* lowering, Builder& b, Value* ctor, const std::vector<Value*>& args,
                              uint32_t slow_site, const StagedArgs* staged) {
    Value* argv = staged ? staged->argv : lowering->stage_argv(b, args);
    const auto count = [&] { return staged ? staged->argc : b.build_iconst_i32(static_cast<int32_t>(args.size())); };
    if (lowering->prop_lowering().cold_code()) {
        lowering->prop_lowering().slow_arm(b);
        return b.build_call("bronze_construct", Type::i64(), {ctor, count(), argv});
    }
    if (!staged && !lowering->has_pretenure_site(slow_site)) {
        if (Value* called = lowering->call_shared(b, SharedOp::Construct, {ctor}, {.args = {argv, static_cast<uint32_t>(args.size())}})) {
            return called;
        }
    }
    const std::string p = prefix_of(b, "new");
    BasicBlock* cur = b.current_block();
    BasicBlock* fast = b.append_block(p + "_fast");
    BasicBlock* slow = b.append_block(p + "_slow");
    BasicBlock* merge = b.append_block(p + "_merge");
    Value* result = b.add_block_param(merge, Type::i64());
    slow->set_cold();

    b.position_at_end(cur);
    // Keep `ctor` rooted across `bump_plain_object`: pretenuring calls
    // `bronze_alloc_pretenured` (a GC point) and the >4-slot fill loop has a
    // polled back-edge, so raw `fn` / `ctor` bits computed before allocation
    // must be re-derived from `ctor_root` afterwards (and on the slow path).
    Value* ctor_root = lowering->ensure_type(ctor, Type::tagged(), b);
    Value* fn = function_entry_test(b, ctor, kConstructMask, kConstructBits, slow);
    // The instance shape the runtime made (zero until the function's
    // prototype exists); its bare header sizes the instance.
    Value* shape = b.build_load(Type::i64(), fn, BRONZE_ABI_FN_INSTANCE_SHAPE_OFFSET);
    if (auto* li = shape->defining_instruction()) li->set_non_moving_load(true);
    Value* obj_bits =
        lowering->alloc_lowering().bump_plain_object(b, shape, b.build_ne(shape, imm(b, 0)), slow, fast, 0,
                                                     lowering->pretenure_site(b, slow_site),
                                                     lowering->alloc_memento(b, slow_site));
    // The instance is held tagged across the call, which may collect, and
    // read back after it for the result rule.
    Value* obj = lowering->ensure_type(obj_bits, Type::tagged(), b);
    Value* fn_live = b.build_xor(lowering->unbox_tagged(ctor_root, b), imm(b, static_cast<int64_t>(kObjectTagBits)));
    Value* ret = enter_function(lowering, b, fn_live, obj_bits, count(), argv);
    Value* self = lowering->unbox_tagged(obj, b);
    Value* ret_is_obj = b.build_ult(b.build_xor(ret, imm(b, static_cast<int64_t>(kObjectTagBits))), imm(b, kPayloadLimit));
    b.build_br(merge, {b.build_select(ret_is_obj, ret, self)});

    b.position_at_end(slow);
    lowering->prop_lowering().slow_arm(b);
    b.build_br(merge, {b.build_call("bronze_construct", Type::i64(),
                                    {lowering->unbox_tagged(ctor_root, b),
                                     count(), argv})});
    b.position_at_end(merge);
    return result;
}

// `super(...args)` in a derived constructor: 13.3.7.1, the base (the active
// function's [[Prototype]], FunctionHeader::parent) constructed on the
// receiver this construction already allocated. A base whose flags word says
// compiled code may enter it (the direct-call bit: its body never reads the
// new.target scope; not native, so neither bound, a wrapper nor a native
// base; with [[Construct]]; of the thread's realm) is entered here with the
// receiver as `this`, which is what the runtime's superConstruct does with
// it through FunctionHeader::call: no scope pushed, the realm the current
// one, a short list read as undefined by the callee's wrapper. The result
// rule is the same: the object the base returned, else the receiver.
// Anything else (a proxy, a bound or native base, %Function.prototype% of a
// `class extends null`, a base that reads new.target or calls super itself)
// is bronze_super_call_n's.
Value* lower_super_call_inline(IlLowering* lowering, Builder& b, Value* active, Value* this_val,
                               const std::vector<Value*>& args) {
    const uint32_t argc = static_cast<uint32_t>(args.size());
    Value* argv = lowering->stage_argv(b, args);
    Value* n = b.build_iconst_i32(static_cast<int32_t>(argc));
    if (lowering->prop_lowering().cold_code()) {
        return b.build_call("bronze_super_call_n", Type::i64(), {active, this_val, n, argv});
    }
    constexpr uint64_t kSuperMask = kRealmMask | BRONZE_ABI_FN_FLAG_DIRECT_CALL | BRONZE_ABI_FN_FLAG_NATIVE |
                                    BRONZE_ABI_FN_FLAG_CONSTRUCT;
    constexpr uint64_t kSuperBits = BRONZE_ABI_FN_FLAG_DIRECT_CALL | BRONZE_ABI_FN_FLAG_CONSTRUCT;
    const std::string p = prefix_of(b, "super");
    BasicBlock* cur = b.current_block();
    BasicBlock* slow = b.append_block(p + "_slow");
    BasicBlock* merge = b.append_block(p + "_merge");
    Value* result = b.add_block_param(merge, Type::i64());
    slow->set_cold();

    b.position_at_end(cur);
    // The active function is the class constructor's own binding: always a
    // function object (superConstructorOf).
    Value* active_ptr = b.build_xor(active, imm(b, static_cast<int64_t>(kObjectTagBits)));
    Value* base = b.build_load(Type::i64(), active_ptr, BRONZE_ABI_FN_PARENT_OFFSET);
    Value* fn = function_entry_test(b, base, kSuperMask, kSuperBits, slow);
    // The receiver is held tagged across the call, which may collect.
    Value* self_tagged = lowering->ensure_type(this_val, Type::tagged(), b);
    Value* code = b.build_load(Type::ptr(), fn, BRONZE_ABI_FN_CODE_OFFSET);
    Value* env = b.build_load(Type::i64(), fn, BRONZE_ABI_FN_ENV_OFFSET);
    Value* ret = enter_code(lowering, b, code, env, this_val, n, argv);
    Value* self = lowering->unbox_tagged(self_tagged, b);
    Value* ret_is_obj = b.build_ult(b.build_xor(ret, imm(b, static_cast<int64_t>(kObjectTagBits))), imm(b, kPayloadLimit));
    b.build_br(merge, {b.build_select(ret_is_obj, ret, self)});

    b.position_at_end(slow);
    b.build_br(merge, {b.build_call("bronze_super_call_n", Type::i64(), {active, this_val, n, argv})});
    b.position_at_end(merge);
    return result;
}

// `recv.apply(this, list)` with the list the first `count` of `args`: a
// function at the shape the site latched for %Function.prototype.apply% (as
// `call`'s inline path tests it) is entered with the values as its
// arguments, `count` of them, staged in the argv block; every other receiver,
// and a callee compiled code may not enter, gets the list made from the
// staged block (rooted) and the method stub called with (this, list). The
// receiver and `this` arrive tagged: the list's allocation may collect.
Value* lower_apply_args_inline(IlLowering* lowering, Builder& b, Value* recv, Value* this_val, Value* count,
                               Value* key_id, const std::vector<Value*>& args, uint32_t ic_index) {
    PropertyLoweringHelper& pl = lowering->prop_lowering();
    const IcSite site = pl.ic_site_ref(b, ic_index);
    Value* argv = lowering->stage_argv(b, args);
    // The count is a boxed Number no larger than args.size(): its double's integer.
    Value* argc = b.build_fptosi_i32(b.build_bitcast_f64_i64(lowering->ensure_type(count, Type::i64(), b)));
    const std::string p = prefix_of(b, "apply");
    BasicBlock* cur = b.current_block();
    BasicBlock* helper = b.append_block(p + "_helper");
    BasicBlock* merge = b.append_block(p + "_merge");
    Value* result = b.add_block_param(merge, Type::i64());
    helper->set_cold();
    if (!pl.cold_code()) {
        BasicBlock* object = b.append_block(p + "_object");
        BasicBlock* fn_test = b.append_block(p + "_fn");
        auto word = [&](int32_t w) { return b.build_load(Type::i64(), site.base, site.off + w * kWord); };
        b.position_at_end(cur);
        Value* raw = lowering->ensure_type(recv, Type::i64(), b);
        Value* ptr = b.build_xor(raw, imm(b, static_cast<int64_t>(kObjectTagBits)));
        b.build_br_if(b.build_ult(ptr, imm(b, kPayloadLimit)), object, helper);
        b.position_at_end(object);
        Value* header = b.build_load(Type::i32(), ptr, 0);
        Value* latched = b.build_and(b.build_eq(word(0), imm(b, static_cast<int64_t>(kFunctionShapeLatch))),
                                     b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET),
                                                word(BRONZE_ABI_METHOD_IC_AUX_WORD)));
        Value* epoch_ok = b.build_eq(word(BRONZE_ABI_METHOD_IC_EPOCH_WORD),
                                     b.build_load(Type::i64(), tls(b), BRONZE_TLS_PROTO_EPOCH_OFF));
        Value* parent_ok = b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_FN_PARENT_OFFSET),
                                      imm(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS)));
        Value* fn_ok = b.build_and(b.build_eq(header, b.build_iconst_i32(kFunctionHeaderLow)),
                                   b.build_and(latched, b.build_and(epoch_ok, parent_ok)));
        b.build_br_if(fn_ok, fn_test, helper);
        b.position_at_end(fn_test);
        Value* fn = function_entry_test(b, raw, kCallMask, kCallBits, helper, argc);
        b.build_br(merge, {enter_function(lowering, b, fn, lowering->ensure_type(this_val, Type::i64(), b), argc,
                                          argv)});
    } else {
        b.position_at_end(cur);
        b.build_br(helper, {});
    }

    b.position_at_end(helper);
    pl.slow_arm(b);
    Value* list = lowering->ensure_type(
        b.build_call("bronze_rest_args", Type::i64(), {argc, argv, b.build_iconst_i32(0)}), Type::tagged(), b);
    Value* call_argv = lowering->stage_argv(b, {this_val, list});
    b.build_br(merge, {b.build_call(lowering->module_sym(kMethodCallStub), Type::i64(),
                                    {lowering->ensure_type(recv, Type::i64(), b), key_id, b.build_iconst_i32(2),
                                     call_argv, pl.site_ptr(b, site)})});
    b.position_at_end(merge);
    return result;
}

}  // namespace il2mir

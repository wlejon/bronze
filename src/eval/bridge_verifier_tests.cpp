// Unit tests for Bronze IL -> Brass MIR bridge ABI invariants
// (codegen-brass/il2mir/il_bridge_verifier.cpp).

#include <string>

#include <brass/mir/builder.hpp>
#include <brass/mir/module.hpp>
#include <doctest/doctest.h>

#include "codegen-brass/il2mir/il_bridge_verifier.h"

using namespace brass;

namespace {

bool hasBridgeError(const il2mir::BridgeVerifyResult& r, std::string_view needle) {
    for (const auto& e : r.errors) {
        if (e.message.find(needle) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("Bridge Verifier: rejects uncanonicalized bitcast_i64_f64 in guard state_map") {
    Module mod("guard_nan");
    mod.add_external_symbol("foo__twin");
    Function* fn = mod.create_function("f", Type::i64(), {Type::f64()});
    Builder b(mod);
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    b.position_at_end(entry);
    Value* x = b.add_block_param(entry, Type::f64());
    Value* raw = b.build_bitcast_i64_f64(x);
    Value* cond = b.build_iconst_i32(0);
    Value* state[] = {raw};
    b.build_guard(cond, "foo__twin", Span<Value* const>(state, 1));
    b.build_ret(b.build_iconst_i64(0));
    fn->rebuild_cfg_predecessors();

    auto bad = il2mir::verify_bridge_function_detailed(*fn);
    CHECK_FALSE(bad.ok);
    CHECK(hasBridgeError(bad, "guard state_map"));
}

TEST_CASE("Bridge Verifier: requires alloca.tagged for staged Value buffers passed to runtime helpers") {
    // 1. Plain untagged alloca passed as argv to bronze_call_dynamic_n -> rejected.
    {
        Module mod("untagged_argv");
        mod.add_external_symbol("bronze_call_dynamic_n");
        Function* fn = mod.create_function("bad_argv", Type::i64(), {Type::i64(), Type::i64()});
        Builder b(mod);
        b.set_function(fn);
        BasicBlock* entry = b.append_block("entry");
        b.position_at_end(entry);
        Value* callee = b.add_block_param(entry, Type::i64());
        Value* self = b.add_block_param(entry, Type::i64());
        Value* argv = b.build_alloca(16, 8);  // untagged!
        Value* r = b.build_call("bronze_call_dynamic_n", Type::i64(),
                                {callee, self, b.build_iconst_i32(1), argv});
        b.build_ret(r);
        fn->rebuild_cfg_predecessors();

        auto bad = il2mir::verify_bridge_function_detailed(*fn);
        CHECK_FALSE(bad.ok);
        CHECK(hasBridgeError(bad, "alloca.tagged"));
    }

    // 2. Tagged alloca passed as argv to bronze_call_dynamic_n -> accepted.
    {
        Module mod("tagged_argv");
        mod.add_external_symbol("bronze_call_dynamic_n");
        Function* fn = mod.create_function("good_argv", Type::i64(), {Type::i64(), Type::i64()});
        Builder b(mod);
        b.set_function(fn);
        BasicBlock* entry = b.append_block("entry");
        b.position_at_end(entry);
        Value* callee = b.add_block_param(entry, Type::i64());
        Value* self = b.add_block_param(entry, Type::i64());
        Value* argv = b.build_alloca_tagged(2);
        Value* r = b.build_call("bronze_call_dynamic_n", Type::i64(),
                                {callee, self, b.build_iconst_i32(1), argv});
        b.build_ret(r);
        fn->rebuild_cfg_predecessors();

        auto good = il2mir::verify_bridge_function_detailed(*fn);
        CHECK(good.ok);
    }
}

TEST_CASE("Bridge Verifier: validates resume-twin (i32, ptr) -> R signature at module level") {
    auto buildMod = [](Type twinRet, bool wrongParams, bool markTwin = true) {
        Module mod("twin_sig");
        Function* twin = wrongParams
            ? mod.create_function("g__twin", twinRet, {Type::i64()})
            : mod.create_function("g__twin", twinRet, {Type::i32(), Type::ptr()});
        if (markTwin) twin->set_resume_twin(true);
        Builder b(mod);
        b.set_function(twin);
        BasicBlock* tb = b.append_block("entry");
        b.position_at_end(tb);
        if (wrongParams) {
            (void)b.add_block_param(tb, Type::i64());
        } else {
            (void)b.add_block_param(tb, Type::i32());
            (void)b.add_block_param(tb, Type::ptr());
        }
        if (twinRet == Type::i64()) b.build_ret(b.build_iconst_i64(0));
        else b.build_ret(b.build_fconst_f64(0.0));
        twin->rebuild_cfg_predecessors();

        Function* spec = mod.create_function("g$spec", Type::i64(), {});
        b.set_function(spec);
        BasicBlock* sb = b.append_block("entry");
        b.position_at_end(sb);
        Value* cond = b.build_iconst_i32(0);
        b.build_guard(cond, "g__twin", Span<Value* const>());
        b.build_ret(b.build_iconst_i64(1));
        spec->rebuild_cfg_predecessors();
        return mod;
    };

    {
        Module good = buildMod(Type::i64(), false);
        CHECK(il2mir::verify_bridge_module_detailed(good).ok);
    }
    {
        Module unmarked = buildMod(Type::i64(), false, false);
        auto r = il2mir::verify_bridge_module_detailed(unmarked);
        CHECK_FALSE(r.ok);
        CHECK(hasBridgeError(r, "not marked as a resume twin"));
    }
    {
        Module badParams = buildMod(Type::i64(), true);
        auto r = il2mir::verify_bridge_module_detailed(badParams);
        CHECK_FALSE(r.ok);
        CHECK(hasBridgeError(r, "resume-twin signature"));
    }
    {
        Module badRet = buildMod(Type::f64(), false);
        auto r = il2mir::verify_bridge_module_detailed(badRet);
        CHECK_FALSE(r.ok);
        CHECK(hasBridgeError(r, "return type does not match"));
    }
}

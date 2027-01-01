#include <doctest/doctest.h>

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "check/prove_il_mir_equiv.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "il/il.h"
#include "il/verifier.h"
#include "support/diagnostics.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/verify/sat_proof.hpp>

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace bronze;

namespace {

il::Function makeIlFn(const std::string& name,
                      std::vector<il::Param> params,
                      il::Type retType,
                      bool needsEnv = false) {
    il::Function fn;
    fn.name = name;
    fn.displayName = name;
    fn.params = std::move(params);
    fn.returnType = retType;
    fn.needsEnv = needsEnv;
    fn.valueCount = static_cast<uint32_t>(fn.params.size());
    return fn;
}

il::ValueId emit(il::Block& blk, il::Function& fn, il::Op op, il::Type ty,
                 std::vector<il::ValueId> ops = {}) {
    il::Instruction ins;
    ins.op = op;
    ins.type = ty;
    ins.operands = std::move(ops);
    if (ty != il::Type::Void && op != il::Op::Jump && op != il::Op::Branch &&
        op != il::Op::Ret && op != il::Op::Throw && op != il::Op::EnvSet &&
        op != il::Op::EnvInitTdz) {
        ins.result = fn.valueCount++;
    }
    const il::ValueId r = ins.result;
    blk.instructions.push_back(std::move(ins));
    return r;
}

il::ValueId emitBox(il::Block& blk, il::Function& fn, il::ValueId src, il::Type boxType) {
    il::Instruction ins;
    ins.op = il::Op::Box;
    ins.type = il::Type::Dynamic;
    ins.boxType = boxType;
    ins.operands = {src};
    ins.result = fn.valueCount++;
    const il::ValueId r = ins.result;
    blk.instructions.push_back(std::move(ins));
    return r;
}

void initBlocks(il::Function& fn, size_t n) {
    fn.blocks.resize(n);
    for (size_t i = 0; i < n; ++i) fn.blocks[i].id = static_cast<il::BlockId>(i);
}

std::unique_ptr<brass::Module> lowerModuleToMir(const il::Module& ilMod, bool enableMirOpts) {
    DiagnosticSink diags;
    if (!il::verify(ilMod, diags)) {
        std::cerr << "IL verify failed:\n";
        for (const auto& d : diags.all()) std::cerr << "  " << d.message << "\n";
        REQUIRE(false);
    }
    std::vector<std::string> names;
    names.reserve(ilMod.functions.size());
    for (size_t i = 0; i < ilMod.functions.size(); ++i) {
        names.push_back(ilMod.functions[i].name.empty() ? ("fn_" + std::to_string(i)) : ilMod.functions[i].name);
    }
    il2mir::BronzeModuleAST ast = codegen::lowerToBrassAst(ilMod, names);
    il2mir::TranslatorOptions topts;
    topts.enable_optimizations = enableMirOpts;
    topts.verify_lowered_module = true;
    topts.pin_tls_register = true;
    topts.per_thread_module_data = false;
    brass::DiagnosticReporter diag;
    il2mir::TranslationResult tr = il2mir::translate_bronze_ast(ast, topts, &diag);
    REQUIRE_MESSAGE(tr.success, tr.error_message.c_str());
    REQUIRE(tr.module != nullptr);
    return std::move(tr.module);
}

void verifyBothMirModes(const il::Module& ilMod,
                        const std::string& fnName,
                        const check::CertifiedIlTvOptions& opts,
                        size_t& lratCount) {
    const il::Function* ilFn = nullptr;
    for (const auto& f : ilMod.functions) {
        if (f.name == fnName) { ilFn = &f; break; }
    }
    REQUIRE(ilFn != nullptr);

    // Also prove IL == IL identity through rich pass TV.
    auto passCert = check::proveIlPassEquivCertified(ilMod, *ilFn, ilMod, *ilFn, opts);
    if (!passCert.is_equivalent()) {
        std::cerr << "Rich IL pass TV failed on " << fnName << ": " << passCert.equiv.diagnostic << "\n";
    }
    CHECK(passCert.is_equivalent());
    CHECK(passCert.independently_verified);
    std::string perr;
    CHECK_MESSAGE(check::verifyIlPassCertificate(ilMod, *ilFn, ilMod, *ilFn, passCert, opts, &perr), perr.c_str());

    for (bool mirOpts : {false, true}) {
        auto mirMod = lowerModuleToMir(ilMod, mirOpts);
        const brass::Function* mirFn = mirMod->get_function(fnName);
        REQUIRE(mirFn != nullptr);

        auto cert = check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, opts);
        if (!cert.is_equivalent()) {
            std::cerr << "Rich IL==MIR TV failed on " << fnName << " (mirOpts=" << mirOpts
                      << "): " << cert.equiv.diagnostic << "\n";
        }
        CHECK(cert.is_equivalent());
        CHECK(cert.independently_verified);
        CHECK((cert.cert_kind == brass::verify::ProofCertificateKind::LratSatProof ||
               cert.cert_kind == brass::verify::ProofCertificateKind::ConstantFalse));
        if (cert.cert_kind == brass::verify::ProofCertificateKind::LratSatProof && cert.proof_steps_checked > 0) {
            ++lratCount;
        }
        std::string merr;
        CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(ilMod, *ilFn, *mirFn, cert, opts, &merr), merr.c_str());
    }
}

il::Module buildDynamicTagModule() {
    il::Module mod;
    mod.keyConstants.push_back("");

    // classify(x): returns 1 if typeof x === "number", 2 if "boolean",
    // 3 if "undefined", 4 if "object" (which is true iff x === null for primitives), else 99.
    il::Function fn = makeIlFn("classify_dyn", {{"x", il::Type::Dynamic}}, il::Type::Dynamic);
    initBlocks(fn, 9);
    auto makeTypeOf = [&](il::Block& b, int32_t kind) {
        il::Instruction ins;
        ins.op = il::Op::TypeOfIs;
        ins.type = il::Type::Bool;
        ins.immI32 = kind;
        ins.operands = {0};
        ins.result = fn.valueCount++;
        b.instructions.push_back(std::move(ins));
        return fn.valueCount - 1;
    };
    auto makeBr = [&](il::Block& b, il::ValueId cond, il::BlockId t, il::BlockId f) {
        il::Instruction br;
        br.op = il::Op::Branch;
        br.operands = {cond};
        br.target = {t, {}};
        br.elseTarget = {f, {}};
        b.instructions.push_back(std::move(br));
    };
    auto makeRetConst = [&](il::Block& b, double v) {
        il::Instruction c;
        c.op = il::Op::ConstF64;
        c.type = il::Type::F64;
        c.immF64 = v;
        c.result = fn.valueCount++;
        il::ValueId cv = c.result;
        b.instructions.push_back(std::move(c));
        il::ValueId boxed = emitBox(b, fn, cv, il::Type::F64);
        emit(b, fn, il::Op::Ret, il::Type::Void, {boxed});
    };

    il::ValueId isNum = makeTypeOf(fn.blocks[0], il::kTypeOfNumber);
    makeBr(fn.blocks[0], isNum, 1, 2);
    makeRetConst(fn.blocks[1], 1.0);

    il::ValueId isBool = makeTypeOf(fn.blocks[2], il::kTypeOfBoolean);
    makeBr(fn.blocks[2], isBool, 3, 4);
    makeRetConst(fn.blocks[3], 2.0);

    il::ValueId isUndef = makeTypeOf(fn.blocks[4], il::kTypeOfUndefined);
    makeBr(fn.blocks[4], isUndef, 5, 6);
    makeRetConst(fn.blocks[5], 3.0);

    il::ValueId isObj = makeTypeOf(fn.blocks[6], il::kTypeOfObject);
    makeBr(fn.blocks[6], isObj, 7, 8);
    makeRetConst(fn.blocks[7], 4.0);
    makeRetConst(fn.blocks[8], 99.0);

    mod.functions.push_back(std::move(fn));

    // nullish_coalesce(x): x == null ? 42 : (x === undefined ? 1 : (x === null ? 2 : 3))
    // Exercises LooseEq against null, StrictEq against undefined/null/self, and IsNullish.
    il::Function fn2 = makeIlFn("nullish_check", {{"x", il::Type::Dynamic}}, il::Type::Dynamic);
    initBlocks(fn2, 3);
    il::ValueId nVal = emit(fn2.blocks[0], fn2, il::Op::ConstNull, il::Type::Dynamic);
    il::ValueId eqNull = emit(fn2.blocks[0], fn2, il::Op::LooseEq, il::Type::Bool, {0, nVal});
    il::ValueId isN = emit(fn2.blocks[0], fn2, il::Op::IsNullish, il::Type::Bool, {0});
    il::ValueId same = emit(fn2.blocks[0], fn2, il::Op::CmpEq, il::Type::Bool, {eqNull, isN});
    il::Instruction br;
    br.op = il::Op::Branch;
    br.operands = {same};
    br.target = {1, {}};
    br.elseTarget = {2, {}};
    fn2.blocks[0].instructions.push_back(std::move(br));
    il::ValueId tVal = emit(fn2.blocks[1], fn2, il::Op::ConstBool, il::Type::Bool, {});
    fn2.blocks[1].instructions.back().immI32 = 1;
    il::ValueId tBox = emitBox(fn2.blocks[1], fn2, tVal, il::Type::Bool);
    emit(fn2.blocks[1], fn2, il::Op::Ret, il::Type::Void, {tBox});
    il::ValueId fVal = emit(fn2.blocks[2], fn2, il::Op::ConstBool, il::Type::Bool, {});
    fn2.blocks[2].instructions.back().immI32 = 0;
    il::ValueId fBox = emitBox(fn2.blocks[2], fn2, fVal, il::Type::Bool);
    emit(fn2.blocks[2], fn2, il::Op::Ret, il::Type::Void, {fBox});
    mod.functions.push_back(std::move(fn2));

    // strict_eq_dyn(a, b): returns a === b boxed as Dynamic.
    il::Function fn3 = makeIlFn("strict_eq_dyn",
                                {{"a", il::Type::Dynamic}, {"b", il::Type::Dynamic}},
                                il::Type::Dynamic);
    initBlocks(fn3, 1);
    il::ValueId eq = emit(fn3.blocks[0], fn3, il::Op::StrictEq, il::Type::Bool, {0, 1});
    il::ValueId beq = emitBox(fn3.blocks[0], fn3, eq, il::Type::Bool);
    emit(fn3.blocks[0], fn3, il::Op::Ret, il::Type::Void, {beq});
    mod.functions.push_back(std::move(fn3));

    return mod;
}

il::Module buildEnvModule() {
    il::Module mod;
    mod.keyConstants.push_back("");
    mod.keyConstants.push_back("x");

    // env_accum(env, delta): reads depth=1,index=0; adds delta; writes depth=0,index=0; returns new value.
    il::Function fn = makeIlFn("env_accum", {{"__env", il::Type::Dynamic}, {"delta", il::Type::I32}},
                               il::Type::Dynamic, /*needsEnv=*/true);
    initBlocks(fn, 1);
    il::Instruction eg;
    eg.op = il::Op::EnvGet;
    eg.type = il::Type::Dynamic;
    eg.operands = {0};
    eg.envDepth = 1;
    eg.envIndex = 0;
    eg.result = fn.valueCount++;
    il::ValueId oldDyn = eg.result;
    fn.blocks[0].instructions.push_back(std::move(eg));

    il::ValueId oldF = emit(fn.blocks[0], fn, il::Op::UnboxF64, il::Type::F64, {oldDyn});
    il::ValueId deltaF = emit(fn.blocks[0], fn, il::Op::I32ToF64, il::Type::F64, {1});
    il::ValueId sum = emit(fn.blocks[0], fn, il::Op::Add, il::Type::F64, {oldF, deltaF});
    il::ValueId sumDyn = emitBox(fn.blocks[0], fn, sum, il::Type::F64);

    il::Instruction es;
    es.op = il::Op::EnvSet;
    es.type = il::Type::Void;
    es.operands = {0, sumDyn};
    es.envDepth = 0;
    es.envIndex = 0;
    fn.blocks[0].instructions.push_back(std::move(es));
    emit(fn.blocks[0], fn, il::Op::Ret, il::Type::Void, {sumDyn});
    mod.functions.push_back(std::move(fn));

    // env_tdz_read(env): returns EnvGetTdz(env, 0, 0).
    il::Function fn2 = makeIlFn("env_tdz_read", {{"__env", il::Type::Dynamic}},
                                il::Type::Dynamic, /*needsEnv=*/true);
    initBlocks(fn2, 1);
    il::Instruction td;
    td.op = il::Op::EnvGetTdz;
    td.type = il::Type::Dynamic;
    td.operands = {0};
    td.envDepth = 0;
    td.envIndex = 0;
    td.keyIndex = 1;
    td.result = fn2.valueCount++;
    il::ValueId tdVal = td.result;
    fn2.blocks[0].instructions.push_back(std::move(td));
    emit(fn2.blocks[0], fn2, il::Op::Ret, il::Type::Void, {tdVal});
    mod.functions.push_back(std::move(fn2));

    return mod;
}

il::Module buildExceptionModule() {
    il::Module mod;
    mod.keyConstants.push_back("");
    mod.keyConstants.push_back("slot");

    // helper_may_throw(env, x): sets env[0,0]=x; if x < 0 throws x; else returns x + 1.
    il::Function helper = makeIlFn("helper_may_throw",
                                   {{"__env", il::Type::Dynamic}, {"x", il::Type::I32}},
                                   il::Type::Dynamic, /*needsEnv=*/true);
    initBlocks(helper, 3);
    il::ValueId xF = emit(helper.blocks[0], helper, il::Op::I32ToF64, il::Type::F64, {1});
    il::ValueId xDyn = emitBox(helper.blocks[0], helper, xF, il::Type::F64);
    il::Instruction es;
    es.op = il::Op::EnvSet;
    es.type = il::Type::Void;
    es.operands = {0, xDyn};
    es.envDepth = 0;
    es.envIndex = 0;
    helper.blocks[0].instructions.push_back(std::move(es));

    il::Instruction zeroI;
    zeroI.op = il::Op::ConstI32;
    zeroI.type = il::Type::I32;
    zeroI.immI32 = 0;
    zeroI.result = helper.valueCount++;
    il::ValueId zId = zeroI.result;
    helper.blocks[0].instructions.push_back(std::move(zeroI));

    il::ValueId isNeg = emit(helper.blocks[0], helper, il::Op::CmpLt, il::Type::Bool, {1, zId});
    il::Instruction br;
    br.op = il::Op::Branch;
    br.operands = {isNeg};
    br.target = {1, {}};
    br.elseTarget = {2, {}};
    helper.blocks[0].instructions.push_back(std::move(br));

    emit(helper.blocks[1], helper, il::Op::Throw, il::Type::Void, {xDyn});

    il::Instruction oneF;
    oneF.op = il::Op::ConstF64;
    oneF.type = il::Type::F64;
    oneF.immF64 = 1.0;
    oneF.result = helper.valueCount++;
    il::ValueId oneId = oneF.result;
    helper.blocks[2].instructions.push_back(std::move(oneF));
    il::ValueId xp1 = emit(helper.blocks[2], helper, il::Op::Add, il::Type::F64, {xF, oneId});
    il::ValueId xp1Dyn = emitBox(helper.blocks[2], helper, xp1, il::Type::F64);
    emit(helper.blocks[2], helper, il::Op::Ret, il::Type::Void, {xp1Dyn});
    mod.functions.push_back(std::move(helper));

    // catch_invoke(env, x): try { return helper_may_throw(env, x); } catch (e) { return -e; }
    il::Function caller = makeIlFn("catch_invoke",
                                   {{"__env", il::Type::Dynamic}, {"x", il::Type::I32}},
                                   il::Type::Dynamic, /*needsEnv=*/true);
    initBlocks(caller, 2);
    caller.blocks[0].handler = 1;
    il::Instruction call;
    call.op = il::Op::Call;
    call.type = il::Type::Dynamic;
    call.calleeIndex = 0;
    call.callEnvHops = 0;
    call.operands = {0, 1};
    call.result = caller.valueCount++;
    il::ValueId callRes = call.result;
    caller.blocks[0].instructions.push_back(std::move(call));
    emit(caller.blocks[0], caller, il::Op::Ret, il::Type::Void, {callRes});

    il::ValueId exc = emit(caller.blocks[1], caller, il::Op::ExcTake, il::Type::Dynamic);
    il::ValueId excF = emit(caller.blocks[1], caller, il::Op::UnboxF64, il::Type::F64, {exc});
    il::ValueId negF = emit(caller.blocks[1], caller, il::Op::Neg, il::Type::F64, {excF});
    il::ValueId negDyn = emitBox(caller.blocks[1], caller, negF, il::Type::F64);
    emit(caller.blocks[1], caller, il::Op::Ret, il::Type::Void, {negDyn});
    mod.functions.push_back(std::move(caller));

    // uncaught_invoke(env, x): directly calls helper_may_throw(env, x) without a handler.
    il::Function uncaught = makeIlFn("uncaught_invoke",
                                     {{"__env", il::Type::Dynamic}, {"x", il::Type::I32}},
                                     il::Type::Dynamic, /*needsEnv=*/true);
    initBlocks(uncaught, 1);
    il::Instruction ucall;
    ucall.op = il::Op::Call;
    ucall.type = il::Type::Dynamic;
    ucall.calleeIndex = 0;
    ucall.callEnvHops = 0;
    ucall.operands = {0, 1};
    ucall.result = uncaught.valueCount++;
    il::ValueId ures = ucall.result;
    uncaught.blocks[0].instructions.push_back(std::move(ucall));
    emit(uncaught.blocks[0], uncaught, il::Op::Ret, il::Type::Void, {ures});
    mod.functions.push_back(std::move(uncaught));

    return mod;
}

}  // namespace

TEST_CASE("Rich Bronze IL == Brass MIR TV: NaN-boxed dynamic primitives + negative mutations") {
    il::Module mod = buildDynamicTagModule();
    size_t lratCount = 0;

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -1000;
    opts.domainMax = 1000;
    opts.dynamicParams = {{0, true, true, true, true}};

    verifyBothMirModes(mod, "classify_dyn", opts, lratCount);
    verifyBothMirModes(mod, "nullish_check", opts, lratCount);

    check::CertifiedIlTvOptions eqOpts = opts;
    eqOpts.dynamicParams = {{0, true, true, true, true}, {1, true, true, true, true}};
    verifyBothMirModes(mod, "strict_eq_dyn", eqOpts, lratCount);
    CHECK(lratCount > 0);

    // Negative mutation: corrupt kNullTag -> kUndefinedTag inside `classify_dyn` MIR.
    auto badMir = lowerModuleToMir(mod, false);
    brass::Function* badFn = badMir->get_function("classify_dyn");
    REQUIRE(badFn != nullptr);
    const il::Function& ilFn = mod.functions[0];
    auto goodMir = lowerModuleToMir(mod, false);
    auto goodCert = check::proveIlToBrassMirEquivCertified(mod, ilFn, *goodMir->get_function("classify_dyn"), opts);
    REQUIRE(goodCert.is_equivalent());

    bool mutated = false;
    for (auto* bb : badFn->blocks()) {
        for (auto* ins = bb->head(); ins; ins = ins->next()) {
            if (ins->opcode() == brass::Opcode::iconst_i64 &&
                static_cast<uint64_t>(ins->imm_i64()) == BRONZE_ABI_NULL_BITS) {
                ins->set_imm_i64(static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS));
                mutated = true;
                break;
            }
        }
        if (mutated) break;
    }
    REQUIRE(mutated);
    CHECK(check::proveIlToBrassMirEquivCertified(mod, ilFn, *badFn, opts).equiv.is_counterexample());
    std::string err;
    CHECK_FALSE(check::verifyIlToBrassMirCertificate(mod, ilFn, *badFn, goodCert, opts, &err));
    CHECK_FALSE(err.empty());
}

TEST_CASE("Rich Bronze IL == Brass MIR TV: closure env records, TDZ checks + negative mutations") {
    il::Module mod = buildEnvModule();
    size_t lratCount = 0;

    check::CertifiedIlTvOptions envOpts;
    envOpts.floatMode = true;
    envOpts.preferLratOnly = true;
    envOpts.retainSatProof = true;
    envOpts.domainMin = -1000;
    envOpts.domainMax = 1000;
    envOpts.envSlots = {{0, 0, true, false}, {1, 0, true, false}};
    verifyBothMirModes(mod, "env_accum", envOpts, lratCount);

    // TDZ initialized slot: proves no throw and matches slot value.
    check::CertifiedIlTvOptions tdzInitOpts = envOpts;
    tdzInitOpts.envSlots = {{0, 0, true, true}};
    verifyBothMirModes(mod, "env_tdz_read", tdzInitOpts, lratCount);

    // TDZ uninitialized slot: proves both IL and MIR throw TDZ ReferenceError!
    check::CertifiedIlTvOptions tdzUninitOpts = envOpts;
    tdzUninitOpts.envSlots = {{0, 0, false, true}};
    tdzUninitOpts.allowExceptions = true;
    verifyBothMirModes(mod, "env_tdz_read", tdzUninitOpts, lratCount);
    CHECK(lratCount > 0);

    // Negative mutation: corrupt env slot offset (+16 -> +24) in `env_accum`.
    auto badMir = lowerModuleToMir(mod, false);
    brass::Function* badFn = badMir->get_function("env_accum");
    REQUIRE(badFn != nullptr);
    bool mutated = false;
    for (auto* bb : badFn->blocks()) {
        for (auto* ins = bb->head(); ins; ins = ins->next()) {
            if (ins->opcode() == brass::Opcode::load && ins->offset() == BRONZE_ABI_ENV_SLOTS_OFFSET) {
                ins->set_offset(BRONZE_ABI_ENV_SLOTS_OFFSET + 8);
                mutated = true;
                break;
            }
        }
        if (mutated) break;
    }
    REQUIRE(mutated);
    CHECK(check::proveIlToBrassMirEquivCertified(mod, mod.functions[0], *badFn, envOpts).equiv.is_counterexample());

    // Negative mutation: corrupt BRONZE_ABI_UNINITIALIZED_BITS in `env_tdz_read`.
    auto badTdzMir = lowerModuleToMir(mod, false);
    brass::Function* badTdzFn = badTdzMir->get_function("env_tdz_read");
    REQUIRE(badTdzFn != nullptr);
    bool tdzMutated = false;
    for (auto* bb : badTdzFn->blocks()) {
        for (auto* ins = bb->head(); ins; ins = ins->next()) {
            if (ins->opcode() == brass::Opcode::iconst_i64 &&
                static_cast<uint64_t>(ins->imm_i64()) == BRONZE_ABI_UNINITIALIZED_BITS) {
                ins->set_imm_i64(static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS));
                tdzMutated = true;
                break;
            }
        }
        if (tdzMutated) break;
    }
    REQUIRE(tdzMutated);
    CHECK(check::proveIlToBrassMirEquivCertified(mod, mod.functions[1], *badTdzFn, tdzUninitOpts).equiv.is_counterexample());

    // Negative mutation on rich IL pass TV: replacing EnvGetTdz with EnvGet on uninitialized slot is rejected.
    il::Module badPassMod = mod;
    badPassMod.functions[1].blocks[0].instructions[0].op = il::Op::EnvGet;
    CHECK(check::proveIlPassEquivCertified(mod, mod.functions[1], badPassMod, badPassMod.functions[1], tdzUninitOpts).equiv.status ==
          brass::verify::EquivStatus::Unsupported);

    // Negative mutation on rich IL pass TV: mutating ConstNull -> ConstUndefined in nullish_check -> Counterexample!
    il::Module dynMod = buildDynamicTagModule();
    il::Module badDynMod = dynMod;
    bool nullMut = false;
    for (auto& ins : badDynMod.functions[1].blocks[0].instructions) {
        if (ins.op == il::Op::ConstNull) {
            ins.op = il::Op::ConstUndefined;
            nullMut = true;
            break;
        }
    }
    REQUIRE(nullMut);
    check::CertifiedIlTvOptions passDynOpts = envOpts;
    passDynOpts.envSlots.clear();
    passDynOpts.dynamicParams = {{0, true, true, true, true}};
    // Note: nullish_check treats null and undefined identically under == null, so mutate LooseEq -> StrictEq instead!
    badDynMod = dynMod;
    bool eqMut = false;
    for (auto& ins : badDynMod.functions[1].blocks[0].instructions) {
        if (ins.op == il::Op::LooseEq) {
            ins.op = il::Op::StrictEq;
            eqMut = true;
            break;
        }
    }
    REQUIRE(eqMut);
    CHECK(check::proveIlPassEquivCertified(dynMod, dynMod.functions[1], badDynMod, badDynMod.functions[1], passDynOpts).equiv.is_counterexample());

    // TDZ thrown inside a called/invoked helper (regression test for nested incomplete masking).
    il::Module tdzCallMod;
    tdzCallMod.keyConstants.push_back("");
    tdzCallMod.keyConstants.push_back("y");
    il::Function tdzCallee = makeIlFn("tdz_callee", {{"__env", il::Type::Dynamic}},
                                      il::Type::Dynamic, /*needsEnv=*/true);
    initBlocks(tdzCallee, 1);
    {
        il::Instruction td;
        td.op = il::Op::EnvGetTdz;
        td.type = il::Type::Dynamic;
        td.operands = {0};
        td.envDepth = 0;
        td.envIndex = 0;
        td.keyIndex = 1;
        td.result = tdzCallee.valueCount++;
        il::ValueId v = td.result;
        tdzCallee.blocks[0].instructions.push_back(std::move(td));
        emit(tdzCallee.blocks[0], tdzCallee, il::Op::Ret, il::Type::Void, {v});
    }
    tdzCallMod.functions.push_back(std::move(tdzCallee));
    il::Function tdzCaller = makeIlFn("tdz_caller_invoke", {{"__env", il::Type::Dynamic}},
                                      il::Type::Dynamic, /*needsEnv=*/true);
    initBlocks(tdzCaller, 2);
    tdzCaller.blocks[0].handler = 1;
    {
        il::Instruction c;
        c.op = il::Op::Call;
        c.type = il::Type::Dynamic;
        c.calleeIndex = 0;
        c.callEnvHops = 0;
        c.operands = {0};
        c.result = tdzCaller.valueCount++;
        il::ValueId r = c.result;
        tdzCaller.blocks[0].instructions.push_back(std::move(c));
        emit(tdzCaller.blocks[0], tdzCaller, il::Op::Ret, il::Type::Void, {r});
        il::ValueId e = emit(tdzCaller.blocks[1], tdzCaller, il::Op::ExcTake, il::Type::Dynamic);
        emit(tdzCaller.blocks[1], tdzCaller, il::Op::Throw, il::Type::Void, {e});
    }
    tdzCallMod.functions.push_back(std::move(tdzCaller));
    verifyBothMirModes(tdzCallMod, "tdz_caller_invoke", tdzUninitOpts, lratCount);

    // EnvInitTdz followed by EnvGetTdz throws on uninitialized slot.
    il::Module initTdzMod;
    initTdzMod.keyConstants.push_back("");
    initTdzMod.keyConstants.push_back("z");
    il::Function initTdzFn = makeIlFn("env_init_then_tdz", {{"__env", il::Type::Dynamic}},
                                      il::Type::Dynamic, /*needsEnv=*/true);
    initBlocks(initTdzFn, 1);
    {
        il::Instruction init;
        init.op = il::Op::EnvInitTdz;
        init.type = il::Type::Void;
        init.operands = {0};
        init.envDepth = 0;
        init.envIndex = 0;
        initTdzFn.blocks[0].instructions.push_back(std::move(init));
        il::Instruction td;
        td.op = il::Op::EnvGetTdz;
        td.type = il::Type::Dynamic;
        td.operands = {0};
        td.envDepth = 0;
        td.envIndex = 0;
        td.keyIndex = 1;
        td.result = initTdzFn.valueCount++;
        il::ValueId v = td.result;
        initTdzFn.blocks[0].instructions.push_back(std::move(td));
        emit(initTdzFn.blocks[0], initTdzFn, il::Op::Ret, il::Type::Void, {v});
    }
    initTdzMod.functions.push_back(std::move(initTdzFn));
    check::CertifiedIlTvOptions initTdzOpts = envOpts;
    initTdzOpts.envSlots = {{0, 0, true, true}};
    initTdzOpts.allowExceptions = true;
    verifyBothMirModes(initTdzMod, "env_init_then_tdz", initTdzOpts, lratCount);
}

TEST_CASE("Rich Bronze IL == Brass MIR TV: invoke/landing_pad/throw + env state + negative mutation") {
    il::Module mod = buildExceptionModule();
    size_t lratCount = 0;

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -1000;
    opts.domainMax = 1000;
    opts.envSlots = {{0, 0, true, false}};
    opts.allowExceptions = true;

    verifyBothMirModes(mod, "helper_may_throw", opts, lratCount);
    verifyBothMirModes(mod, "catch_invoke", opts, lratCount);
    verifyBothMirModes(mod, "uncaught_invoke", opts, lratCount);
    CHECK(lratCount > 0);

    // Negative mutation: corrupt `add` -> `sub` inside `helper_may_throw` normal return
    // AND corrupt `throw` payload in a second mutant -> both must return Counterexample!
    auto badMir = lowerModuleToMir(mod, false);
    brass::Function* badHelperAdd = badMir->get_function("helper_may_throw");
    REQUIRE(badHelperAdd != nullptr);
    bool addMut = false;
    for (auto* bb : badHelperAdd->blocks()) {
        for (auto* ins = bb->head(); ins; ins = ins->next()) {
            if (ins->opcode() == brass::Opcode::add && ins->type() == brass::Type::f64()) {
                ins->set_opcode(brass::Opcode::sub);
                addMut = true;
                break;
            }
        }
        if (addMut) break;
    }
    REQUIRE(addMut);
    CHECK(check::proveIlToBrassMirEquivCertified(mod, mod.functions[0], *badHelperAdd, opts).equiv.is_counterexample());

    auto badMir2 = lowerModuleToMir(mod, false);
    brass::Function* badHelper = badMir2->get_function("helper_may_throw");
    REQUIRE(badHelper != nullptr);
    bool threwMut = false;
    for (auto* bb : badHelper->blocks()) {
        for (auto* ins = bb->head(); ins; ins = ins->next()) {
            if (ins->opcode() == brass::Opcode::throw_) {
                ins->set_operand(0, badHelper->entry_block()->param(0));
                threwMut = true;
                break;
            }
        }
        if (threwMut) break;
    }
    REQUIRE(threwMut);
    CHECK(check::proveIlToBrassMirEquivCertified(mod, mod.functions[0], *badHelper, opts).equiv.is_counterexample());
}

TEST_CASE("Rich Bronze IL TV: rejects zero-operand box.str without crashing") {
    il::Module mod;
    mod.keyConstants.push_back("hello");

    il::Function fn = makeIlFn("box_str_fn", {{"x", il::Type::Dynamic}}, il::Type::Dynamic, /*needsEnv=*/false);
    initBlocks(fn, 1);
    il::Instruction bs;
    bs.op = il::Op::Box;
    bs.type = il::Type::Dynamic;
    bs.boxType = il::Type::Str;
    bs.keyIndex = 0;
    bs.result = fn.valueCount++;
    il::ValueId sId = bs.result;
    fn.blocks[0].instructions.push_back(std::move(bs));
    emit(fn.blocks[0], fn, il::Op::Ret, il::Type::Void, {sId});
    mod.functions.push_back(std::move(fn));

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.dynamicParams = {{0, true, true, true, true}};

    auto passRes = check::proveIlPassEquivCertified(mod, mod.functions[0], mod, mod.functions[0], opts);
    CHECK(passRes.equiv.status == brass::verify::EquivStatus::Unsupported);

    auto mir = lowerModuleToMir(mod, false);
    brass::Function* mirFn = mir->get_function("box_str_fn");
    REQUIRE(mirFn != nullptr);
    auto mirRes = check::proveIlToBrassMirEquivCertified(mod, mod.functions[0], *mirFn, opts);
    CHECK(mirRes.equiv.status == brass::verify::EquivStatus::Unsupported);
}

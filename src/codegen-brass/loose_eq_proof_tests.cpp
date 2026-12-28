#include <doctest/doctest.h>

#include "check/prove_equiv.h"
#include "check/prove_loose_eq.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "il/il.h"
#include "opt/pipeline/pipeline.h"
#include "runtime/value.h"
#include "support/diagnostics.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace bronze;
using check::EqualityProof;
using check::LooseEqWorld;
using check::SymValue;

namespace {

void report(const std::string& name, const EqualityProof& p, std::chrono::steady_clock::time_point since) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since);
    MESSAGE(name << ": " << p.stats.paths << " paths, " << p.stats.queries << " queries, " << p.stats.ruledOut
                 << " ways ruled out, " << p.stats.proofSteps << " proof steps checked, " << p.stats.undecided
                 << " undecided, " << ms.count() << " ms " << p.failure);
}

std::unique_ptr<brass::Module> compile(const char* source, bool optimized, il::Module& il) {
    std::string err;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(source, "loose_eq.js", il, &err), err);
    if (optimized) {
        DiagnosticSink diags;
        opt::OptimizeOptions opts;
        opts.verify = true;
        opts.diags = &diags;
        REQUIRE(opt::optimizeModule(il, nullptr, opts).ok);
    }
    std::vector<std::string> names;
    for (size_t i = 0; i < il.functions.size(); ++i) {
        names.push_back(il.functions[i].name.empty() ? "fn_" + std::to_string(i) : il.functions[i].name);
    }
    il2mir::TranslatorOptions topts;
    topts.enable_optimizations = optimized;
    topts.pin_tls_register = true;
    topts.per_thread_module_data = false;
    brass::DiagnosticReporter diag;
    il2mir::TranslationResult tr = il2mir::translate_bronze_ast(codegen::lowerToBrassAst(il, names), topts, &diag);
    REQUIRE_MESSAGE(tr.success, tr.error_message);
    return std::move(tr.module);
}

const il::Function* findIl(const il::Module& il, const std::string& name) {
    for (const auto& f : il.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) return &f;
    }
    return nullptr;
}

const brass::Function* findMir(const brass::Module& mir, const il::Function& f) {
    const brass::Function* found = mir.get_function(f.name);
    return found || f.displayName.empty() ? found : mir.get_function(f.displayName);
}

struct Case {
    const char* name;
    check::EqualityMeaning meaning;
};

SymValue constant(LooseEqWorld& w, Value v) { return w.value(w.context().make_const(v.rawBits(), 64)); }

constexpr const char* kSource = R"JS(
function eq(a, b) { return a == b; }
function ne(a, b) { return a != b; }
function branch(a, b) { if (a == b) return true; return false; }
function self(a) { return a == a; }
function isNull(a) { return a == null; }
function undefinedIs(a) { return undefined == a; }
function isTrue(a) { return a == true; }
function falseIs(a) { return false == a; }
function isZero(a) { return a == 0; }
function oneIs(a) { return 1 == a; }
function isNaN_(a) { return a == NaN; }
function strict(a, b) { return a === b; }
)JS";

const std::vector<Case>& cases() {
    using V = std::vector<SymValue>;
    static const std::vector<Case> all = {
        {"eq", [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[1]); }},
        {"ne", [](LooseEqWorld& w, const V& v) { return !w.isLooselyEqual(v[0], v[1]); }},
        {"branch", [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[1]); }},
        {"self", [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[0]); }},
        {"isNull", [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(v[0], constant(w, Value::fromNull())); }},
        {"undefinedIs",
         [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(constant(w, Value::fromUndefined()), v[0]); }},
        {"isTrue", [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(v[0], constant(w, Value::fromBool(true))); }},
        {"falseIs",
         [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(constant(w, Value::fromBool(false)), v[0]); }},
        {"isZero", [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(v[0], w.number(0.0)); }},
        {"oneIs", [](LooseEqWorld& w, const V& v) { return w.isLooselyEqual(w.number(1.0), v[0]); }},
        {"isNaN_",
         [](LooseEqWorld& w, const V& v) {
             return w.isLooselyEqual(v[0], w.value(w.context().make_const(kCanonicalNaNBits, 64)));
         }},
        {"strict", [](LooseEqWorld& w, const V& v) { return w.isStrictlyEqual(v[0], v[1]); }},
    };
    return all;
}

}  // namespace

TEST_CASE("== proof: the symbolic value answers its tests as runtime::Value does") {
    using namespace brass::verify;
    using bronze::Value;
    BVContext ctx;
    const auto x = ctx.make_var("x", 64);
    check::PathExplorer explorer(ctx, ctx.make_const(1, 1));
    LooseEqWorld world(explorer);
    const SymValue v = world.value(x);
    // `.node` is the term; no test here branches on it.
    const std::vector<std::pair<BVNodeId, bool (*)(Value)>> tests = {
        {v.isNull().node, [](Value c) { return c.isNull(); }},
        {v.isUndefined().node, [](Value c) { return c.isUndefined(); }},
        {v.isHole().node, [](Value c) { return c.isHole(); }},
        {v.isNumber().node, [](Value c) { return c.isNumber(); }},
        {v.isBool().node, [](Value c) { return c.isBool(); }},
        {v.asBool().node, [](Value c) { return c.asBool(); }},
        {v.isString().node, [](Value c) { return c.isString(); }},
        {v.isSymbol().node, [](Value c) { return c.isSymbol(); }},
        {v.isBigInt().node, [](Value c) { return c.isBigInt(); }},
        {v.isObject().node, [](Value c) { return c.isObject(); }},
    };
    std::vector<uint64_t> tags = {0, 1, 0x3FF0, 0x7FEF, 0x7FF0, 0x7FF8, 0x7FFF, 0x8000, 0xBFF0};
    for (uint64_t t = 0xFFE0; t <= 0xFFFF; ++t) tags.push_back(t);
    std::vector<uint64_t> payloads = {0x0000FFFFFFFFFFFFull, 0x0000800000000000ull, 0x12345678};
    for (uint64_t p = 0; p < 16; ++p) payloads.push_back(p);
    size_t wrong = 0;
    for (const uint64_t t : tags) {
        for (const uint64_t p : payloads) {
            const uint64_t bits = t << 48 | p;
            for (const auto& [node, real] : tests) {
                if ((ctx.eval_concrete(node, {bits}) != 0) != real(Value(bits))) ++wrong;
            }
        }
    }
    CHECK(wrong == 0);
}

TEST_CASE("== proof: runtime/loose_eq.h is the standard's IsLooselyEqual") {
    for (const bool raw : {false, true}) {
        const auto start = std::chrono::steady_clock::now();
        const EqualityProof p = check::proveRuntimeLooselyEqual(raw);
        report(raw ? "runtime ==, no rewrites" : "runtime ==", p, start);
        CHECK(p.proven);
        CHECK(p.stats.undecided == 0);
    }
}

TEST_CASE("== proof: a wrong == is refuted, with operands that show it") {
    using Slot = LooseEqWorld::Slot;
    const std::vector<std::pair<std::string, check::LooseEqBody>> wrong = {
        {"null == false",
         [](LooseEqWorld& w, Slot& a, Slot& b) {
             if (a.get().isNull() && b.get().isBool() && !b.get().asBool()) return true;
             return runtime::looselyEqual(w, a, b);
         }},
        {"NaN == NaN",
         [](LooseEqWorld& w, Slot& a, Slot& b) {
             if (w.sameBits(a.get(), b.get())) return true;
             return runtime::looselyEqual(w, a, b);
         }},
        {"an object against null is converted",
         [](LooseEqWorld& w, Slot& a, Slot& b) {
             if (a.get().isObject() && b.get().isNull()) w.toPrimitive(a);
             return runtime::looselyEqual(w, a, b);
         }},
        {"two BigInts by pointer",
         [](LooseEqWorld& w, Slot& a, Slot& b) {
             if (a.get().isBigInt() && b.get().isBigInt()) return bool(w.sameBits(a.get(), b.get()));
             return runtime::looselyEqual(w, a, b);
         }},
    };
    for (const auto& [name, body] : wrong) {
        const EqualityProof p = check::proveLooselyEqual(body);
        MESSAGE(name << ": " << p.failure);
        CHECK_FALSE(p.proven);
        CHECK_FALSE(p.failure.empty());
    }
}

TEST_CASE("== proof: compiled equality is the standard's, inline tests and stubs included") {
    for (const bool optimized : {false, true}) {
        il::Module il;
        const auto mir = compile(kSource, optimized, il);
        const std::vector<Case>& all = cases();
        std::vector<std::pair<const brass::Function*, size_t>> fns;
        for (const Case& c : all) {
            const il::Function* f = findIl(il, c.name);
            REQUIRE_MESSAGE(f != nullptr, std::string(c.name));
            fns.emplace_back(findMir(*mir, *f), f->firstSourceParam());
            REQUIRE_MESSAGE(fns.back().first != nullptr, std::string(c.name));
        }
        // Each proof has its own terms and solver, so they run side by side.
        const auto start = std::chrono::steady_clock::now();
        std::vector<EqualityProof> proofs(all.size());
        std::atomic<size_t> next{0};
        std::vector<std::thread> workers;
        for (int w = 0; w < 6; ++w) {
            workers.emplace_back([&] {
                for (size_t i; (i = next++) < all.size();) {
                    const auto [m, first] = fns[i];
                    proofs[i] = check::proveCompiledEquality(*m, first, m->param_count() - first, all[i].meaning);
                }
            });
        }
        for (std::thread& w : workers) w.join();
        EqualityProof total;
        for (size_t i = 0; i < all.size(); ++i) {
            CHECK_MESSAGE(proofs[i].proven, std::string(all[i].name) << ": " << proofs[i].failure);
            CHECK(proofs[i].stats.undecided == 0);
            total.add(proofs[i].stats);
        }
        report(optimized ? "compiled equality, optimized" : "compiled equality", total, start);
    }
}

TEST_CASE("== proof: a miscompiled == is refuted") {
    // Every 64-bit constant of `==` and its stub with its low bit flipped, one
    // at a time. A change the proof accepts is one no operands can tell: a test
    // that no longer matches, say, so that the runtime is asked instead.
    il::Module il;
    const auto mir = compile("function eq(a, b) { return a == b; }", false, il);
    const il::Function* f = findIl(il, "eq");
    REQUIRE(f != nullptr);
    const Case& eq = cases().front();
    const size_t first = f->firstSourceParam();
    size_t changed = 0;
    size_t refuted = 0;
    std::string accepted;
    const auto mutate = [&](brass::Function& in) {
        for (const auto& block : in.blocks()) {
            for (brass::Instruction* i = block->head(); i; i = i->next()) {
                if (i->opcode() != brass::Opcode::iconst_i64) continue;
                const int64_t was = i->imm_i64();
                i->set_imm_i64(was ^ 1);
                ++changed;
                const EqualityProof p =
                    check::proveCompiledEquality(*mir->get_function(f->name), first, 2, eq.meaning);
                refuted += p.proven ? 0 : 1;
                if (p.proven) accepted += " " + std::to_string(static_cast<uint64_t>(was));
                i->set_imm_i64(was);
            }
        }
    };
    for (const auto& fn : mir->functions()) {
        if (fn->name() == f->name || std::string(fn->name()).find("loose_eq_stub") != std::string::npos) mutate(*fn);
    }
    MESSAGE(changed << " constants changed; accepted:" << accepted);
    CHECK(refuted >= 5);
}

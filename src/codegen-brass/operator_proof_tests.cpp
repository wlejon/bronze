#include <doctest/doctest.h>

#include "check/prove_equiv.h"
#include "check/prove_operators.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "il/il.h"
#include "opt/pipeline/pipeline.h"
#include "runtime/loose_eq.h"
#include "runtime/value.h"
#include "support/diagnostics.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace bronze;
using check::OperatorMeaning;
using check::OperatorProof;
using check::OperatorWorld;
using check::SymValue;
using runtime::RelOp;

namespace {

using V = std::vector<SymValue>;

void report(const std::string& name, const OperatorProof& p, std::chrono::steady_clock::time_point since) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since);
    MESSAGE(name << ": " << p.stats.paths << " paths, " << p.stats.queries << " queries, " << p.stats.ruledOut
                 << " ways ruled out, " << p.stats.proofSteps << " proof steps checked, " << p.stats.undecided
                 << " undecided, " << ms.count() << " ms " << p.failure);
}

// Each proof has its own terms and solver, so they run side by side.
void sideBySide(size_t count, const std::function<void(size_t)>& run) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> workers;
    for (int w = 0; w < 6; ++w) {
        workers.emplace_back([&] {
            for (size_t i; (i = next++) < count;) run(i);
        });
    }
    for (std::thread& w : workers) w.join();
}

struct Compiled {
    il::Module il;
    std::unique_ptr<brass::Module> mir;
    std::string error;
};

// Checks nothing itself: also run off the test's own thread.
Compiled tryCompile(const char* source, bool optimized) {
    Compiled out;
    if (!check::lowerSingleSourceForEquiv(source, "operators.js", out.il, &out.error)) {
        if (out.error.empty()) out.error = "does not lower";
        return out;
    }
    if (optimized) {
        DiagnosticSink diags;
        opt::OptimizeOptions opts;
        opts.verify = true;
        opts.diags = &diags;
        if (!opt::optimizeModule(out.il, nullptr, opts).ok) {
            out.error = "does not optimize";
            return out;
        }
    }
    std::vector<std::string> names;
    for (size_t i = 0; i < out.il.functions.size(); ++i) {
        const std::string& name = out.il.functions[i].name;
        names.push_back(name.empty() ? "fn_" + std::to_string(i) : name);
    }
    il2mir::TranslatorOptions topts;
    topts.enable_optimizations = optimized;
    topts.pin_tls_register = true;
    topts.per_thread_module_data = false;
    brass::DiagnosticReporter diag;
    il2mir::TranslationResult tr = il2mir::translate_bronze_ast(codegen::lowerToBrassAst(out.il, names), topts, &diag);
    if (!tr.success) out.error = "does not translate: " + tr.error_message;
    out.mir = std::move(tr.module);
    return out;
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

const brass::Function* findStub(const brass::Module& mir, const std::string& part) {
    for (const auto& f : mir.functions()) {
        if (std::string(f->name()).find(part) != std::string::npos) return f;
    }
    return nullptr;
}

struct Case {
    const char* name;
    OperatorMeaning meaning;
};

SymValue constant(OperatorWorld& w, Value v) { return w.value(w.context().make_const(v.rawBits(), 64)); }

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
function lt(a, b) { return a < b; }
function gt(a, b) { return a > b; }
function le(a, b) { return a <= b; }
function ge(a, b) { return a >= b; }
function notLt(a, b) { return !(a < b); }
function notLe(a, b) { return !(a <= b); }
function ltBranch(a, b) { if (a < b) return true; return false; }
function geElse(a, b) { if (!(a >= b)) return true; return false; }
function ltSelf(a) { return a < a; }
function leSelf(a) { return a <= a; }
function belowZero(a) { return a < 0; }
function zeroBelow(a) { return 0 < a; }
function atLeastOne(a) { return a >= 1; }
function atMostNaN(a) { return a <= NaN; }
function aboveUndefined(a) { return a > undefined; }
function aboveNull(a) { return a > null; }
function atMostTrue(a) { return a <= true; }
)JS";

const std::vector<Case>& cases() {
    static const auto loose = [](Value c, bool constantFirst) -> OperatorMeaning {
        return [=](OperatorWorld& w, const V& v) {
            return constantFirst ? w.isLooselyEqual(constant(w, c), v[0]) : w.isLooselyEqual(v[0], constant(w, c));
        };
    };
    static const auto rel = [](RelOp op, bool negated = false) -> OperatorMeaning {
        return [=](OperatorWorld& w, const V& v) { return w.relational(op, v[0], v[1]) != negated; };
    };
    static const auto relSelf = [](RelOp op) -> OperatorMeaning {
        return [=](OperatorWorld& w, const V& v) { return w.relational(op, v[0], v[0]); };
    };
    static const auto relTo = [](RelOp op, Value c) -> OperatorMeaning {
        return [=](OperatorWorld& w, const V& v) { return w.relational(op, v[0], constant(w, c)); };
    };
    static const Value kNaN = Value(kCanonicalNaNBits);
    static const std::vector<Case> all = {
        {"eq", [](OperatorWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[1]); }},
        {"ne", [](OperatorWorld& w, const V& v) { return !w.isLooselyEqual(v[0], v[1]); }},
        {"branch", [](OperatorWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[1]); }},
        {"self", [](OperatorWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[0]); }},
        {"isNull", loose(Value::fromNull(), false)},
        {"undefinedIs", loose(Value::fromUndefined(), true)},
        {"isTrue", loose(Value::fromBool(true), false)},
        {"falseIs", loose(Value::fromBool(false), true)},
        {"isZero", loose(Value::fromDouble(0.0), false)},
        {"oneIs", loose(Value::fromDouble(1.0), true)},
        {"isNaN_", loose(kNaN, false)},
        {"strict", [](OperatorWorld& w, const V& v) { return w.isStrictlyEqual(v[0], v[1]); }},
        {"lt", rel(RelOp::Less)},
        {"gt", rel(RelOp::Greater)},
        {"le", rel(RelOp::LessEqual)},
        {"ge", rel(RelOp::GreaterEqual)},
        {"notLt", rel(RelOp::Less, true)},
        {"notLe", rel(RelOp::LessEqual, true)},
        {"ltBranch", rel(RelOp::Less)},
        {"geElse", rel(RelOp::GreaterEqual, true)},
        {"ltSelf", relSelf(RelOp::Less)},
        {"leSelf", relSelf(RelOp::LessEqual)},
        {"belowZero", relTo(RelOp::Less, Value::fromDouble(0.0))},
        {"zeroBelow",
         [](OperatorWorld& w, const V& v) { return w.relational(RelOp::Less, constant(w, Value::fromDouble(0.0)), v[0]); }},
        {"atLeastOne", relTo(RelOp::GreaterEqual, Value::fromDouble(1.0))},
        {"atMostNaN", relTo(RelOp::LessEqual, kNaN)},
        {"aboveUndefined", relTo(RelOp::Greater, Value::fromUndefined())},
        {"aboveNull", relTo(RelOp::Greater, Value::fromNull())},
        {"atMostTrue", relTo(RelOp::LessEqual, Value::fromBool(true))},
    };
    return all;
}

struct Operator {
    const char* name;
    check::OperatorBody body;
    OperatorMeaning meaning;
};

Operator relationalOperator(const char* name, RelOp op) {
    return {name, [op](OperatorWorld& w, SymValue a, SymValue b) { return check::runtimeRelational(op, w, a, b); },
            [op](OperatorWorld& w, const V& v) { return w.relational(op, v[0], v[1]); }};
}

const std::vector<Operator>& runtimeOperators() {
    static const std::vector<Operator> all = {
        {"==", check::runtimeLooselyEqual, [](OperatorWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[1]); }},
        relationalOperator("<", RelOp::Less),
        relationalOperator(">", RelOp::Greater),
        relationalOperator("<=", RelOp::LessEqual),
        relationalOperator(">=", RelOp::GreaterEqual),
    };
    return all;
}

// Every integer constant of `function` and of the stub named `stub` with its
// low bit flipped, one at a time. A change the proof accepts is one no operands
// can tell: a test that no longer matches, say, so that the runtime is asked
// instead. Returns how many were refuted.
size_t refutedMutations(const std::string& source, const std::string& function, const std::string& stub,
                        const OperatorMeaning& meaning) {
    const auto constants = [&](const brass::Module& mir, const std::string& own) {
        std::vector<brass::Instruction*> found;
        for (const auto& fn : mir.functions()) {
            if (fn->name() != own && std::string(fn->name()).find(stub) == std::string::npos) continue;
            for (const auto& block : fn->blocks()) {
                for (brass::Instruction* i = block->head(); i; i = i->next()) {
                    if (i->opcode() == brass::Opcode::iconst_i64 || i->opcode() == brass::Opcode::iconst_i32) {
                        found.push_back(i);
                    }
                }
            }
        }
        return found;
    };
    const Compiled first = tryCompile(source.c_str(), false);
    REQUIRE_MESSAGE(first.error.empty(), first.error);
    const il::Function* f = findIl(first.il, function);
    REQUIRE(f != nullptr);
    const size_t count = constants(*first.mir, f->name).size();
    std::vector<std::string> outcome(count);
    std::atomic<size_t> refuted{0};
    sideBySide(count, [&](size_t k) {
        const Compiled own = tryCompile(source.c_str(), false);
        brass::Instruction* changed = own.mir ? constants(*own.mir, f->name).at(k) : nullptr;
        if (!changed) return;
        outcome[k] = " " + std::to_string(static_cast<uint64_t>(changed->imm_i64()));
        changed->set_imm_i64(changed->imm_i64() ^ 1);
        const il::Function* il = findIl(own.il, function);
        const brass::Function* mir = findMir(*own.mir, *il);
        const size_t from = il->firstSourceParam();
        if (check::proveCompiledOperator(*mir, from, mir->param_count() - from, meaning).proven) return;
        ++refuted;
        outcome[k].clear();
    });
    std::string accepted;
    for (const std::string& o : outcome) accepted += o;
    MESSAGE(function << ": " << count << " constants changed, " << refuted.load() << " refuted; accepted:" << accepted);
    return refuted;
}

}  // namespace

TEST_CASE("operator proof: the symbolic value answers its tests as runtime::Value does") {
    using namespace brass::verify;
    using bronze::Value;
    BVContext ctx;
    const auto x = ctx.make_var("x", 64);
    check::PathExplorer explorer(ctx, ctx.make_const(1, 1));
    OperatorWorld world(explorer);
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

TEST_CASE("operator proof: the runtime's operators are the standard's") {
    const auto& all = runtimeOperators();
    const auto start = std::chrono::steady_clock::now();
    // Each with the solver's own rewrites, and without them.
    std::vector<OperatorProof> proofs(all.size() * 2);
    sideBySide(proofs.size(), [&](size_t i) {
        const Operator& op = all[i / 2];
        proofs[i] = check::proveOperator(op.body, op.meaning, i % 2 != 0);
    });
    for (size_t i = 0; i < proofs.size(); ++i) {
        report(std::string("runtime ") + all[i / 2].name + (i % 2 ? ", no rewrites" : ""), proofs[i], start);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].stats.undecided == 0);
    }
}

TEST_CASE("operator proof: a wrong operator is refuted, with operands that show it") {
    const auto withEq = [](const std::function<std::optional<bool>(OperatorWorld&, SymValue&, SymValue&)>& wrong) {
        return [wrong](OperatorWorld& w, SymValue a, SymValue b) {
            if (const auto answer = wrong(w, a, b)) return *answer;
            return check::runtimeLooselyEqual(w, a, b);
        };
    };
    const OperatorMeaning eq = runtimeOperators()[0].meaning;
    const OperatorMeaning lt = runtimeOperators()[1].meaning;
    const OperatorMeaning gt = runtimeOperators()[2].meaning;
    const OperatorMeaning le = runtimeOperators()[3].meaning;
    const OperatorMeaning ge = runtimeOperators()[4].meaning;
    using Answer = std::optional<bool>;
    const std::vector<Operator> wrong = {
        {"null == false", withEq([](OperatorWorld&, SymValue& a, SymValue& b) -> Answer {
             if (a.isNull() && b.isBool() && !b.asBool()) return true;
             return std::nullopt;
         }), eq},
        {"NaN == NaN", withEq([](OperatorWorld& w, SymValue& a, SymValue& b) -> Answer {
             if (w.sameBits(a, b)) return true;
             return std::nullopt;
         }), eq},
        {"an object against null is converted", withEq([](OperatorWorld& w, SymValue& a, SymValue& b) -> Answer {
             if (a.isObject() && b.isNull()) {
                 OperatorWorld::Slot slot{a};
                 w.toPrimitive(slot);
             }
             return std::nullopt;
         }), eq},
        {"two BigInts by pointer", withEq([](OperatorWorld& w, SymValue& a, SymValue& b) -> Answer {
             if (a.isBigInt() && b.isBigInt()) return bool(w.sameBits(a, b));
             return std::nullopt;
         }), eq},
        {"a <= b as !(b < a)",
         [](OperatorWorld& w, SymValue a, SymValue b) { return !check::runtimeRelational(RelOp::Greater, w, a, b); }, le},
        {"a > b as b < a, which converts b first",
         [](OperatorWorld& w, SymValue a, SymValue b) { return check::runtimeRelational(RelOp::Less, w, b, a); }, gt},
        {"objects converted with no hint",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             OperatorWorld::Slot x{a};
             if (a.isObject()) w.toPrimitive(x);
             return check::runtimeRelational(RelOp::Less, w, x.get(), b);
         }, lt},
        {"two strings as numbers",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             if (a.isString() && b.isString()) return bool(w.toNumber(a) < w.toNumber(b));
             return check::runtimeRelational(RelOp::Less, w, a, b);
         }, lt},
        {"a Symbol is NaN",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             if (a.isSymbol() && b.isNumber()) return false;
             return check::runtimeRelational(RelOp::Less, w, a, b);
         }, lt},
        {"a BigInt against a string of no integer",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             OperatorWorld::Integer i;
             if (a.isBigInt() && b.isString() && !w.textToBigInt(b, i)) return true;
             return check::runtimeRelational(RelOp::GreaterEqual, w, a, b);
         }, ge},
        {"a BigInt below -Infinity",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             if (a.isBigInt() && b.isNumber() && w.numberOf(b) < w.constant(-1.7976931348623157e308)) return true;
             return check::runtimeRelational(RelOp::Less, w, a, b);
         }, lt},
    };
    std::vector<OperatorProof> proofs(wrong.size());
    sideBySide(wrong.size(), [&](size_t i) { proofs[i] = check::proveOperator(wrong[i].body, wrong[i].meaning); });
    for (size_t i = 0; i < wrong.size(); ++i) {
        MESSAGE(std::string(wrong[i].name) << ": " << proofs[i].failure);
        CHECK_FALSE(proofs[i].proven);
        CHECK_FALSE(proofs[i].failure.empty());
    }
}

TEST_CASE("operator proof: compiled operators are the standard's, inline tests and stubs included") {
    const std::vector<Case>& all = cases();
    const Compiled compiled[2] = {tryCompile(kSource, false), tryCompile(kSource, true)};
    struct Job {
        const brass::Function* mir;
        size_t first;
    };
    std::vector<Job> jobs;
    for (const Compiled& c : compiled) {
        REQUIRE_MESSAGE(c.error.empty(), c.error);
        for (const Case& one : all) {
            const il::Function* f = findIl(c.il, one.name);
            REQUIRE_MESSAGE(f != nullptr, std::string(one.name));
            jobs.push_back({findMir(*c.mir, *f), f->firstSourceParam()});
            REQUIRE_MESSAGE(jobs.back().mir != nullptr, std::string(one.name));
        }
    }
    const auto start = std::chrono::steady_clock::now();
    std::vector<OperatorProof> proofs(jobs.size());
    sideBySide(jobs.size(), [&](size_t i) {
        const auto [mir, first] = jobs[i];
        proofs[i] = check::proveCompiledOperator(*mir, first, mir->param_count() - first, all[i % all.size()].meaning);
    });
    OperatorProof total;
    for (size_t i = 0; i < jobs.size(); ++i) {
        const std::string name = std::string(all[i % all.size()].name) + (i < all.size() ? "" : ", optimized");
        CHECK_MESSAGE(proofs[i].proven, name << ": " << proofs[i].failure);
        CHECK(proofs[i].stats.undecided == 0);
        total.add(proofs[i].stats);
    }
    report(std::to_string(jobs.size()) + " compiled functions", total, start);
}

TEST_CASE("operator proof: the compiled order of two BigInts is that of their values") {
    const Compiled c = tryCompile("function lt(a, b) { return a < b; }", false);
    REQUIRE_MESSAGE(c.error.empty(), c.error);
    const brass::Function* stub = findStub(*c.mir, "bigint_cmp_stub");
    REQUIRE(stub != nullptr);
    const auto start = std::chrono::steady_clock::now();
    const OperatorProof p = check::proveCompiledBigIntOrder(*stub, 4);
    report("BigInts of up to 4 limbs", p, start);
    CHECK_MESSAGE(p.proven, p.failure);
    CHECK(p.stats.undecided == 0);
    // The constants of the stub, changed.
    size_t changed = 0;
    size_t refuted = 0;
    for (const auto& block : stub->blocks()) {
        for (brass::Instruction* i = block->head(); i; i = i->next()) {
            if (i->opcode() != brass::Opcode::iconst_i32) continue;
            const int64_t was = i->imm_i64();
            i->set_imm_i64(was ^ 2);
            ++changed;
            refuted += check::proveCompiledBigIntOrder(*stub, 2).proven ? 0 : 1;
            i->set_imm_i64(was);
        }
    }
    MESSAGE(changed << " constants changed, " << refuted << " refuted");
    CHECK(changed > 0);
    CHECK(refuted == changed);
}

TEST_CASE("operator proof: a miscompiled operator is refuted") {
    CHECK(refutedMutations("function eq(a, b) { return a == b; }", "eq", "loose_eq_stub", cases()[0].meaning) >= 5);
    CHECK(refutedMutations("function lt(a, b) { return a < b; }", "lt", "bronze_rel_lt_stub", cases()[12].meaning) >= 5);
}

#include <doctest/doctest.h>

#include <brass/mir/builder.hpp>

#include "check/prove_operators.h"
#include "codegen-brass/proof_tests.h"
#include "runtime/loose_eq.h"
#include "runtime/value.h"


#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace bronze;
using namespace bronze::proof_tests;
using check::OperatorMeaning;
using check::OperatorProof;
using check::OperatorWorld;
using check::SymValue;
using runtime::ArithOp;
using runtime::RelOp;

namespace {

using V = std::vector<SymValue>;

void report(const std::string& name, const OperatorProof& p, std::chrono::steady_clock::time_point since) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since);
    MESSAGE(name << ": " << p.stats.paths << " paths, " << p.stats.queries << " queries, " << p.stats.ruledOut
                 << " ways ruled out, " << p.stats.proofSteps << " proof steps checked, " << p.stats.undecided
                 << " undecided, " << ms.count() << " ms " << p.failure);
}

struct Case {
    const char* name;
    OperatorMeaning meaning;
};

SymValue constant(OperatorWorld& w, Value v) { return w.value(w.context().make_const(v.rawBits(), 64)); }

// `try { return body } catch (e) { return e }`.
template <typename Body>
check::OperatorAnswer caught(OperatorWorld& w, const Body& body) {
    try {
        return body();
    } catch (const OperatorWorld::Raised& r) {
        return w.thrownValue(r);
    }
}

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
function add(a, b) { return a + b; }
function sub(a, b) { return a - b; }
function mul(a, b) { return a * b; }
function div(a, b) { return a / b; }
function mod(a, b) { return a % b; }
function pow(a, b) { return a ** b; }
function and(a, b) { return a & b; }
function or(a, b) { return a | b; }
function xor(a, b) { return a ^ b; }
function shl(a, b) { return a << b; }
function shr(a, b) { return a >> b; }
function ushr(a, b) { return a >>> b; }
function neg(a) { return -a; }
function not(a) { return ~a; }
function preInc(a) { return ++a; }
function preDec(a) { return --a; }
function postInc(a) { return a++; }
function addSelf(a) { return a + a; }
function subSelf(a) { return a - a; }
function addOne(a) { return a + 1; }
function oneAdd(a) { return 1 + a; }
function addNull(a) { return a + null; }
function subZero(a) { return a - 0; }
function mulOne(a) { return a * 1; }
function mulTwo(a) { return 2 * a; }
function divTwo(a) { return a / 2; }
function modTen(a) { return a % 10; }
function orZero(a) { return a | 0; }
function ushrZero(a) { return a >>> 0; }
function notNot(a) { return ~~a; }
function addMul(a, b) { return a + a * b; }
function addAdd(a, b) { return a + b + a; }
function text(a) { return "" + a; }
function textAfter(a) { return a + "px"; }
function chain(a, b) { return "x" + a + b; }
function chainIn(a, b) { return a + "," + b; }
function chainLate(a, b) { return a + b + "!"; }
function chainNest(a, b) { return "x" + (a + b); }
function chainSub(a, b) { return "x" + (a - b) + "y"; }
function caught(a, b) { try { return a + b; } catch (e) { return e; } }
function caughtAfter(a, b) { let r = 1; try { r = 2; r = a - b; r = 3; } catch (e) { return r; } return r; }
function caughtTwice(a, b) { try { try { return a < b; } catch (e) { return a * b; } } catch (e) { return e; } }
function thrownOn(a, b) { try { return a + b; } catch (e) { throw e; } }
function thrownHere(a, b) { try { if (a === null) throw b; return -a; } catch (e) { return e; } }
function atLast(a, b) { let r = 0; try { r = a * b; } finally { r = 5; } return r; }
function atLastOver(a, b) { try { return a - b; } finally { if (a === 1) return 7; } }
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
    static const auto binary = [](ArithOp op) -> OperatorMeaning {
        return [=](OperatorWorld& w, const V& v) { return w.applyBinary(op, v[0], v[1]); };
    };
    static const auto with = [](ArithOp op, Value c) -> OperatorMeaning {
        return [=](OperatorWorld& w, const V& v) { return w.applyBinary(op, v[0], constant(w, c)); };
    };
    static const auto before = [](ArithOp op, Value c) -> OperatorMeaning {
        return [=](OperatorWorld& w, const V& v) { return w.applyBinary(op, constant(w, c), v[0]); };
    };
    static const auto plus = [](OperatorWorld& w, SymValue a, SymValue b) { return w.applyBinary(ArithOp::Add, a, b); };
    static const auto number = [](double d) { return Value::fromDouble(d); };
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
        {"add", binary(ArithOp::Add)},
        {"sub", binary(ArithOp::Sub)},
        {"mul", binary(ArithOp::Mul)},
        {"div", binary(ArithOp::Div)},
        {"mod", binary(ArithOp::Mod)},
        {"pow", binary(ArithOp::Pow)},
        {"and", binary(ArithOp::BitAnd)},
        {"or", binary(ArithOp::BitOr)},
        {"xor", binary(ArithOp::BitXor)},
        {"shl", binary(ArithOp::Shl)},
        {"shr", binary(ArithOp::Shr)},
        {"ushr", binary(ArithOp::UShr)},
        {"neg", [](OperatorWorld& w, const V& v) { return w.unaryMinus(v[0]); }},
        {"not", [](OperatorWorld& w, const V& v) { return w.bitwiseNot(v[0]); }},
        {"preInc", [](OperatorWorld& w, const V& v) { return w.update(w.toNumeric(v[0]), true); }},
        {"preDec", [](OperatorWorld& w, const V& v) { return w.update(w.toNumeric(v[0]), false); }},
        {"postInc",
         [](OperatorWorld& w, const V& v) {
             const SymValue old = w.toNumeric(v[0]);
             w.update(old, true);  // which can raise
             return old;
         }},
        {"addSelf", [](OperatorWorld& w, const V& v) { return plus(w, v[0], v[0]); }},
        {"subSelf", [](OperatorWorld& w, const V& v) { return w.applyBinary(ArithOp::Sub, v[0], v[0]); }},
        {"addOne", with(ArithOp::Add, number(1))},
        {"oneAdd", before(ArithOp::Add, number(1))},
        {"addNull", with(ArithOp::Add, Value::fromNull())},
        {"subZero", with(ArithOp::Sub, number(0))},
        {"mulOne", with(ArithOp::Mul, number(1))},
        {"mulTwo", before(ArithOp::Mul, number(2))},
        {"caught", [](OperatorWorld& w, const V& v) { return caught(w, [&] { return plus(w, v[0], v[1]); }); }},
        {"caughtAfter",
         [](OperatorWorld& w, const V& v) {
             try {
                 w.applyBinary(ArithOp::Sub, v[0], v[1]);
             } catch (const OperatorWorld::Raised&) {
                 return constant(w, Value::fromDouble(2));
             }
             return constant(w, Value::fromDouble(3));
         }},
        {"caughtTwice",
         [](OperatorWorld& w, const V& v) {
             return caught(w, [&]() -> check::OperatorAnswer {
                 try {
                     return w.relational(RelOp::Less, v[0], v[1]);
                 } catch (const OperatorWorld::Raised&) {
                     return w.applyBinary(ArithOp::Mul, v[0], v[1]);
                 }
             });
         }},
        {"thrownOn", [](OperatorWorld& w, const V& v) { return plus(w, v[0], v[1]); }},
        {"thrownHere",
         [](OperatorWorld& w, const V& v) {
             return caught(w, [&] {
                 if (w.isStrictlyEqual(v[0], constant(w, Value::fromNull()))) {
                     throw OperatorWorld::Raised{OperatorWorld::Error::Thrown, v[1].bits};
                 }
                 return w.unaryMinus(v[0]);
             });
         }},
        {"atLast",
         [](OperatorWorld& w, const V& v) {
             w.applyBinary(ArithOp::Mul, v[0], v[1]);
             return constant(w, Value::fromDouble(5));
         }},
        {"atLastOver",
         [](OperatorWorld& w, const V& v) {
             const auto over = [&] { return w.isStrictlyEqual(v[0], constant(w, Value::fromDouble(1))); };
             try {
                 const SymValue answer = w.applyBinary(ArithOp::Sub, v[0], v[1]);
                 return over() ? constant(w, Value::fromDouble(7)) : answer;
             } catch (const OperatorWorld::Raised&) {
                 if (over()) return constant(w, Value::fromDouble(7));
                 throw;
             }
         }},
        {"divTwo", with(ArithOp::Div, number(2))},
        {"modTen", with(ArithOp::Mod, number(10))},
        {"orZero", with(ArithOp::BitOr, number(0))},
        {"ushrZero", with(ArithOp::UShr, number(0))},
        {"notNot", [](OperatorWorld& w, const V& v) { return w.bitwiseNot(w.bitwiseNot(v[0])); }},
        {"addMul", [](OperatorWorld& w, const V& v) { return plus(w, v[0], w.applyBinary(ArithOp::Mul, v[0], v[1])); }},
        {"addAdd", [](OperatorWorld& w, const V& v) { return plus(w, plus(w, v[0], v[1]), v[0]); }},
        {"chainNest", [](OperatorWorld& w, const V& v) { return plus(w, v[2], plus(w, v[0], v[1])); }},
        {"chainSub",
         [](OperatorWorld& w, const V& v) {
             return plus(w, plus(w, v[2], w.applyBinary(ArithOp::Sub, v[0], v[1])), v[3]);
         }},
        // The strings a function spells follow its operands.
        {"text", [](OperatorWorld& w, const V& v) { return plus(w, v[1], v[0]); }},
        {"textAfter", [](OperatorWorld& w, const V& v) { return plus(w, v[0], v[1]); }},
        {"chain", [](OperatorWorld& w, const V& v) { return plus(w, plus(w, v[2], v[0]), v[1]); }},
        {"chainIn", [](OperatorWorld& w, const V& v) { return plus(w, plus(w, v[0], v[2]), v[1]); }},
        {"chainLate", [](OperatorWorld& w, const V& v) { return plus(w, plus(w, v[0], v[1]), v[2]); }},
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

Operator arithmeticOperator(const char* name, ArithOp op) {
    return {name, [op](OperatorWorld& w, SymValue a, SymValue b) { return check::runtimeArithmetic(op, w, a, b); },
            [op](OperatorWorld& w, const V& v) { return w.applyBinary(op, v[0], v[1]); }};
}

const std::vector<Operator>& runtimeOperators() {
    static const std::vector<Operator> all = {
        {"==", check::runtimeLooselyEqual, [](OperatorWorld& w, const V& v) { return w.isLooselyEqual(v[0], v[1]); }},
        relationalOperator("<", RelOp::Less),
        relationalOperator(">", RelOp::Greater),
        relationalOperator("<=", RelOp::LessEqual),
        relationalOperator(">=", RelOp::GreaterEqual),
        arithmeticOperator("+", ArithOp::Add),
        arithmeticOperator("-", ArithOp::Sub),
        arithmeticOperator("*", ArithOp::Mul),
        arithmeticOperator("/", ArithOp::Div),
        arithmeticOperator("%", ArithOp::Mod),
        arithmeticOperator("**", ArithOp::Pow),
        arithmeticOperator("&", ArithOp::BitAnd),
        arithmeticOperator("|", ArithOp::BitOr),
        arithmeticOperator("^", ArithOp::BitXor),
        arithmeticOperator("<<", ArithOp::Shl),
        arithmeticOperator(">>", ArithOp::Shr),
        arithmeticOperator(">>>", ArithOp::UShr),
        {"unary -", [](OperatorWorld& w, SymValue a, SymValue) { return runtime::negate(w, a); },
         [](OperatorWorld& w, const V& v) { return w.unaryMinus(v[0]); }},
        {"~", [](OperatorWorld& w, SymValue a, SymValue) { return runtime::bitwiseNot(w, a); },
         [](OperatorWorld& w, const V& v) { return w.bitwiseNot(v[0]); }},
        {"++", [](OperatorWorld& w, SymValue a, SymValue) { return runtime::numericStep(w, runtime::toNumeric(w, a), true); },
         [](OperatorWorld& w, const V& v) { return w.update(w.toNumeric(v[0]), true); }},
        {"--", [](OperatorWorld& w, SymValue a, SymValue) { return runtime::numericStep(w, runtime::toNumeric(w, a), false); },
         [](OperatorWorld& w, const V& v) { return w.update(w.toNumeric(v[0]), false); }},
    };
    return all;
}

size_t refutedMutations(const std::string& source, const std::string& function, const std::string& stub,
                        const OperatorMeaning& meaning) {
    const Mutations m = mutateConstants(source, function, {stub}, [&](const brass::Function& mir, size_t from) {
        return check::proveCompiledOperator(mir, from, mir.param_count() - from, meaning).proven;
    });
    MESSAGE(function << ": " << m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    return m.refuted;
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
    const auto meaningOf = [](const std::string& name) {
        for (const Operator& op : runtimeOperators()) {
            if (name == op.name) return op.meaning;
        }
        return OperatorMeaning{};
    };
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
             OperatorWorld::Slot y{b};
             if (a.isObject()) w.toPrimitive(x);
             return check::runtimeRelational(RelOp::Less, w, x.get(), y.get());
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
        {"a + b as a sum where neither is a String before it is converted",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             if (a.isString() || b.isString()) return runtime::add(w, a, b);
             OperatorWorld::Slot y{b};
             OperatorWorld::Slot l{runtime::toNumeric(w, a)};
             const SymValue r = runtime::toNumeric(w, y.get());
             return runtime::add(w, l.get(), r);
         }, meaningOf("+")},
        {"a - b with b not rooted while a is converted",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             OperatorWorld::Slot l{runtime::toNumeric(w, a)};
             const SymValue r = runtime::toNumeric(w, b);
             return runtime::applyNumeric<ArithOp::Sub>(w, l.get(), r);
         }, meaningOf("-")},
        {"a - b where what a's conversion throws is lost",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             try {
                 return runtime::arithmetic<ArithOp::Sub>(w, a, b);
             } catch (const OperatorWorld::Raised& e) {
                 if (e.error != OperatorWorld::Error::Thrown) throw;
                 return constant(w, Value::fromUndefined());
             }
         }, meaningOf("-")},
        {"a + b that converts b first",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             OperatorWorld::Slot x{a};
             OperatorWorld::Slot y{b};
             if (b.isObject()) w.toPrimitive(y);
             return runtime::add(w, x.get(), y.get());
         }, meaningOf("+")},
        {"'' + b as b",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             auto& c = w.context();
             const auto empty = [&] {
                 return w.truth(c.make_binary(brass::verify::BVOp::Eq, OperatorWorld::textOf(c, a.bits), OperatorWorld::emptyText(c), 1));
             };
             if (a.isString() && b.isNumber() && empty()) return b;
             return runtime::add(w, a, b);
         }, meaningOf("+")},
        {"(a + b) + a as a + (b + a)",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             OperatorWorld::Slot x{a};
             const SymValue rest = runtime::add(w, b, a);
             return runtime::add(w, x.get(), rest);
         },
         [](OperatorWorld& w, const V& v) {
             return w.applyBinary(ArithOp::Add, w.applyBinary(ArithOp::Add, v[0], v[1]), v[0]);
         }},
        {"a - b that converts b first",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             OperatorWorld::Slot x{a};
             const SymValue r = runtime::toNumeric(w, b);
             return runtime::arithmetic<ArithOp::Sub>(w, x.get(), r);
         }, meaningOf("-")},
        {"a BigInt times a Number",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             if (a.isBigInt() && b.isNumber()) return a;
             return runtime::arithmetic<ArithOp::Mul>(w, a, b);
         }, meaningOf("*")},
        {"a division of BigInts that raises a TypeError",
         [](OperatorWorld& w, SymValue a, SymValue b) {
             try {
                 return runtime::arithmetic<ArithOp::Div>(w, a, b);
             } catch (const OperatorWorld::Raised& e) {
                 if (e.error != OperatorWorld::Error::Range) throw;
                 throw OperatorWorld::Raised{};
             }
         }, meaningOf("/")},
        {">>> as >>", [](OperatorWorld& w, SymValue a, SymValue b) {
             if (a.isNumber() && b.isNumber()) return runtime::arithmetic<ArithOp::Shr>(w, a, b);
             return runtime::arithmetic<ArithOp::UShr>(w, a, b);
         }, meaningOf(">>>")},
        {"-a as 0 - a",
         [](OperatorWorld& w, SymValue a, SymValue) {
             const SymValue n = runtime::toNumeric(w, a);
             if (n.isBigInt()) return w.bigIntNegated(n);
             return w.box(w.numberBinary<ArithOp::Sub>(w.constant(0.0), w.numberOf(n)));
         }, meaningOf("unary -")},
        {"a++ as a + 1",
         [](OperatorWorld& w, SymValue a, SymValue) { return runtime::add(w, a, constant(w, Value::fromDouble(1.0))); },
         meaningOf("++")},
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
    // The longest are the last of the cases, and start first.
    sideBySide(jobs.size(), [&](size_t k) {
        const size_t c = all.size() - 1 - k / 2;
        const size_t i = c + (k % 2) * all.size();
        const auto [mir, first] = jobs[i];
        proofs[i] = check::proveCompiledOperator(*mir, first, mir->param_count() - first, all[c].meaning);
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
    // These have no stub.
    const auto meaningOf = [](const std::string& name) {
        for (const Case& c : cases()) {
            if (name == c.name) return c.meaning;
        }
        return OperatorMeaning{};
    };
    CHECK(refutedMutations("function add(a, b) { return a + b; }", "add", "no stub", meaningOf("add")) >= 3);
    CHECK(refutedMutations("function mod(a, b) { return a % b; }", "mod", "no stub", meaningOf("mod")) >= 2);
    CHECK(refutedMutations("function shl(a, b) { return a << b; }", "shl", "no stub", meaningOf("shl")) >= 2);
}

TEST_CASE("operator proof: a throw that goes astray is refuted") {
    const auto meaningOf = [](std::string_view name) -> OperatorMeaning {
        for (const Case& one : cases()) {
            if (name == one.name) return one.meaning;
        }
        return {};
    };
    const auto invokesOf = [](const brass::Function& fn) {
        std::vector<brass::Instruction*> found;
        for (const auto& block : fn.blocks()) {
            for (brass::Instruction* i = block->head(); i; i = i->next()) {
                // Two Strings joined throw nothing.
                if (i->opcode() == brass::Opcode::invoke && i->symbol() != "bronze_string_concat") found.push_back(i);
            }
        }
        return found;
    };
    // Each call the handlers of these cover, made a plain one, whose throw
    // leaves the function; and its throw taken to the other handler there is.
    size_t refuted = 0;
    for (const char* name : {"caught", "caughtAfter", "caughtTwice", "thrownHere", "atLastOver"}) {
        const size_t calls = [&] {
            const Compiled c = tryCompile(kSource, false);
            return invokesOf(*findMir(*c.mir, *findIl(c.il, name))).size();
        }();
        REQUIRE(calls > 0);
        for (size_t k = 0; k < calls; ++k) {
            for (const bool elsewhere : {false, true}) {
                const Compiled c = tryCompile(kSource, false);
                const il::Function* f = findIl(c.il, name);
                const brass::Function* mir = findMir(*c.mir, *f);
                const std::vector<brass::Instruction*> invokes = invokesOf(*mir);
                brass::Instruction* call = invokes.at(k);
                if (elsewhere) {
                    const auto other = std::find_if(invokes.begin(), invokes.end(), [&](const brass::Instruction* i) {
                        return i->unwind_target().block != call->unwind_target().block;
                    });
                    if (other == invokes.end()) continue;
                    call->set_unwind_target((*other)->unwind_target());
                } else {
                    brass::BasicBlock* next = call->normal_target().block;
                    call->set_opcode(brass::Opcode::call);
                    brass::Builder b(*c.mir);
                    b.position_at_end(call->parent());
                    b.build_br(next);
                }
                const size_t from = f->firstSourceParam();
                const OperatorProof p = check::proveCompiledOperator(*mir, from, mir->param_count() - from, meaningOf(name));
                // Taken back to a handler before it, the code is a loop: not run.
                if (p.failure.find("cannot be executed") != std::string::npos) continue;
                ++refuted;
                CHECK_MESSAGE(!p.proven, std::string(name) << ", call " << k << (elsewhere ? " to the other handler" : " uncovered"));
            }
        }
    }
    CHECK(refuted >= 7);
    // And a throw the handler is taken to swallow.
    const Compiled c = tryCompile(kSource, false);
    const il::Function* f = findIl(c.il, "thrownOn");
    const brass::Function* mir = findMir(*c.mir, *f);
    CHECK(!check::proveCompiledOperator(*mir, f->firstSourceParam(), 2, meaningOf("caught")).proven);
}

// Functions compared with their source (js_compare.h): the forms it covers are
// shown, and a function that does something else than its source is not.

#include <doctest/doctest.h>

#include "check/js_compare.h"
#include "il/effects.h"
#include "il/il.h"
#include "lower/lower.h"
#include "lex/lexer.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace bronze;
using check::JsFunctionCheck;

namespace {

struct Compiled {
    std::unique_ptr<ast::Module> source;
    il::Module lowered;
};

Compiled compile(const std::string& text) {
    SourceSet sources;
    const auto& buffer = sources.add("compared.js", text);
    DiagnosticSink diags;
    Compiled c;
    c.source = Parser(Lexer(buffer, diags).lex(), diags).parseModule("compared.js");
    REQUIRE_MESSAGE(c.source, diags.render(sources));
    const auto inferred = types::inferModule(*c.source, diags);
    REQUIRE_MESSAGE(inferred, diags.render(sources));
    auto lowered = lower::lowerModule(*c.source, diags, &*inferred, nullptr, &sources);
    REQUIRE_MESSAGE(lowered, diags.render(sources));
    c.lowered = std::move(*lowered);
    return c;
}

constexpr const char* kProgram = R"JS(
let total = 0;
let LIMIT = 40;
const names = 'outside';
function add(a, b) { return a + b; }
function member(o, k) { if (o) return o[k]; else return o.x.y; }
function sums(n) { let s = 0; for (let i = 1; i < n; i++) s += i; return s; }
function counts(run) { let c = 0; const up = () => { c++; return c; }; run(up); return c; }
function each() { const all = []; for (let i = 0; i < 3; i++) { all.push(() => i); } return all; }
function tries(f, g) { try { return f(); } catch (e) { return g(e); } finally { f(1); } }
function leaves(f) { for (;;) { try { f(); } finally { if (f.x) break; f(2); } } return 3; }
function picks(x) { switch (x) { case 1: return 'a'; case 2: x = 3; default: x++; } return x; }
function labels(a) { outer: for (let i = 0; i < a.length; i++) { for (let j = 0; j < i; j++) { if (a[j]) continue outer; if (a[i]) break outer; } } return a; }
function self() { return this.x; }
function defaults(a, b = a + 1) { return a * b; }
function loops(x) { while (x.next) x = x.next; do { x = x.prev; } while (x); return x; }
function outside(x) { total += x; return total < LIMIT ? total : names; }
function early(f) { f(() => late); const late = f(1); }
function either(a, b) { return a && b.c || (a ?? b); }
function makes(a, b) { return { a, b: [a, b, `${a}-${b}`] }; }
function whole(a, b) { a.x |= b; a[b]++; return [~a.x, -b, a.x ** 2, typeof b, a != b, a <= b]; }
function inner(n) { function down(k) { return k ? down(k - 1) : n; } return down(n); }
function fills(a, k) { return { [k]: a, m() { return a; }, get g() { return a.g; }, set g(v) { a.g = v; }, ...a, __proto__: k, 'x': 1, x: 2, [k + 1]() {} }; }
function numbered(a) { return { 1: a, b: a }; }
function lists(a, b) { return [a, , ...b, a]; }
function holes(a) { return [a, , a.x]; }
function passes(f, a) { f(...a); f.g(1, ...a); return new f(a, ...a); }
function rests(a, ...more) { return more.length + a; }
function restsOf(a) { return rests(1, a, []) + rests() + rests(a); }
function takes(o, k) { const { a, b: { c = k }, [k]: d, ...others } = o; return [a, c, d, others]; }
function takesFirst(o) { const [a, b = 1] = o; return a + b; }
function takesSeen(o, f) { let a = f; const see = () => { [a, b] = o; return a; }; f(see); let b = 1; return see(); }
function takesEach(o) { const [a, , b = o(), ...rest] = o; [o.x, o[a] = b] = rest; return rest; }
function given({ x, y = x }, [z] = [x]) { return x + y + z; }
function sumOf(all) { let s = 0; for (const x of all) { if (x < 0) continue; if (x > 9) break; s += x; } return s; }
function seesEach(all, f) { outer: for (const [k, v] of all) { for (let x of v) { f(() => x + k); if (x) continue outer; if (k) return x; } } }
function namesOf(o) { let s = ''; for (const k in o) s += k; for (o.x in o) s += o.x; return s; }
function caught(f) { try { f(); } catch ({ message }) { return message; } return /a+/g; }
function asksAgain(f) { return ghost > f && ghost < f; }
function hasGhost(f) { const ghost = f(); return ghost; }
function removes(o, k) { delete o.x; delete o[k]; return delete o?.y && delete f(o); function f(x) { return x; } }
function chains(o, k) { return o?.a.b[k](o.c)?.d ?? o.f?.(k) ?? o?.[k]; }
run(counts); each(); outside(LIMIT); early((f) => 1); total = add(total, 1);
function run(f) { return tries(f, self); }
)JS";

}  // namespace

TEST_CASE("compared with the source: every function of ordinary code is shown to be its own") {
    const Compiled c = compile(kProgram);
    const check::JsProgramCheck result = check::compareWithSource(*c.source, c.lowered);
    CHECK(result.functions.size() >= 25);
    for (const JsFunctionCheck& f : result.functions) {
        CHECK_MESSAGE(f.verdict == JsFunctionCheck::Same, f.name << ": " << f.why);
        CHECK(f.states > 0);
    }
}

TEST_CASE("compared with the source: a number a function has for a constant is the constant's") {
    Compiled c = compile("const LIMIT = 40;\nfunction below(x) { return x < LIMIT; }\nbelow(1);\n");
    const auto same = [&] {
        const auto all = check::compareWithSource(*c.source, c.lowered).functions;
        return std::all_of(all.begin(), all.end(), [](const JsFunctionCheck& f) { return f.verdict == JsFunctionCheck::Same; });
    };
    CHECK(same());
    size_t numbers = 0;
    for (il::Block& b : c.lowered.functions[0].blocks) {
        for (il::Instruction& i : b.instructions) {
            if (i.op != il::Op::ConstF64) continue;
            ++numbers;
            i.immF64 += 1;
        }
    }
    CHECK(numbers == 1);
    CHECK(!same());
}

// Each instruction of each function made another in one way at a time.
TEST_CASE("compared with the source: what it does not walk is said to be not covered") {
    const Compiled c = compile("function kept(a) { return class { m() { return a; } }; }\nkept([]);\n");
    for (const JsFunctionCheck& f : check::compareWithSource(*c.source, c.lowered).functions) {
        if (f.name != "kept") continue;
        CHECK(f.verdict == JsFunctionCheck::NotCovered);
        CHECK(!f.why.empty());
    }
}

TEST_CASE("compared with the source: a function changed in any instruction is not taken for its own") {
    const Compiled c = compile(kProgram);
    std::map<uint32_t, std::string> covered;
    for (const JsFunctionCheck& f : check::compareWithSource(*c.source, c.lowered).functions) {
        if (f.verdict == JsFunctionCheck::Same) covered[f.function] = f.name;
    }
    size_t changed = 0, taken = 0;
    const auto compareChanged = [&](uint32_t function, const std::string& what, const il::Module& m) {
        ++changed;
        // What a function takes for granted of a scope around it is found wrong where that is.
        const auto all = check::compareWithSource(*c.source, m).functions;
        const bool same = std::all_of(all.begin(), all.end(), [&](const JsFunctionCheck& f) {
            return !covered.contains(f.function) || f.verdict == JsFunctionCheck::Same;
        });
        if (!same) return;
        ++taken;
        MESSAGE(covered.at(function) << " is taken for its own with " << what);
    };
    using il::Op;
    const std::map<Op, Op> kOther = {
        {Op::Add, Op::Sub},         {Op::Mul, Op::Div},       {Op::CmpLt, Op::CmpLe},   {Op::RelLt, Op::RelLe},
        {Op::RelLe, Op::RelLt},     {Op::StrictEq, Op::LooseEq}, {Op::BitOr, Op::BitAnd}, {Op::EnvGetTdz, Op::EnvGet},
        {Op::IsNullish, Op::IsObject}, {Op::ToNumeric, Op::ToStr}, {Op::Neg, Op::BitNot}};
    for (const auto& [f, name] : covered) {
        const il::Function& fn = c.lowered.functions[f];
        for (size_t b = 0; b < fn.blocks.size(); ++b) {
            for (size_t i = 0; i < fn.blocks[b].instructions.size(); ++i) {
                const il::Instruction& was = fn.blocks[b].instructions[i];
                const std::string at = std::string(il::opName(was.op)) + " of block " + std::to_string(b);
                const auto with = [&](const char* how, const std::function<void(il::Block&, il::Instruction&)>& change) {
                    il::Module m = c.lowered;
                    il::Block& block = m.functions[f].blocks[b];
                    change(block, block.instructions[i]);
                    compareChanged(f, at + " " + how, m);
                };
                if (const auto o = kOther.find(was.op); o != kOther.end()) {
                    with("another", [&](il::Block&, il::Instruction& x) { x.op = o->second; });
                }
                if (was.op == Op::ConstF64) with("one more", [](il::Block&, il::Instruction& x) { x.immF64 += 1; });
                const bool fills = was.op == Op::ArrayAppend || was.op == Op::ArraySpread || was.op == Op::ObjectSpread || was.op == Op::ObjectLitProto || was.op == Op::AccessorDef;
                if (was.op == Op::EnvSet || was.op == Op::PropSet || was.op == Op::EnvInitTdz || fills) {
                    with("left out", [&](il::Block& all, il::Instruction&) { all.instructions.erase(all.instructions.begin() + static_cast<std::ptrdiff_t>(i)); });
                }
                if (was.op == Op::Branch) with("turned", [](il::Block&, il::Instruction& x) { std::swap(x.target, x.elseTarget); });
                if (was.op == Op::EnvSet || was.op == Op::EnvGet) {
                    with("another slot", [](il::Block&, il::Instruction& x) { x.envIndex += 1; });
                    with("another scope", [](il::Block&, il::Instruction& x) { x.envDepth += 1; });
                }
                // Two of one value, or of two types, are not a change or not a program.
                const auto turns = [&] {
                    const auto& params = fn.blocks[was.target.block].params;
                    return was.target.args[0] != was.target.args[1] && params[0].type == params[1].type;
                };
                if (was.op == Op::Jump && was.target.args.size() > 1 && turns()) {
                    with("arguments turned", [](il::Block&, il::Instruction& x) { std::swap(x.target.args[0], x.target.args[1]); });
                }
                if (was.op == Op::PropDelete || was.op == Op::ElemDelete) with("in other code", [](il::Block&, il::Instruction& x) { x.immI32 ^= 1; });
                if (was.op == Op::PropGet || was.op == Op::MethodCall || was.op == Op::PropSet || was.op == Op::PropDelete || was.op == Op::AccessorDef) {
                    with("another key", [&](il::Block&, il::Instruction& x) { x.keyIndex = x.keyIndex == 0 ? 1 : 0; });
                }
                const bool symmetric = was.op == Op::CmpEq || was.op == Op::StrictEq;
                if (was.operands.size() > 1 && was.operands[0] != was.operands[1] && !symmetric) {
                    with("operands turned", [](il::Block&, il::Instruction& x) { std::swap(x.operands[0], x.operands[1]); });
                }
            }
            if (fn.blocks[b].handler != il::kNoBlock) {
                // One nothing is thrown in needs none, and one that closes an iterator
                // has nothing to do where only the iterator itself, or a read by index, throws.
                if (std::none_of(fn.blocks[b].instructions.begin(), fn.blocks[b].instructions.end(), [&](const il::Instruction& x) {
                        const bool ofIteration = x.op == Op::IterStep || x.op == Op::IterValue || x.op == Op::IterRest || x.op == Op::IterClose ||
                                                 x.op == Op::ElemGet || (x.op == Op::PropGet && x.immI32 == il::kPropGetArrayLength) || x.op == Op::Unbox;
                        const bool skips = x.op == Op::Call && c.lowered.functions[x.calleeIndex].name == "bronze_iter_skip";
                        return il::canThrow(x) && !ofIteration && !skips;
                    })) continue;
                il::Module m = c.lowered;
                m.functions[f].blocks[b].handler = il::kNoBlock;
                compareChanged(f, "no handler of block " + std::to_string(b), m);
            }
        }
    }
    MESSAGE(changed << " changed functions, " << taken << " taken for their own");
    CHECK(changed > 150);
    CHECK(taken == 0);
}

// Functions compared with their source (js_compare.h): the forms it covers are
// shown, and a function that does something else than its source is not.

#include <doctest/doctest.h>

#include "abi/bronze_abi.h"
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
#include <set>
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

constexpr const char* kClasses = R"JS(
class Base { constructor(a) { this.a = a; } get twice() { return this.a * 2; } set twice(v) { this.a = v; } m(x) { return x; } static of(a) { return new this(a); } }
class Derived extends Base { b = this.a; constructor(a, f) { f(a); super(a, 1); this.c = new.target; } m(x) { super.twice = x; return super.m(x) + super[x]; } static of(a) { return super.of(a); } }
class Kept { #x = 1; #y; static #n = 0; static who = () => this; static [each(() => Kept)] = 1; constructor(y) { this.#y = y; Kept.#n++; } #sum() { return this.#x + this.#y; } get #both() { return this.#sum(); } set #both(v) { this.#x = v; } add(o) { this.#both = o.#both; return #x in o && Kept.#n; } wrong(o) { o.#sum = o; } }
class Bare extends Base { }
class Early extends Base { constructor(f) { const get = () => this.a; f(get); super(f); } }
class Gives extends Base { constructor(a) { super(a); if (a) return a; } }
function computed(k, B) { return class Named extends B { [k(() => Named)] = k; static [k + 1] = () => this; [k]() { return Named; } get [k]() { return 1; } static { k(this); } }; }
function named() { const Mine = class { }; return { Mine, Other: class { static name = () => this; } }; }
function each() { const all = []; for (let i = 0; i < 3; i++) all.push(class { n = i; }); return all; }
Derived.of(1); new Kept(2).add(new Kept(3)); new Bare(1); new Early(each); new Gives(0); computed(each, Base); named();
)JS";

// The compiled code asks before the second `super()` whether it is one, and has code for that it is not.
constexpr const char* kTwice = R"JS(
class Base { }
function again(f) { class Twice extends Base { constructor() { super(1); try { super(2); } catch (e) { f(e); } } } return new Twice(); }
again((e) => e);
)JS";

constexpr const char* kSuspending = R"JS(
function* gives(a, b = a) { const c = yield a; if (c) return b; yield* [b, c]; return (yield) + 1; }
function* cleans(f) { let s = 0; try { for (;;) s += yield f(s); } catch (e) { yield e; } finally { f(yield s); } }
function* closes(all, o) { for (const x of all) { [o.x, o[yield x]] = x; if (yield* o.of(x)) return x; } }
async function waits(p, f) { try { return await p; } catch (e) { return f(await e); } finally { await f(); } }
async function sums(ps) { let s = 0; for (const p of ps) s += await p; return s; }
async function each(all, f) { outer: for await (const x of all) { if (x < 0) continue; for await (f.x of x) { if (f.x) break outer; if (f(x)) return f.x; } } }
async function* streams(all, f) { try { for await (const [a] of all) yield a; return f(); } finally { yield* f; } }
async function* ends(f) { if (f) return; yield f; return f; }
const later = async (x) => (await x).y;
class Queue { #n = 0; async take(x) { this.#n += await x; return this.#n; } *[Symbol.iterator]() { yield this.#n; } static async *of(...all) { for (const x of all) yield () => x; } }
function nested(n) { function* down(k) { if (k) yield* down(k - 1); yield n; } return down(n); }
gives(1); cleans(gives); closes([], {}); waits(1, later); sums([]); each([], later); streams([], later); ends(0); new Queue().take(1); nested(1);
)JS";

// `arguments`, definitions, and the functions and objects with a scope of their own.
constexpr const char* kDefines = R"JS(
function hands(f, a) { return f.apply(a, arguments); }
function handsLate(f, a) { return f.g.apply(a.x, arguments); }
function count() { return arguments.length > 1 ? arguments[1] : arguments.length; }
function gives(a) { const all = arguments; return [all, () => arguments[a]]; }
function mapped(a, b) { arguments[0] = b; return a; }
function defines(o, v) { return Object.defineProperty(o, 'x', { value: v, writable: true, enumerable: false }); }
function definesAll(o, f) { Object.defineProperties(o, { a: { value: () => o }, b: { value: f(o), configurable: true }, c: { enumerable: true } }); return o; }
function keyed(o, k) { return { get [k]() { return o; }, set [k](v) { o = v; }, get 0() { return k; } }; }
function finds(n) { return (function down(k) { return k ? down(k - 1) : n; })(n); }
function above(o) { return { x: o, m(k) { super.x = k; return super.m(k); }, get y() { return super.y; } }; }
function picks(x, f) { switch (x) { case f(() => y): let y = 1; case 2: y = 3; f(z); break; default: class C { } function z() { return C; } } return x; }
function within(f, c) { if (c) { function g() { return f; } f(g); } return g; }
function ends(o, k) { return (o?.a.b)(k) + (o?.[k])?.(o) + (o?.f())(k); }
hands(count, 1); handsLate({ g: count }, {}); gives(0); mapped(1, 2); defines({}, 1); definesAll({}, finds); keyed({}, 'k'); finds(2);
above(1); picks(2, count); within(count, 1); ends({ a: { b: count }, x: count, f: () => count }, 'x');
)JS";

// Loops that are functions of their own, calls of functions of a scope around,
// writes of names nothing declares, and tagged templates.
constexpr const char* kApart = R"JS(
async function sums(all, p) { let s = 0, n = 0; for (const x of all) { s += x; n++; } await p; return s / n; }
async function finds(all, x, p) { await p; for (let i = 0; i < all.length; i++) { if (all[i] === x) return i; if (all[i] < 0) break; } await p; return x; }
async function fails(all, p) { let n = 0; try { for (let i = 0; i < all.length; i++) { n = i; all[i].f(); } } catch (e) { await p; return [n, e]; } return n; }
function* powers(n) { for (let r = 1; ; r++) { let s = 1; for (let i = 0; i < n; i++) s = s * r; yield s; } }
function counts(n) { let c = 0; function up(k) { c += k; return c; } function twice(k) { return up(k) + up(k + 1); } const far = () => { let own = n; const f = () => own + twice(n); return f(); }; return twice(n) + far(); }
function even(n) { function is(k) { if (k === 0) return true; return isNot(k - 1); } function isNot(k) { if (k === 0) return false; return is(k - 1); } return is(n); }
function leaks(v) { leaked = v; return leaked; }
function leaksNot(v) { 'use strict'; leaked = v; }
function tags(t, a) { return t`x${a}\n` === t.of`${a}\u{zz}${1}`; }
sums([1], 1); finds([1], 1, 1); fails([1], 1); powers(2); counts(1); even(3); leaks(1); leaksNot(2); tags((s) => s, 1);
)JS";

// Every function of the program is shown to be its source's.
void allTheirOwn(const char* program, size_t least) {
    const Compiled c = compile(program);
    const check::JsProgramCheck result = check::compareWithSource(*c.source, c.lowered);
    CHECK(result.functions.size() >= least);
    for (const JsFunctionCheck& f : result.functions) {
        CHECK_MESSAGE(f.verdict == JsFunctionCheck::Same, f.name << ": " << f.why);
        CHECK(f.states > 0);
    }
}

}  // namespace

// `noChange`: the changes after which a function still does the same, and how often there is each.
static void noneTakenChanged(const char* program, size_t least, std::map<std::string, int> noChange = {});

TEST_CASE("compared with the source: every function of ordinary code is shown to be its own") {
    allTheirOwn(kProgram, 25);
}
TEST_CASE("compared with the source: every class and its functions are shown to be their own") {
    allTheirOwn(kClasses, 30);
    allTheirOwn(kTwice, 4);
}
TEST_CASE("compared with the source: every generator and async function is shown to be its own") {
    allTheirOwn(kSuspending, 16);
    allTheirOwn("const x = await 1;\nfor (const f of [x, () => x]) await f;\nfor await (const y of [x]) await y;\n", 2);
}

TEST_CASE("compared with the source: functions with `arguments`, definitions and scopes of their own are shown to be theirs") {
    allTheirOwn(kDefines, 20);
}

TEST_CASE("compared with the source: loops and functions called apart, global names and tagged templates are shown to be the source's") {
    allTheirOwn(kApart, 15);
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

TEST_CASE("compared with the source: a constant is the one of the scope around, where others have its name") {
    // `dt / 2` of the first is what the second has as `dt`.
    allTheirOwn(R"(
function first(use) {
    const dt = 1 / 60;
    const step = () => { use(dt / 2); use(dt / 2); };
    step();
    return step;
}
function second(use) {
    const dt = 1 / 120, rows = [];
    const run = (n) => { for (let i = 0; i < n; i++) use(dt); rows.push(n); };
    run(2);
    return run;
}
first(String);
second(String);
)", 4);
}

TEST_CASE("compared with the source: what it does not walk is said to be not covered") {
    const Compiled c = compile(
        "function kept(a) { return eval(a); }\n"
        "function twice(f) { f.g.apply(f.x, arguments); return arguments.length; }\n"  // what `apply` is may have changed them
        "kept(''); twice({});\n");
    int seen = 0;
    for (const JsFunctionCheck& f : check::compareWithSource(*c.source, c.lowered).functions) {
        if (f.name != "kept" && f.name != "twice") continue;
        ++seen;
        CHECK_MESSAGE(f.verdict == JsFunctionCheck::NotCovered, f.name);
        CHECK(!f.why.empty());
    }
    CHECK(seen == 2);
}

TEST_CASE("compared with the source: a function changed in any instruction is not taken for its own") {
    noneTakenChanged(kProgram, 150);
}
TEST_CASE("compared with the source: a class changed in any instruction is not taken for its own") {
    noneTakenChanged(kClasses, 450,
                     {// Slots for `super` to start from, of classes with none in them, and a new record's undefined.
                      {"computed: env.set of block 0 left out", 2},
                      {"named: env.set of block 0 left out", 1},
                      {"Early: env.set of block 0 left out", 1},
                      {"the top level: env.set of block 0 left out", 4},
                      {"the top level: env.set of block 0 another slot", 3},
                      // Once `super()` has returned, both slots have what it gave.
                      {"Early: env.get of block 0 another slot", 1},
                      // No code can call a method before the class has its name, and none asks for the top level's before it has one.
                      {"Named.: env.get.tdz of block 0 another", 1},
                      {"Kept: env.get.tdz of block 0 another", 1},
                      {"Kept.add: env.get.tdz of block 1 another", 1},
                      {"the top level: env.init.tdz of block 0 left out", 1},
                      {"the top level: env.get.tdz of block 0 another", 2},
                      // Two Strings are the same loosely where they are strictly.
                      {"Gives: strict.eq of block 1 another", 1},
                      {"Gives: strict.eq of block 5 another", 1}});
}

TEST_CASE("compared with the source: a function that can stop changed in any instruction is not taken for its own") {
    noneTakenChanged(kSuspending, 300,
                     {// As of the classes above.
                      {"the top level: env.init.tdz of block 0 left out", 1},
                      {"the top level: env.set of block 0 left out", 1},
                      // Closing an iterator that was closed already, or failed closing, does nothing.
                      {"each: no handler of block 24", 1},
                      {"each: no handler of block 30", 1},
                      {"each: no handler of block 35", 1},
                      {"each: no handler of block 41", 1},
                      // What closing one quietly gives to wait for never fails.
                      {"each: coro.mode of block 42 always the next", 1},
                      {"each: const.i32 of block 42 one more", 1},
                      {"each: coro.mode of block 46 always the next", 1},
                      {"each: const.i32 of block 46 one more", 1},
                      {"streams: coro.mode of block 30 always the next", 1},
                      {"streams: const.i32 of block 30 one more", 1}});
}

TEST_CASE("compared with the source: a definition or a use of `arguments` changed is not taken for its own") {
    noneTakenChanged(kDefines, 250,
                     {// A new record's undefined.
                      {"picks: env.set of block 0 left out", 1},
                      {"within: env.set of block 0 left out", 1},
                      // The function `z` has its value before anything can ask.
                      {"picks: env.init.tdz of block 0 left out", 1},
                      {"picks: env.get.tdz of block 2 another", 1},
                      {"picks: env.get.tdz of block 3 another", 1},
                      // `y` is written again before anything reads it.
                      {"picks: const.f64 of block 1 one more", 1},
                      // Both are undefined.
                      {"ends: jump of block 1 arguments turned", 1},
                      {"ends: jump of block 4 arguments turned", 1}});
}

TEST_CASE("compared with the source: a loop or a function called apart that is changed is not taken for its own") {
    noneTakenChanged(kApart, 340,
                     {// Both sums start at 0.
                      {"sums: jump of block 5 arguments turned", 1},
                      {"sums: call of block 8 operands turned", 1},
                      {"sums.body.loop0: jump of block 0 arguments turned", 1},
                      // The functions in these slots are called by themselves, and nothing reads them there.
                      {"counts: env.set of block 0 left out", 2},
                      {"counts: env.set of block 0 another slot", 1},
                      {"even: env.set of block 0 left out", 1},
                      {"even: env.set of block 0 another slot", 1},
                      // The directive, which is a value for nothing.
                      {"leaksNot: box of block 0 another string", 1},
                      // Where the loop's index is not read after it, or not on this way out.
                      {"finds: env.get of block 3 another slot", 1},
                      {"finds.body.loop0: env.set of block 9 left out", 2},
                      {"finds.body.loop0: env.set of block 9 another slot", 1},
                      {"finds.body.loop0: env.set of block 10 left out", 1},
                      {"finds.body.loop0: env.set of block 10 another slot", 1},
                      {"finds.body.loop0: env.set of block 11 left out", 2},
                      {"finds.body.loop0: env.set of block 11 another slot", 1},
                      {"powers.body.loop0: env.set of block 4 left out", 1},
                      // Every way out but the first is the second.
                      {"finds.body.loop0: const.i32 of block 10 one more", 1}});
}

// Each instruction of each function made another in one way at a time.
static void noneTakenChanged(const char* program, size_t least, std::map<std::string, int> noChange) {
    const Compiled c = compile(program);
    std::map<uint32_t, std::string> covered;
    std::vector<std::pair<uint32_t, std::string>> all;  // with the bodies some of them start
    for (const JsFunctionCheck& f : check::compareWithSource(*c.source, c.lowered).functions) {
        if (f.verdict != JsFunctionCheck::Same) continue;
        covered[f.function] = f.name;
        all.emplace_back(f.function, f.name);
        const il::Instruction& first = c.lowered.functions[f.function].blocks.at(0).instructions.at(0);
        if (first.op == il::Op::CoroStart) all.emplace_back(first.calleeIndex, f.name);
    }
    for (uint32_t f = 0; f < c.lowered.functions.size(); ++f) {
        if ((c.lowered.functions[f].descFlags & BRONZE_FN_DESC_PART) != 0) all.emplace_back(f, c.lowered.functions[f].name);
    }
    size_t changed = 0, taken = 0;
    const auto compareChanged = [&](const std::string& name, const std::string& what, const il::Module& m) {
        ++changed;
        // What a function takes for granted of a scope around it is found wrong where that is.
        const auto all = check::compareWithSource(*c.source, m).functions;
        const bool same = std::all_of(all.begin(), all.end(), [&](const JsFunctionCheck& f) {
            return !covered.contains(f.function) || f.verdict == JsFunctionCheck::Same;
        });
        if (!same) return;
        ++taken;
        const auto known = noChange.find(name + ": " + what);
        const bool expected = known != noChange.end() && known->second > 0;
        CHECK_MESSAGE(expected, name <<" is taken for its own with " << what);
        if (expected) --known->second;
    };
    using il::Op;
    const auto isAny = [](Op op, std::initializer_list<Op> of) { return std::find(of.begin(), of.end(), op) != of.end(); };
    const std::map<Op, Op> kOther = {
        {Op::Add, Op::Sub},         {Op::Mul, Op::Div},       {Op::CmpLt, Op::CmpLe},   {Op::RelLt, Op::RelLe},
        {Op::RelLe, Op::RelLt},     {Op::StrictEq, Op::LooseEq}, {Op::BitOr, Op::BitAnd}, {Op::EnvGetTdz, Op::EnvGet},
        {Op::IsNullish, Op::IsObject}, {Op::ToNumeric, Op::ToStr}, {Op::Neg, Op::BitNot},
        {Op::IsNumber, Op::IsObject}};
    for (const auto& entry : all) {
        const uint32_t f = entry.first;
        const std::string& name = entry.second;
        const il::Function& fn = c.lowered.functions[f];
        for (size_t b = 0; b < fn.blocks.size(); ++b) {
            for (size_t i = 0; i < fn.blocks[b].instructions.size(); ++i) {
                const il::Instruction& was = fn.blocks[b].instructions[i];
                const std::string at = std::string(il::opName(was.op)) + " of block " + std::to_string(b);
                const auto with = [&](const char* how, const std::function<void(il::Block&, il::Instruction&)>& change) {
                    il::Module m = c.lowered;
                    il::Block& block = m.functions[f].blocks[b];
                    change(block, block.instructions[i]);
                    compareChanged(name, at + " " + how, m);
                };
                if (const auto o = kOther.find(was.op); o != kOther.end()) {
                    with("another", [&](il::Block&, il::Instruction& x) { x.op = o->second; });
                }
                if (isAny(was.op, {Op::ClassExtend, Op::MethodDef, Op::MethodDefComputed, Op::AccessorDefComputed, Op::PrivateAdd, Op::PrivateSet, Op::SuperSet})) {
                    with("left out", [&](il::Block& all, il::Instruction&) { all.instructions.erase(all.instructions.begin() + static_cast<std::ptrdiff_t>(i)); });
                }
                if (isAny(was.op, {Op::AccessorDef, Op::AccessorDefComputed, Op::SuperSet})) {
                    with("of the other kind", [](il::Block&, il::Instruction& x) { x.immI32 ^= 1; });
                }
                if (was.op == Op::DefineOwnAttr) {
                    with("left out", [&](il::Block& all, il::Instruction&) { all.instructions.erase(all.instructions.begin() + static_cast<std::ptrdiff_t>(i)); });
                    with("another key", [&](il::Block&, il::Instruction& x) { x.keyIndex = x.keyIndex == 0 ? 1 : 0; });
                    // Whether each field is there; and what it is, where it is.
                    for (int32_t field : {0x01, 0x02, 0x08, 0x20}) {
                        with("with a field more or less", [&](il::Block&, il::Instruction& x) { x.immI32 ^= field; });
                        if (field != 0x01 && (was.immI32 & field) != 0) {
                            with("with an attribute turned", [&](il::Block&, il::Instruction& x) { x.immI32 ^= field << 1; });
                        }
                    }
                }
                if (was.op == Op::Call && c.lowered.functions[was.calleeIndex].needsEnv) {
                    with("with the scope around", [](il::Block&, il::Instruction& x) { x.callEnvHops = x.callEnvHops == il::Instruction::kNoEnvHops ? 1 : x.callEnvHops + 1; });
                }
                if (was.op == Op::Call && c.lowered.functions[was.calleeIndex].name == "bronze_put_unresolved") {
                    with("in other code", [&](il::Block& all, il::Instruction& x) {
                        for (il::Instruction& strict : all.instructions) {
                            if (strict.result == x.operands[2]) strict.immI32 ^= 1;
                        }
                    });
                }
                if (was.op == Op::TemplateCached) with("of another place", [](il::Block&, il::Instruction& x) { x.immI32 ^= 1; });
                if (was.op == Op::Box && was.operands.empty()) with("another string", [](il::Block&, il::Instruction& x) { x.keyIndex = x.keyIndex == 0 ? 1 : 0; });
                if (was.op == Op::ApplyArgs) {
                    with("of another number", [](il::Block&, il::Instruction& x) { x.operands[2] = x.operands[1]; });
                    if (was.operands.size() > 3) with("of one less", [](il::Block&, il::Instruction& x) { x.operands.pop_back(); });
                    if (was.operands.size() > 4) with("in another order", [](il::Block&, il::Instruction& x) { std::swap(x.operands[3], x.operands[4]); });
                }
                if (was.op == Op::PrivateMisuse) with("for another reason", [](il::Block&, il::Instruction& x) { x.immI32 = (x.immI32 + 1) % 3; });
                if (isAny(was.op, {Op::MethodDef, Op::SuperGet, Op::SuperSet, Op::PrivateMisuse})) {
                    with("another key", [&](il::Block&, il::Instruction& x) { x.keyIndex = x.keyIndex == 0 ? 1 : 0; });
                }
                if (was.op == Op::CreateFunction) {
                    with("another function", [&](il::Block&, il::Instruction& x) { x.calleeIndex = x.calleeIndex == f ? f + 1 : f; });
                }
                if (isAny(was.op, {Op::CoroStart, Op::CoroSuspend})) {
                    for (int32_t kind = 0; kind < 4; ++kind) {
                        if (kind != was.immI32) with("of another kind", [&](il::Block&, il::Instruction& x) { x.immI32 = kind; });
                    }
                }
                // How it was resumed, and what is asked of that.
                const bool ofMode = std::any_of(fn.blocks[b].instructions.begin(), fn.blocks[b].instructions.end(), [&](const il::Instruction& x) {
                    return (x.op == Op::CmpEq || x.op == Op::Box) && std::find(x.operands.begin(), x.operands.end(), was.result) != x.operands.end();
                });
                if (was.op == Op::ConstI32 && ofMode) with("one more", [](il::Block&, il::Instruction& x) { ++x.immI32; });
                if (was.op == Op::CoroMode) {
                    with("always the next", [](il::Block&, il::Instruction& x) {
                        x.op = Op::ConstI32;
                        x.immI32 = 0;
                    });
                }
                if (isAny(was.op, {Op::IterClose, Op::AsyncIterClose})) with("of the other kind", [](il::Block&, il::Instruction& x) { x.immI32 ^= 1; });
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
                                                 x.op == Op::ElemGet || (x.op == Op::PropGet && x.immI32 == il::kPropGetArrayLength) || x.op == Op::Unbox ||
                                                 // A throw it is resumed with is one of the block after.
                                                 x.op == Op::CoroSuspend || (x.op == Op::AsyncIterClose && x.immI32 != 0);
                        const bool skips = x.op == Op::Call && c.lowered.functions[x.calleeIndex].name == "bronze_iter_skip";
                        return il::canThrow(x) && !ofIteration && !skips;
                    })) continue;
                il::Module m = c.lowered;
                m.functions[f].blocks[b].handler = il::kNoBlock;
                compareChanged(name, "no handler of block " + std::to_string(b), m);
            }
        }
    }
    MESSAGE(changed << " changed functions, " << taken << " that do the same");
    CHECK(changed > least);
    for (const auto& [what, times] : noChange) CHECK_MESSAGE(times == 0, what << " is not taken for its own");
}

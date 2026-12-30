// Changes planted in lowered programs (plant.h), and what the comparison with
// the source (js_compare.h) says of a function's object and of the functions
// around it.

#include <doctest/doctest.h>

#include "abi/bronze_abi.h"
#include "check/js_compare.h"
#include "check/plant.h"
#include "il/il.h"
#include "lex/lexer.h"
#include "lower/lower.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

#include <memory>
#include <set>
#include <string>

using namespace bronze;
using check::JsFunctionCheck;

namespace {

struct Compiled {
    std::unique_ptr<ast::Module> source;
    il::Module lowered;
};

Compiled compile(const std::string& text) {
    SourceSet sources;
    const auto& buffer = sources.add("planted.js", text);
    DiagnosticSink diags;
    Compiled c;
    c.source = Parser(Lexer(buffer, diags).lex(), diags).parseModule("planted.js");
    REQUIRE_MESSAGE(c.source, diags.render(sources));
    const auto inferred = types::inferModule(*c.source, diags);
    REQUIRE_MESSAGE(inferred, diags.render(sources));
    auto lowered = lower::lowerModule(*c.source, diags, &*inferred, nullptr, &sources);
    REQUIRE_MESSAGE(lowered, diags.render(sources));
    c.lowered = std::move(*lowered);
    return c;
}

il::Function& named(il::Module& m, const std::string& name) {
    for (il::Function& f : m.functions) {
        if (f.name == name) return f;
    }
    FAIL("no function " << name);
    return m.functions[0];
}

bool allSame(const Compiled& c, const il::Module& m) {
    for (const JsFunctionCheck& f : check::compareWithSource(*c.source, m).functions) {
        if (f.verdict != JsFunctionCheck::Same) return false;
    }
    return true;
}

constexpr const char* kProgram = R"JS(
function plain(a, b = 1) { return a - b; }
const { kept = function written(x) { return x; } } = {};
const arrow = (a) => a * 2;
function* gives(n) { yield n; }
class Base { constructor(x) { this.x = x; } }
console.log(plain(1), kept(2), arrow(3), gives(4), new Base(5));
)JS";

}  // namespace

TEST_CASE("compared with the source: what a function's object says of itself is the source's") {
    const Compiled c = compile(kProgram);
    REQUIRE(allSame(c, c.lowered));
    const auto differs = [&](const char* function, const char* what, auto change) {
        il::Module m = c.lowered;
        change(named(m, function));
        CHECK_MESSAGE(!allSame(c, m), function << " is taken for its own with " << what);
    };
    for (const char* f : {"plain", "written", "gives", "Base"}) {
        differs(f, "another length", [](il::Function& fn) { ++fn.requiredArgs; });
        differs(f, "the other kind of code", [](il::Function& fn) { fn.isStrict = !fn.isStrict; });
        differs(f, "or without [[Construct]]", [](il::Function& fn) { fn.fnFlags ^= BRONZE_ABI_FN_FLAG_CONSTRUCT; });
        differs(f, "or without a prototype", [](il::Function& fn) { fn.fnFlags ^= BRONZE_ABI_FN_FLAG_PROTOTYPE; });
        differs(f, "a class or none", [](il::Function& fn) { fn.fnFlags ^= BRONZE_ABI_FN_FLAG_CLASS_CTOR; });
    }
    differs("written", "another name", [](il::Function& fn) { fn.nameKeyIndex = fn.nameKeyIndex == 0 ? 1 : 0; });
}

TEST_CASE("compared with the source: a function in one that is not covered is not settled") {
    const Compiled c = compile(
        "function far(a) { eval(a); return () => () => a; }\n"
        "function near(a) { return () => a; }\n"
        "far(''); near('');\n");
    // The top level makes `far`, so it is not covered either, and nobody is left to ask.
    size_t same = 0;
    for (const JsFunctionCheck& f : check::compareWithSource(*c.source, c.lowered).functions) {
        if (f.verdict != JsFunctionCheck::Same) continue;
        ++same;
        CHECK_MESSAGE(!f.settled, f.name);
    }
    CHECK(same > 0);
    const Compiled whole = compile(kProgram);
    for (const JsFunctionCheck& f : check::compareWithSource(*whole.source, whole.lowered).functions) CHECK_MESSAGE(f.settled, f.name);
}

TEST_CASE("planted changes: the same one each time, of a program that stays one") {
    const Compiled c = compile(kProgram);
    std::set<std::string> kinds;
    for (uint32_t f = 0; f < c.lowered.functions.size(); ++f) {
        if (c.lowered.functions[f].isExternal) continue;
        for (uint64_t seed = 1; seed <= 20; ++seed) {
            const check::PlantedAt at{f, seed};
            const auto read = check::PlantedAt::read(at.text());
            REQUIRE(read);
            CHECK(read->function == f);
            CHECK(read->seed == seed);
            il::Module one = c.lowered, other = c.lowered;
            const check::Planted a = check::plant(one, at), b = check::plant(other, at);
            CHECK(a.kind == b.kind);
            CHECK(a.what == b.what);
            if (!a.kind.empty()) kinds.insert(a.kind);
        }
    }
    CHECK(kinds.size() >= 5);
    CHECK(!check::PlantedAt::read("3"));
    CHECK(!check::PlantedAt::read("a:b"));
}

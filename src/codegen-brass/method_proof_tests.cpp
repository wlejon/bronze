// Method calls: the compiled call, its site's forms and its stub, against the
// standard's steps (check/prove_method_mir.h).

#include "check/prove_method_mir.h"
#include "codegen-brass/proof_tests.h"

#include <doctest/doctest.h>

#include <iterator>
#include <string>

using namespace bronze;
using namespace bronze::proof_tests;
using check::ReadProof;

namespace {
constexpr const char* kCalls = R"JS(
function none(o) { return o.act(); }
function one(o, a) { return o.act(a); }
function three(o, a, b, c) { return o.act(a, b, c); }
)JS";
}  // namespace

TEST_CASE("operator proof: a compiled method call is the standard's, its site and stub included") {
    const Compiled compiled[2] = {tryCompile(kCalls, false), tryCompile(kCalls, true)};
    for (const Compiled& c : compiled) REQUIRE_MESSAGE(c.error.empty(), c.error);
    const std::pair<const char*, uint32_t> all[] = {{"none", 0}, {"one", 1}, {"three", 3}};
    ReadProof proofs[2 * std::size(all)];
    sideBySide(std::size(proofs), [&](size_t i) {
        const Compiled& c = compiled[i % 2];
        const il::Function* f = findIl(c.il, all[i / 2].first);
        const brass::Function* mir = f ? findMir(*c.mir, *f) : nullptr;
        if (mir) proofs[i] = check::proveCompiledMethodCall(*mir, f->firstSourceParam(), all[i / 2].second);
    });
    for (size_t i = 0; i < std::size(proofs); ++i) {
        MESSAGE(std::string(all[i / 2].first) << (i % 2 ? ", optimized: " : ": ") << proofs[i].stats.queries << " queries, answered by itself in "
                                              << proofs[i].answered << " cases " << proofs[i].failure);
        CHECK(proofs[i].proven);
        CHECK(proofs[i].stats.undecided == 0);
        // Every kind of object, a Number, a String, and the table's own
        // property and eight links.
        CHECK(proofs[i].answered >= 14);
    }
}

TEST_CASE("operator proof: a miscompiled method call is refuted") {
    const Mutations m = mutateConstants(kCalls, "one", {"method_call_stub"}, [](const brass::Function& mir, size_t from) {
        return check::proveCompiledMethodCall(mir, from, 1).proven;
    });
    MESSAGE(m.made << " constants changed, " << m.refuted << " refuted; accepted:" << m.accepted);
    CHECK(m.refuted * 10 >= m.made * 7);
}

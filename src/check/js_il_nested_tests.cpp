// Certified JS-AST -> Bronze IL for functions that are not top-level
// declarations: which source function an IL function is compared with, and what
// a name it does not bind may be taken for.

#include <doctest/doctest.h>

#include "check/prove_equiv.h"
#include "check/prove_js_il_equiv.h"
#include "il/il.h"

#include <string>
#include <vector>

using namespace bronze;
using brass::verify::EquivStatus;

namespace {

struct Proof {
    std::string text;  // the function's source
    EquivStatus status;
    std::string diagnostic;
};

// Every function of `src`, proven against the source it came from.
std::vector<Proof> proveAll(const std::string& src) {
    il::Module mod;
    std::string err;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(src, "js_il_nested.js", mod, &err), err);
    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.domainMin = -1000;
    opts.domainMax = 1000;
    std::vector<Proof> out;
    for (const il::Function& fn : mod.functions) {
        if (fn.isExternal || fn.isEntryPoint || fn.sourceEnd == 0) continue;
        const auto cert = check::proveJsSourceToIlEquivCertified(src, mod, fn, opts);
        if (cert.is_equivalent()) {
            std::string zerr;
            CHECK_MESSAGE(check::verifyJsSourceToIlCertificate(src, mod, fn, cert, opts, &zerr), zerr);
        }
        out.push_back({src.substr(fn.sourceBegin, fn.sourceEnd - fn.sourceBegin), cert.equiv.status,
                       cert.equiv.diagnostic});
    }
    return out;
}

const Proof& of(const std::vector<Proof>& proofs, const std::string& part) {
    const Proof* match = nullptr;
    for (const Proof& p : proofs) {
        if (p.text.find(part) != std::string::npos && (!match || p.text.size() < match->text.size())) match = &p;
    }
    REQUIRE_MESSAGE(match != nullptr, part);
    return *match;
}

void checkProven(const std::vector<Proof>& proofs, const std::string& part) {
    const Proof& p = of(proofs, part);
    CHECK_MESSAGE(p.status == EquivStatus::ProvenEquivalent, p.text << ": " << p.diagnostic);
}

void checkUnsupported(const std::vector<Proof>& proofs, const std::string& part) {
    const Proof& p = of(proofs, part);
    CHECK_MESSAGE(p.status == EquivStatus::Unsupported, p.text << ": " << p.diagnostic);
}

}  // namespace

TEST_CASE("Certified JS-AST -> Bronze IL: arrows, function expressions, methods, accessors, nested declarations") {
    const auto proofs = proveAll(R"JS(
const arrow = (a) => (a | 0) + 11;
const expr = function (a, b) { return (a ^ b) - 12; };
const obj = { m(a) { return (a & 7) + 13; }, get g() { return 14; } };
class C { m(a) { return (a | 0) * 15; } static s(a) { return a - 16; } }
function outer() {
    function inner(a) { if (a > 17) return 1; return 0; }
    return inner;
}
[arrow, expr, obj, C, outer()].forEach((v) => v);
)JS");
    for (const char* part : {"+ 11", "- 12", "+ 13", "return 14", "* 15", "- 16", "a > 17"}) {
        checkProven(proofs, part);
    }
}

TEST_CASE("Certified JS-AST -> Bronze IL: functions of one name are each compared with their own source") {
    const auto proofs = proveAll(R"JS(
function one() { function f(a) { return a + 21; } return f; }
function two() { function f(a) { return a + 22; } return f; }
function f(a) { return a + 23; }
)JS");
    for (const char* part : {"a + 21", "a + 22", "a + 23"}) checkProven(proofs, part);
}

TEST_CASE("Certified JS-AST -> Bronze IL: a name an enclosing scope may bind is not a global or a top-level helper") {
    const auto proofs = proveAll(R"JS(
function helper(a) { return a + 1; }
function shadowsMath(Math) { return (a) => Math.abs(a) + 31; }
function shadowsHelper() { const helper = (a) => a + 2; return (a) => helper(a) + 32; }
function shadowsUndefined(undefined) { return (a) => a === undefined ? 33 : 0; }
)JS");
    for (const char* part : {"+ 31", "+ 32", "33 : 0"}) checkUnsupported(proofs, part);

    const auto plain = proveAll(R"JS(
function helper(a) { return a + 1; }
function outer() { return (a) => Math.abs(helper(a)) + 41; }
)JS");
    checkProven(plain, "+ 41");
}

TEST_CASE("Certified JS-AST -> Bronze IL: a class constructor is not compared with its body's value") {
    const auto proofs = proveAll("class K { constructor(a) { return 51; } }\nnew K(1);\n");
    for (const Proof& p : proofs) CHECK_MESSAGE(p.status == EquivStatus::Unsupported, p.text << ": " << p.diagnostic);
}

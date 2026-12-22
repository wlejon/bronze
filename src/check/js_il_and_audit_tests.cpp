#include <doctest/doctest.h>

#include "check/package_audit.h"
#include "check/prove_equiv.h"
#include "check/prove_js_il_equiv.h"
#include "il/verifier.h"
#include "support/diagnostics.h"

#include <brass/verify/sat_proof.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace bronze;

namespace {

const il::Function* findIlFn(const il::Module& mod, std::string_view name) {
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) return &f;
    }
    return nullptr;
}

il::Function* findIlFnMut(il::Module& mod, std::string_view name) {
    for (auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) return &f;
    }
    return nullptr;
}

void writeFile(const std::filesystem::path& p, const std::string& content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    ofs << content;
}

}  // namespace

TEST_CASE("Certified JS-AST -> Bronze IL lowering equivalence: control flow and coercions") {
    const char* src = R"JS(
function branch_and_shadow(a, b) {
    let x = a | 0;
    let y = b | 0;
    let acc = 0;
    if (x < y) {
        let x = (y - a) | 0;
        acc = (x + 3) | 0;
    } else if (x === y) {
        acc = (~x) | 0;
    } else {
        acc = (x ^ (y >>> 1)) | 0;
    }
    return (acc + x) | 0;
}

function switch_fallthrough_and_default(a, b) {
    const k = a & 3;
    let r = b | 0;
    switch (k) {
        case 0:
            r += 10;
        case 1:
            r ^= 5;
            break;
        default:
            r -= 7;
            break;
        case 2:
            r = (r << 1) | 0;
            break;
    }
    return r | 0;
}

function short_circuit_and_coercions(a, b) {
    const x = a | 0;
    const y = b | 0;
    const picked = (x && y) || (x === 0 ? 1 : 2);
    const negBool = !x;
    const dblNeg = !!y;
    const nullishZero = (0 ?? 99);
    const nullishNull = (null ?? 42);
    const nullishUndef = (undefined ?? 7);
    const eqLoose = (null == undefined);
    const coerced = (+negBool) + (+dblNeg) + (+eqLoose);
    return ((picked | 0) + nullishZero + nullishNull + nullishUndef + coerced) | 0;
}

function bounded_loops_and_assign(a) {
    let x = a & 7;
    let sum = 0;
    for (let i = 0; i < 4; ++i) {
        if (i === 2) continue;
        sum = (sum + x + i) | 0;
    }
    let k = 0;
    while (k < 3) {
        if (k === 2) break;
        sum = (sum + k++) | 0;
    }
    let m = 0;
    do {
        sum ^= m;
        m += 1;
    } while (m < 2);
    return sum | 0;
}

function logical_assign_and_neg_zero(a, b) {
    let x = a | 0;
    let y = b | 0;
    x ||= 5;
    y &&= (y + 1) | 0;
    let z = null;
    z ??= 11;
    return -((x + y + z) | 0);
}
)JS";

    il::Module mod;
    std::string err;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(src, "js_il_tv_suite.js", mod, &err), err);
    DiagnosticSink diags;
    REQUIRE(il::verify(mod, diags));

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -10000;
    opts.domainMax = 10000;

    const char* fns[] = {
        "branch_and_shadow",
        "switch_fallthrough_and_default",
        "short_circuit_and_coercions",
        "bounded_loops_and_assign",
        "logical_assign_and_neg_zero",
    };

    for (const char* name : fns) {
        const il::Function* fn = findIlFn(mod, name);
        REQUIRE(fn != nullptr);
        auto cert = check::proveJsSourceToIlEquivCertified(src, mod, *fn, opts);
        INFO("function=" << name << " diag=" << cert.equiv.diagnostic);
        CHECK(cert.is_equivalent());
        CHECK(cert.independently_verified);
        std::string zerr;
        CHECK_MESSAGE(check::verifyJsSourceToIlCertificate(src, mod, *fn, cert, opts, &zerr), zerr);
    }
}

TEST_CASE("Certified JS-AST -> Bronze IL negative mutation and fail-closed checks") {
    const char* src = R"JS(
function add_one(a) {
    const x = a | 0;
    return (x + 1) | 0;
}
function unbounded_loop(a) {
    let x = a | 0;
    let s = 0;
    for (let i = 0; i < x; ++i) s = (s + 1) | 0;
    return s | 0;
}
function uses_obj(a) {
    const o = { v: a | 0 };
    return o.v;
}
)JS";

    il::Module mod;
    std::string err;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(src, "js_il_neg.js", mod, &err), err);

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -1000;
    opts.domainMax = 1000;

    // 1. Mutating an IL constant must be caught as Counterexample (never ProvenEquivalent).
    il::Module mutated = mod;
    il::Function* mfn = findIlFnMut(mutated, "add_one");
    REQUIRE(mfn != nullptr);
    bool mutatedConst = false;
    for (auto& blk : mfn->blocks) {
        for (auto& inst : blk.instructions) {
            if (inst.op == il::Op::ConstF64 && inst.immF64 == 1.0) {
                inst.immF64 = 2.0;
                mutatedConst = true;
                break;
            }
            if (inst.op == il::Op::ConstI32 && inst.immI32 == 1) {
                inst.immI32 = 2;
                mutatedConst = true;
                break;
            }
        }
        if (mutatedConst) break;
    }
    REQUIRE(mutatedConst);
    auto badCert = check::proveJsSourceToIlEquivCertified(src, mutated, *mfn, opts);
    CHECK(badCert.equiv.status == brass::verify::EquivStatus::Counterexample);
    CHECK(!badCert.is_equivalent());

    // 2. Unbounded loop exceeding unroll bound must NOT claim ProvenEquivalent.
    const il::Function* ufn = findIlFn(mod, "unbounded_loop");
    REQUIRE(ufn != nullptr);
    auto unbCert = check::proveJsSourceToIlEquivCertified(src, mod, *ufn, opts);
    CHECK(!unbCert.is_equivalent());

    // 3. Unsupported object allocation must fail closed as Unsupported.
    const il::Function* ofn = findIlFn(mod, "uses_obj");
    REQUIRE(ofn != nullptr);
    auto objCert = check::proveJsSourceToIlEquivCertified(src, mod, *ofn, opts);
    CHECK(objCert.equiv.status == brass::verify::EquivStatus::Unsupported);
    CHECK(!objCert.is_equivalent());

    // 4. Forging/tampering a valid certificate must fail zero-SAT recheck.
    const il::Function* goodFn = findIlFn(mod, "add_one");
    REQUIRE(goodFn != nullptr);
    auto goodCert = check::proveJsSourceToIlEquivCertified(src, mod, *goodFn, opts);
    REQUIRE(goodCert.is_equivalent());
    auto tampered = goodCert;
    REQUIRE(!tampered.vcs.empty());
    tampered.vcs[0].vc_smt2_sha256.bytes[0] ^= 0xffu;
    std::string zerr;
    CHECK(!check::verifyJsSourceToIlCertificate(src, mod, *goodFn, tampered, opts, &zerr));
    CHECK(!zerr.empty());

    // 5. TDZ shadowing & cross-case switch let MUST fail closed (never silently read outer/other-case binding).
    const char* tdzSrc = R"JS(
function self_ref_tdz(a) {
    let x = a | 0;
    { let x = x + 1; return x; }
}
function use_before_decl_tdz(a) {
    let x = a | 0;
    { let y = x; let x = 2; return y; }
}
function switch_tdz(a) {
    switch (a | 0) {
        case 0: let v = 42; break;
        case 1: return v;
    }
    return 0;
}
)JS";
    il::Module tdzMod;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(tdzSrc, "tdz.js", tdzMod, &err), err);
    for (const char* name : {"self_ref_tdz", "use_before_decl_tdz", "switch_tdz"}) {
        const il::Function* fn = findIlFn(tdzMod, name);
        REQUIRE(fn != nullptr);
        auto tdzCert = check::proveJsSourceToIlEquivCertified(tdzSrc, tdzMod, *fn, opts);
        INFO("tdz fn=" << name << " diag=" << tdzCert.equiv.diagnostic);
        CHECK(!tdzCert.is_equivalent());
        CHECK(tdzCert.equiv.status == brass::verify::EquivStatus::Unsupported);
    }

    // 6. !floatMode must fail closed (never coerce undefined -> 0 or cast huge doubles).
    check::CertifiedIlTvOptions intOpts = opts;
    intOpts.floatMode = false;
    auto intCert = check::proveJsSourceToIlEquivCertified(src, mod, *goodFn, intOpts);
    CHECK(intCert.equiv.status == brass::verify::EquivStatus::Unsupported);
    CHECK(!intCert.is_equivalent());
}

TEST_CASE("package_audit security hardening: path traversal, symlink escape, NaN detection, and CLI errors") {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / "bronze_pkg_audit_hardening_test";
    std::error_code ec;
    fs::remove_all(base, ec);

    const fs::path outsideJs = base / "outside_secret.js";
    const fs::path outsideDts = base / "outside_secret.d.ts";
    writeFile(outsideJs, "export function secretFn(x) { return x | 0; }\n");
    writeFile(outsideDts, "export declare function secretFn(x: number): number;\n");

    // 1. Package with traversal in package.json main/types and symlink escape in src/
    const fs::path evilPkg = base / "evil_pkg";
    writeFile(evilPkg / "package.json",
              "{\"name\":\"evil\",\"version\":\"1.0.0\",\"main\":\"../outside_secret.js\",\"types\":\"../outside_secret.d.ts\"}");
    writeFile(evilPkg / "index.js", "export function localOk(x) { return (x | 0) + 1; }\n");
    fs::create_directories(evilPkg / "src");
    fs::create_symlink(outsideJs, evilPkg / "src" / "escape.js", ec);

    std::string pkgName, pkgVer, discErr;
    std::vector<std::string> entries;
    std::map<std::string, check::FunctionDocMeta> docMeta;
    REQUIRE(check::discoverPackageAuditTarget(evilPkg.string(), pkgName, pkgVer, entries, docMeta, discErr));
    CHECK(entries.size() == 1);
    for (const std::string& e : entries) {
        CHECK(e.find("outside_secret") == std::string::npos);
        CHECK(e.find("escape.js") == std::string::npos);
    }
    CHECK(docMeta.count("secretFn") == 0);

    // 1b. Relative JS import escaping package root MUST be blocked by module accessCheck.
    const fs::path importEscapePkg = base / "import_escape_pkg";
    writeFile(importEscapePkg / "package.json",
              "{\"name\":\"imp_esc\",\"version\":\"1.0.0\",\"author\":{\"name\":\"not_pkg\"},\"main\":\"index.js\"}");
    writeFile(importEscapePkg / "index.js",
              "import { secretFn } from '../outside_secret.js';\nexport function leak(x) { return secretFn(x); }\n");
    check::PackageAuditReport escRep = check::auditPackage(importEscapePkg.string());
    CHECK(escRep.loadFailed);
    CHECK(escRep.packageName == "imp_esc");  // depth-1 JSON key, not author.name!

    // 2. Float-mode NaN-producing function (including guarded throw!) and -Infinity @returns violation
    // must NOT be masked, certified Equivalent, or trigger float->int64 UB.
    const fs::path nanJs = base / "nan_test.js";
    writeFile(nanJs,
              "export function bad_nan(x) { return (x - x) / (x - x); }\n"
              "export function guarded_nan(x) { if (x < 0) throw 1; return (x - x) / (x - x); }\n"
              "/** @returns {number} non-negative */\n"
              "export function zero_arg_neg() { return -1; }\n"
              "/** @returns {number} in the range 0 to 1 */\n"
              "export function neg_inf_ret(x) { return (x - x - 1) / (x - x); }\n");
    check::PackageAuditReport nanRep = check::auditPackage(nanJs.string());
    CHECK(!nanRep.loadFailed);
    CHECK(nanRep.counterexampleCount == 4);
    CHECK(nanRep.equivalentCount == 0);

    // 3. CLI error exit codes on missing path, malformed options, nonexistent --fn, and extra args.
    auto runCli = [](std::vector<std::string> args) -> int {
        std::vector<char*> argv;
        for (auto& s : args) argv.push_back(s.data());
        std::ostringstream out, err;
        return check::runAuditCli(static_cast<int>(argv.size()), argv.data(), out, err);
    };
    CHECK(runCli({"bronze", "audit", (base / "does_not_exist").string()}) == 1);
    CHECK(runCli({"bronze", "audit", "--fn"}) == 1);
    CHECK(runCli({"bronze", "audit", "--fn", "--json", nanJs.string()}) == 1);
    CHECK(runCli({"bronze", "audit", "--module-root", "badspec", nanJs.string()}) == 1);
    CHECK(runCli({"bronze", "audit", nanJs.string(), outsideJs.string()}) == 1);
    CHECK(runCli({"bronze", "audit", nanJs.string()}) == 1);  // bad_nan counterexample -> exit 1

    const fs::path safeJs = base / "safe_test.js";
    writeFile(safeJs, "export function inc32(x) { return ((x | 0) + 1) | 0; }\n");
    CHECK(runCli({"bronze", "audit", safeJs.string()}) == 0);
    CHECK(runCli({"bronze", "audit", "--fn", "no_such_fn", safeJs.string()}) == 1);

    // 4. Bare relative filename in CWD and explicitly passed symlink file must both audit cleanly.
    {
        struct CwdGuard {
            fs::path prev;
            ~CwdGuard() {
                std::error_code e;
                fs::current_path(prev, e);
            }
        } cwdGuard{fs::current_path(ec)};
        fs::current_path(base, ec);
        REQUIRE(!ec);
        check::PackageAuditReport relRep = check::auditPackage("safe_test.js");
        CHECK(!relRep.loadFailed);
        CHECK(relRep.equivalentCount == 1);
    }
    const fs::path linkDir = base / "link_dir";
    fs::create_directories(linkDir, ec);
    const fs::path linkFile = linkDir / "linked_safe.js";
    fs::create_symlink(safeJs, linkFile, ec);
    if (!ec) {
        check::PackageAuditReport symRep = check::auditPackage(linkFile.string());
        CHECK(!symRep.loadFailed);
        CHECK(symRep.equivalentCount == 1);
    }

    fs::remove_all(base, ec);
}

#include "cli/verify_lowering_cmd.h"

#include "check/prove_equiv.h"
#include "check/prove_il_mir_equiv.h"
#include "check/prove_js_il_equiv.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "il/verifier.h"
#include "opt/pipeline/pipeline.h"
#include "support/diagnostics.h"

#include <brass/mir/module.hpp>
#include <brass/verify/proof_bundle.hpp>
#include <brass/verify/smt_equiv.hpp>

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace bronze::cli {

namespace {

std::string jsonEsc(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20u) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

const char* equivStatusName(brass::verify::EquivStatus st) noexcept {
    switch (st) {
        case brass::verify::EquivStatus::ProvenEquivalent: return "ProvenEquivalent";
        case brass::verify::EquivStatus::Counterexample:   return "Counterexample";
        case brass::verify::EquivStatus::Unknown:          return "Unknown";
        case brass::verify::EquivStatus::Unsupported:      return "Unsupported";
    }
    return "Unknown";
}

const char* certKindName(brass::verify::ProofCertificateKind k) noexcept {
    switch (k) {
        case brass::verify::ProofCertificateKind::ConstantFalse:      return "ConstantFalse";
        case brass::verify::ProofCertificateKind::LratSatProof:       return "LratSatProof";
        case brass::verify::ProofCertificateKind::SimplexFarkasProof: return "SimplexFarkasProof";
        case brass::verify::ProofCertificateKind::SatModelVerified:   return "SatModelVerified";
        case brass::verify::ProofCertificateKind::HeuristicUnchecked: return "HeuristicUnchecked";
        case brass::verify::ProofCertificateKind::None:               return "None";
    }
    return "None";
}

bool parseStrictI32(std::string_view s, int32_t& out) {
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-') {
        neg = true;
        i = 1;
        if (i == s.size()) return false;
    }
    uint64_t v = 0;
    const uint64_t limit = neg ? (static_cast<uint64_t>(INT32_MAX) + 1ULL)
                               : static_cast<uint64_t>(INT32_MAX);
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        uint64_t d = static_cast<uint64_t>(s[i] - '0');
        if (v > (limit - d) / 10ULL) return false;
        v = v * 10ULL + d;
    }
    if (neg) {
        out = (v == static_cast<uint64_t>(INT32_MAX) + 1ULL) ? INT32_MIN : -static_cast<int32_t>(v);
    } else {
        out = static_cast<int32_t>(v);
    }
    return true;
}

bool parseDomainSpec(std::string_view spec, int32_t& lo, int32_t& hi) {
    const size_t colon = spec.find(':');
    if (colon == std::string_view::npos) return false;
    if (!parseStrictI32(spec.substr(0, colon), lo)) return false;
    if (!parseStrictI32(spec.substr(colon + 1), hi)) return false;
    return lo <= hi;
}

const il::Function* findIlFnByName(const il::Module& mod, std::string_view name) {
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && f.name == name) return &f;
    }
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && f.displayName == name) return &f;
    }
    return nullptr;
}

const brass::Function* findMirFnForIl(const brass::Module& mod, const il::Function& ilFn) {
    if (const brass::Function* f = mod.get_function(ilFn.name)) return f;
    if (!ilFn.displayName.empty()) {
        if (const brass::Function* f = mod.get_function(ilFn.displayName)) return f;
    }
    return nullptr;
}

struct FnVerifyRecord {
    std::string name;
    bool ok = false;
    bool checkJsAst = false;
    brass::verify::EquivStatus jsIlStatus = brass::verify::EquivStatus::Unknown;
    brass::verify::ProofCertificateKind jsIlCert = brass::verify::ProofCertificateKind::None;
    bool jsIlRechecked = false;
    uint64_t jsIlSteps = 0;
    brass::verify::EquivStatus ilPassStatus = brass::verify::EquivStatus::Unknown;
    brass::verify::ProofCertificateKind ilPassCert = brass::verify::ProofCertificateKind::None;
    bool ilPassRechecked = false;
    uint64_t ilPassSteps = 0;
    brass::verify::EquivStatus ilMirStatus = brass::verify::EquivStatus::Unknown;
    brass::verify::ProofCertificateKind ilMirCert = brass::verify::ProofCertificateKind::None;
    bool ilMirRechecked = false;
    uint64_t ilMirSteps = 0;
    std::string diagnostic;
};

struct StagedCertPair {
    std::string fnName;
    bool hasJsIl = false;
    brass::verify::CertifiedMirEquivResult jsIlCert;
    brass::verify::CertifiedMirEquivResult passCert;
    brass::verify::CertifiedMirEquivResult mirCert;
};

void printUsage(FILE* out) {
    std::fputs(
        "Usage: bronze verify-lowering <file.js> [options]\n"
        "Options:\n"
        "  --fn <name>                    Verify only the named function\n"
        "  --verify-js-ast                Also certify JS AST -> pre-opt Bronze IL lowering\n"
        "  --mir-opts                     Run Brass MIR optimization passes before IL==MIR TV\n"
        "  --raw                          Disable BVContext algebraic rewrites (raw_no_rewrite)\n"
        "  --domain <min>:<max>           Constrain 32-bit integer inputs to [min, max]\n"
        "  --emit-proof-bundle=<dir>      Export certified LRAT proof bundle (manifest.json)\n"
        "  --json                         Emit machine-readable JSON report to stdout\n"
        "  -h, --help                     Show this help\n",
        out);
}

void cleanupExportedEntries(const std::string& bundleDir,
                            const std::vector<brass::verify::ProofBundleEntry>& entries) {
    const std::filesystem::path dir(bundleDir);
    std::error_code ec;
    for (const auto& e : entries) {
        if (!e.cnf_file.empty()) std::filesystem::remove(dir / e.cnf_file, ec);
        if (!e.lrat_file.empty()) std::filesystem::remove(dir / e.lrat_file, ec);
    }
    std::filesystem::remove(dir / "manifest.json", ec);
}

}  // namespace

int dispatchVerifyLoweringArgs(int argc, char** argv) {
    std::string filePath;
    std::string fnFilter;
    std::string bundleDir;
    bool hasFnFilter = false;
    bool hasDomain = false;
    bool mirOpts = false;
    bool verifyJsAst = false;
    bool rawNoRewrite = false;
    bool jsonOut = false;
    int32_t domainMin = INT32_MIN;
    int32_t domainMax = INT32_MAX;

    // Pre-scan --json so even early CLI/load errors emit valid JSON when requested.
    for (int i = 2; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--json") jsonOut = true;
    }

    auto failEarly = [&](const std::string& msg) -> int {
        if (jsonOut) {
            std::ostringstream js;
            js << "{\"ok\":false,\"file\":\"" << jsonEsc(filePath)
               << "\",\"error\":\"" << jsonEsc(msg) << "\",\"functions\":[]}\n";
            std::fputs(js.str().c_str(), stdout);
        } else {
            std::fprintf(stderr, "error: %s\n", msg.c_str());
        }
        return 1;
    };

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            printUsage(stdout);
            return 0;
        } else if (arg == "--mir-opts") {
            mirOpts = true;
        } else if (arg == "--verify-js-ast") {
            verifyJsAst = true;
        } else if (arg == "--raw") {
            rawNoRewrite = true;
        } else if (arg == "--json") {
            jsonOut = true;
        } else if (arg == "--fn") {
            if (hasFnFilter) return failEarly("--fn specified more than once");
            if (i + 1 >= argc || argv[i + 1][0] == '\0' || argv[i + 1][0] == '-') {
                return failEarly("--fn requires a non-empty function name");
            }
            fnFilter = argv[++i];
            hasFnFilter = true;
        } else if (arg.rfind("--fn=", 0) == 0) {
            if (hasFnFilter) return failEarly("--fn specified more than once");
            fnFilter = arg.substr(5);
            if (fnFilter.empty()) return failEarly("--fn requires a non-empty function name");
            hasFnFilter = true;
        } else if (arg == "--domain") {
            if (hasDomain) return failEarly("--domain specified more than once");
            if (i + 1 >= argc) return failEarly("--domain requires <min>:<max>");
            if (!parseDomainSpec(argv[++i], domainMin, domainMax)) {
                return failEarly("invalid --domain spec (expected <min>:<max> int32 with min <= max)");
            }
            hasDomain = true;
        } else if (arg.rfind("--domain=", 0) == 0) {
            if (hasDomain) return failEarly("--domain specified more than once");
            if (!parseDomainSpec(arg.substr(9), domainMin, domainMax)) {
                return failEarly("invalid --domain spec (expected <min>:<max> int32 with min <= max)");
            }
            hasDomain = true;
        } else if (arg == "--emit-proof-bundle" || arg.rfind("--emit-proof-bundle=", 0) == 0) {
            std::string val;
            if (arg.rfind("--emit-proof-bundle=", 0) == 0) {
                val = arg.substr(20);
            } else if (i + 1 < argc && argv[i + 1][0] != '\0' && argv[i + 1][0] != '-') {
                val = argv[++i];
            } else {
                return failEarly("--emit-proof-bundle requires a non-empty directory");
            }
            if (val.empty()) return failEarly("--emit-proof-bundle requires a non-empty directory");
            if (!bundleDir.empty()) return failEarly("--emit-proof-bundle specified more than once");
            bundleDir = std::move(val);
        } else if (!arg.empty() && arg[0] == '-') {
            return failEarly("unknown option '" + arg + "' for verify-lowering");
        } else if (filePath.empty()) {
            filePath = arg;
        } else {
            return failEarly("unexpected extra argument '" + arg + "' for verify-lowering");
        }
    }

    if (filePath.empty()) {
        if (!jsonOut) printUsage(stderr);
        else return failEarly("missing input JS file");
        return 1;
    }

    if (!bundleDir.empty()) {
        const std::filesystem::path manifestPath = std::filesystem::path(bundleDir) / "manifest.json";
        std::error_code rmEc;
        std::filesystem::remove(manifestPath, rmEc);
        std::error_code exEc;
        if (rmEc || std::filesystem::exists(manifestPath, exEc)) {
            return failEarly("failed to clear pre-existing manifest.json in '" + bundleDir + "'");
        }
    }

    try {
        std::ifstream ifs(filePath, std::ios::binary);
        if (!ifs.is_open()) return failEarly("cannot open '" + filePath + "'");
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string src = ss.str();

        il::Module preMod;
        std::string lowerErr;
        if (!check::lowerSingleSourceForEquiv(src, filePath, preMod, &lowerErr)) {
            return failEarly("IL lowering failed: " + lowerErr);
        }
        {
            DiagnosticSink diags;
            if (!il::verify(preMod, diags)) {
                return failEarly("pre-opt Bronze IL failed verification");
            }
        }

        il::Module postMod = preMod;
        {
            DiagnosticSink diags;
            opt::OptimizeOptions optOpts;
            optOpts.verify = true;
            optOpts.diags = &diags;
            optOpts.hoistLoops = true;
            optOpts.maxRounds = 3;
            if (!opt::optimizeModule(postMod, nullptr, optOpts).ok) {
                return failEarly("Bronze IL optimization pipeline failed");
            }
        }

        std::vector<std::string> uniqueNames;
        uniqueNames.reserve(postMod.functions.size());
        for (size_t i = 0; i < postMod.functions.size(); ++i) {
            const auto& f = postMod.functions[i];
            uniqueNames.push_back(f.name.empty() ? ("fn_" + std::to_string(i)) : f.name);
        }
        il2mir::BronzeModuleAST ast = codegen::lowerToBrassAst(postMod, uniqueNames);
        il2mir::TranslatorOptions topts;
        topts.enable_optimizations = mirOpts;
        topts.verify_lowered_module = true;
        topts.pin_tls_register = true;
        topts.per_thread_module_data = false;
        topts.key_constants = postMod.keyConstants;
        topts.ic_site_count = postMod.icSiteCount;
        brass::DiagnosticReporter brassDiag;
        il2mir::TranslationResult tr = il2mir::translate_bronze_ast(ast, topts, &brassDiag);
        if (!tr.success || !tr.module) {
            return failEarly("il2mir translation failed: " + tr.error_message);
        }

        check::CertifiedIlTvOptions tvOpts;
        tvOpts.floatMode = true;
        tvOpts.rawNoRewrite = rawNoRewrite;
        tvOpts.preferLratOnly = true;
        tvOpts.retainSatProof = true;
        tvOpts.domainMin = domainMin;
        tvOpts.domainMax = domainMax;

        std::vector<FnVerifyRecord> records;
        std::vector<StagedCertPair> staged;
        std::unordered_set<std::string> verifiedPostNames;
        bool allOk = true;

        for (const auto& preFn : preMod.functions) {
            if (preFn.isExternal || preFn.isEntryPoint) continue;
            const std::string displayName = preFn.displayName.empty() ? preFn.name : preFn.displayName;
            if (!fnFilter.empty() && preFn.name != fnFilter && preFn.displayName != fnFilter) continue;

            FnVerifyRecord rec;
            rec.name = displayName;
            const il::Function* postFn = findIlFnByName(postMod, preFn.name);
            if (!postFn) postFn = findIlFnByName(postMod, displayName);
            if (!postFn) {
                rec.diagnostic = "function removed by Bronze IL optimizer";
                allOk = false;
                records.push_back(std::move(rec));
                continue;
            }
            verifiedPostNames.insert(postFn->name);
            const brass::Function* mirFn = findMirFnForIl(*tr.module, *postFn);
            if (!mirFn) {
                rec.diagnostic = "function missing in lowered Brass MIR module";
                allOk = false;
                records.push_back(std::move(rec));
                continue;
            }

            brass::verify::CertifiedMirEquivResult jsIlCert;
            std::string jsIlRecheckErr;
            rec.checkJsAst = verifyJsAst;
            if (verifyJsAst) {
                jsIlCert = check::proveJsSourceToIlEquivCertified(src, preMod, preFn, tvOpts);
                rec.jsIlStatus = jsIlCert.equiv.status;
                rec.jsIlCert = jsIlCert.cert_kind;
                rec.jsIlSteps = jsIlCert.proof_steps_checked;
                if (jsIlCert.is_equivalent()) {
                    rec.jsIlRechecked = check::verifyJsSourceToIlCertificate(
                        src, preMod, preFn, jsIlCert, tvOpts, &jsIlRecheckErr);
                }
            }

            auto passCert = check::proveIlPassEquivCertified(preMod, preFn, postMod, *postFn, tvOpts);
            rec.ilPassStatus = passCert.equiv.status;
            rec.ilPassCert = passCert.cert_kind;
            rec.ilPassSteps = passCert.proof_steps_checked;
            std::string passRecheckErr;
            if (passCert.is_equivalent()) {
                rec.ilPassRechecked = check::verifyIlPassCertificate(
                    preMod, preFn, postMod, *postFn, passCert, tvOpts, &passRecheckErr);
            }

            auto mirCert = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, tvOpts);
            rec.ilMirStatus = mirCert.equiv.status;
            rec.ilMirCert = mirCert.cert_kind;
            rec.ilMirSteps = mirCert.proof_steps_checked;
            std::string mirRecheckErr;
            if (mirCert.is_equivalent()) {
                rec.ilMirRechecked = check::verifyIlToBrassMirCertificate(
                    postMod, *postFn, *mirFn, mirCert, tvOpts, &mirRecheckErr);
            }

            const bool jsOk = !verifyJsAst || (jsIlCert.is_equivalent() && jsIlCert.independently_verified && rec.jsIlRechecked);
            rec.ok = jsOk &&
                     passCert.is_equivalent() && passCert.independently_verified && rec.ilPassRechecked &&
                     mirCert.is_equivalent() && mirCert.independently_verified && rec.ilMirRechecked;
            if (!rec.ok) {
                allOk = false;
                if (!jsOk) {
                    if (!jsIlCert.equiv.is_equivalent()) rec.diagnostic = "js_to_il: " + jsIlCert.equiv.diagnostic;
                    else if (!jsIlCert.independently_verified) rec.diagnostic = "js_to_il: certificate unverified";
                    else rec.diagnostic = "js_to_il zero-SAT recheck: " + jsIlRecheckErr;
                } else if (!passCert.equiv.is_equivalent()) {
                    rec.diagnostic = "il_pass: " + passCert.equiv.diagnostic;
                } else if (!passCert.independently_verified) {
                    rec.diagnostic = "il_pass: certificate not marked independently_verified";
                } else if (!rec.ilPassRechecked) {
                    rec.diagnostic = "il_pass zero-SAT recheck: " + passRecheckErr;
                } else if (!mirCert.equiv.is_equivalent()) {
                    rec.diagnostic = "il_to_brass_mir: " + mirCert.equiv.diagnostic;
                } else if (!mirCert.independently_verified) {
                    rec.diagnostic = "il_to_brass_mir: certificate not marked independently_verified";
                } else {
                    rec.diagnostic = "il_to_brass_mir zero-SAT recheck: " + mirRecheckErr;
                }
            } else if (!bundleDir.empty()) {
                staged.push_back(StagedCertPair{displayName, verifyJsAst, std::move(jsIlCert),
                                                std::move(passCert), std::move(mirCert)});
            }
            records.push_back(std::move(rec));
        }

        // Reject newly-synthesized user functions in postMod when verifying the whole module.
        if (fnFilter.empty()) {
            for (const auto& postFn : postMod.functions) {
                if (postFn.isExternal || postFn.isEntryPoint) continue;
                if (verifiedPostNames.count(postFn.name) == 0) {
                    FnVerifyRecord rec;
                    rec.name = postFn.displayName.empty() ? postFn.name : postFn.displayName;
                    rec.ok = false;
                    rec.diagnostic = "newly-added defined function in post-opt IL has no pre-opt counterpart";
                    allOk = false;
                    records.push_back(std::move(rec));
                }
            }
        }

        if (records.empty()) {
            return failEarly(fnFilter.empty() ? "no user functions found in '" + filePath + "'"
                                              : "no function matching --fn '" + fnFilter + "'");
        }

        std::string bundleErr;
        size_t bundleEntriesCount = 0;
        if (allOk && !bundleDir.empty()) {
            std::vector<brass::verify::ProofBundleEntry> entries;
            bool exportOk = true;
            for (const auto& item : staged) {
                if (item.hasJsIl && !brass::verify::export_certified_equiv_bundle(
                        bundleDir, "js_ast_to_bronze_il", item.fnName, item.jsIlCert, entries, &bundleErr)) {
                    exportOk = false;
                    break;
                }
                if (!brass::verify::export_certified_equiv_bundle(
                        bundleDir, "bronze_il_pass", item.fnName, item.passCert, entries, &bundleErr) ||
                    !brass::verify::export_certified_equiv_bundle(
                        bundleDir, "bronze_il_to_brass_mir", item.fnName, item.mirCert, entries, &bundleErr)) {
                    exportOk = false;
                    break;
                }
            }
            if (exportOk && !entries.empty()) {
                exportOk = brass::verify::write_proof_bundle_manifest(bundleDir, entries, &bundleErr);
            } else if (exportOk) {
                exportOk = false;
                bundleErr = "proof bundle produced zero entries";
            }
            if (!exportOk) {
                cleanupExportedEntries(bundleDir, entries);
                allOk = false;
            } else {
                bundleEntriesCount = entries.size();
            }
        }

        if (jsonOut) {
            std::ostringstream js;
            js << "{\"ok\":" << (allOk ? "true" : "false")
               << ",\"file\":\"" << jsonEsc(filePath) << "\""
               << ",\"verifyJsAst\":" << (verifyJsAst ? "true" : "false")
               << ",\"mirOpts\":" << (mirOpts ? "true" : "false")
               << ",\"rawNoRewrite\":" << (rawNoRewrite ? "true" : "false");
            if (!bundleDir.empty()) {
                js << ",\"bundleDir\":\"" << jsonEsc(bundleDir) << "\""
                   << ",\"bundleEntries\":" << bundleEntriesCount;
                if (!bundleErr.empty()) js << ",\"bundleError\":\"" << jsonEsc(bundleErr) << "\"";
            }
            js << ",\"functions\":[";
            for (size_t i = 0; i < records.size(); ++i) {
                const auto& r = records[i];
                if (i) js << ",";
                js << "{\"name\":\"" << jsonEsc(r.name) << "\""
                   << ",\"ok\":" << (r.ok ? "true" : "false");
                if (r.checkJsAst) {
                    js << ",\"jsIlStatus\":\"" << equivStatusName(r.jsIlStatus) << "\""
                       << ",\"jsIlCert\":\"" << certKindName(r.jsIlCert) << "\""
                       << ",\"jsIlRechecked\":" << (r.jsIlRechecked ? "true" : "false")
                       << ",\"jsIlSteps\":" << r.jsIlSteps;
                }
                js << ",\"ilPassStatus\":\"" << equivStatusName(r.ilPassStatus) << "\""
                   << ",\"ilPassCert\":\"" << certKindName(r.ilPassCert) << "\""
                   << ",\"ilPassRechecked\":" << (r.ilPassRechecked ? "true" : "false")
                   << ",\"ilPassSteps\":" << r.ilPassSteps
                   << ",\"ilMirStatus\":\"" << equivStatusName(r.ilMirStatus) << "\""
                   << ",\"ilMirCert\":\"" << certKindName(r.ilMirCert) << "\""
                   << ",\"ilMirRechecked\":" << (r.ilMirRechecked ? "true" : "false")
                   << ",\"ilMirSteps\":" << r.ilMirSteps;
                if (!r.diagnostic.empty()) js << ",\"diagnostic\":\"" << jsonEsc(r.diagnostic) << "\"";
                js << "}";
            }
            js << "]}\n";
            std::fputs(js.str().c_str(), stdout);
        } else {
            for (const auto& r : records) {
                std::printf("[%s] @%s", r.ok ? "PASS" : "FAIL", r.name.c_str());
                if (r.checkJsAst) {
                    std::printf("  js_to_il=%s(%s, steps=%llu)",
                                equivStatusName(r.jsIlStatus), certKindName(r.jsIlCert),
                                static_cast<unsigned long long>(r.jsIlSteps));
                }
                std::printf("  il_pass=%s(%s, steps=%llu)  il_to_mir=%s(%s, steps=%llu)%s%s\n",
                            equivStatusName(r.ilPassStatus), certKindName(r.ilPassCert),
                            static_cast<unsigned long long>(r.ilPassSteps),
                            equivStatusName(r.ilMirStatus), certKindName(r.ilMirCert),
                            static_cast<unsigned long long>(r.ilMirSteps),
                            r.diagnostic.empty() ? "" : " -- ",
                            r.diagnostic.c_str());
            }
            if (!bundleErr.empty()) {
                std::fprintf(stderr, "error: proof bundle export failed: %s\n", bundleErr.c_str());
            } else if (allOk && !bundleDir.empty()) {
                std::printf("[bundle] exported %zu VC(s) -> %s/manifest.json\n",
                            bundleEntriesCount, bundleDir.c_str());
            }
        }
        return allOk ? 0 : 1;
    } catch (const std::exception& ex) {
        return failEarly(std::string("internal exception during verify-lowering: ") + ex.what());
    }
}

}  // namespace bronze::cli

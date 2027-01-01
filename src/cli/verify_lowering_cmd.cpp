#include "cli/verify_lowering_cmd.h"

#include "check/prove_equiv.h"
#include "check/prove_il_mir_equiv.h"
#include "check/prove_il_mir_rich.h"
#include "check/prove_js_il_equiv.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "codegen-brass/module_tables.h"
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
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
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
    bool usedRich = false;
    size_t dynamicParamCount = 0;
    size_t envSlotCount = 0;
    bool allowExceptions = false;
    bool fatalFailure = false;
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

struct RichScanState {
    bool hasExc = false;
    bool hasTypeIntrospection = false;
    bool hasConstNullUndef = false;
    bool hasDynCmp = false;
    bool hasDynamicOpType = false;
    bool hasPureOnlyOp = false;
    bool needsEnv = false;
    std::set<std::pair<uint32_t, uint32_t>> envSlotKeys;
    std::set<std::pair<uint32_t, uint32_t>> tdzReadSlots;
    std::set<std::pair<uint32_t, uint32_t>> tdzInitSlots;
};

void scanRichIlFn(const il::Module& mod, const il::Function& fn,
                  uint64_t envBaseDepth, uint32_t depth,
                  std::map<std::pair<uint32_t, uint64_t>, uint32_t>& minDepthSeen,
                  RichScanState& st) {
    if (fn.needsEnv) st.needsEnv = true;
    for (const auto& blk : fn.blocks) {
        if (blk.handler != il::kNoBlock) st.hasExc = true;
        for (const auto& ins : blk.instructions) {
            switch (ins.op) {
                case il::Op::Throw:
                case il::Op::ExcTake:
                    st.hasExc = true;
                    break;
                case il::Op::TypeOfIs:
                case il::Op::IsNullish:
                case il::Op::IsNumber:
                    st.hasTypeIntrospection = true;
                    break;
                case il::Op::ConstUndefined:
                case il::Op::ConstNull:
                    st.hasConstNullUndef = true;
                    break;
                case il::Op::StrictEq:
                case il::Op::LooseEq:
                case il::Op::NumTruthy:
                    st.hasDynCmp = true;
                    break;
                case il::Op::Mod:
                case il::Op::Pow:
                case il::Op::MathFn:
                case il::Op::GlobalGet:
                case il::Op::MethodCall:
                case il::Op::DynamicCall:
                case il::Op::FunctionRef:
                    st.hasPureOnlyOp = true;
                    break;
                case il::Op::EnvGet:
                case il::Op::EnvGetTdz:
                case il::Op::EnvSet:
                case il::Op::EnvInitTdz: {
                    st.needsEnv = true;
                    if (ins.type == il::Type::Dynamic || ins.type == il::Type::Bool) {
                        st.hasDynamicOpType = true;
                    }
                    const uint64_t d64 = envBaseDepth + static_cast<uint64_t>(ins.envDepth);
                    const uint32_t idx = ins.envIndex;
                    if (d64 <= 8u && idx <= 63u) {
                        const std::pair<uint32_t, uint32_t> key{static_cast<uint32_t>(d64), idx};
                        st.envSlotKeys.insert(key);
                        if (ins.op == il::Op::EnvGetTdz) st.tdzReadSlots.insert(key);
                        if (ins.op == il::Op::EnvInitTdz) st.tdzInitSlots.insert(key);
                    }
                    break;
                }
                case il::Op::Call: {
                    if (depth < 4u && ins.calleeIndex < mod.functions.size()) {
                        const il::Function& callee = mod.functions[ins.calleeIndex];
                        uint64_t calleeBase = envBaseDepth;
                        if (callee.needsEnv && ins.callEnvHops != il::Instruction::kNoEnvHops) {
                            calleeBase += static_cast<uint64_t>(ins.callEnvHops);
                        }
                        const auto key = std::make_pair(ins.calleeIndex, calleeBase);
                        const uint32_t nextDepth = depth + 1u;
                        auto it = minDepthSeen.find(key);
                        if (it == minDepthSeen.end() || nextDepth < it->second) {
                            minDepthSeen[key] = nextDepth;
                            scanRichIlFn(mod, callee, calleeBase, nextDepth, minDepthSeen, st);
                        }
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
}

struct RichInference {
    check::CertifiedIlTvOptions opts;
    std::vector<std::pair<uint32_t, uint32_t>> tdzCheckSlots;
};

RichInference inferRichTvOptions(
    const il::Module& preMod, const il::Function& preFn,
    const il::Module& postMod, const il::Function& postFn,
    const check::CertifiedIlTvOptions& baseOpts) {
    RichScanState st;
    auto scanRoot = [&](const il::Module& mod, const il::Function& fn) {
        std::map<std::pair<uint32_t, uint64_t>, uint32_t> minDepthSeen;
        for (uint32_t fi = 0; fi < mod.functions.size(); ++fi) {
            if (&mod.functions[fi] == &fn) {
                minDepthSeen[{fi, 0u}] = 0u;
                break;
            }
        }
        scanRichIlFn(mod, fn, 0u, 0u, minDepthSeen, st);
    };
    scanRoot(preMod, preFn);
    scanRoot(postMod, postFn);

    RichInference inf;
    inf.opts = baseOpts;
    const bool enableRichDyn = st.hasTypeIntrospection || (st.hasConstNullUndef && !st.hasPureOnlyOp);
    const bool enterRich = st.hasExc || st.needsEnv || enableRichDyn;
    if (!enterRich) return inf;

    if (st.hasExc) inf.opts.allowExceptions = true;
    const bool slotIsDynamic = st.hasTypeIntrospection || st.hasConstNullUndef ||
                               st.hasDynCmp || st.hasDynamicOpType;
    if (st.needsEnv) {
        for (const auto& [d, idx] : st.envSlotKeys) {
            check::CertifiedEnvSlot slot;
            slot.depth = d;
            slot.index = idx;
            slot.initialized = true;
            slot.isDynamic = slotIsDynamic;
            inf.opts.envSlots.push_back(slot);
            if (st.tdzReadSlots.count({d, idx}) != 0 && st.tdzInitSlots.count({d, idx}) == 0) {
                inf.tdzCheckSlots.push_back({d, idx});
            }
        }
        if (inf.opts.envSlots.empty()) {
            check::CertifiedEnvSlot slot;
            slot.depth = 0;
            slot.index = 0;
            slot.initialized = true;
            slot.isDynamic = slotIsDynamic;
            inf.opts.envSlots.push_back(slot);
        }
    }
    if (slotIsDynamic) {
        const size_t preFirst = preFn.firstSourceParam();
        const size_t postFirst = postFn.firstSourceParam();
        const size_t preCaller = preFn.callerParamCount();
        const size_t postCaller = postFn.callerParamCount();
        const size_t nSrc = std::min(preCaller, postCaller);
        for (size_t i = 0; i < nSrc; ++i) {
            const il::Type pt = preFn.params[preFirst + i].type;
            const il::Type qt = postFn.params[postFirst + i].type;
            const bool isDynOrBool = (pt == il::Type::Dynamic || pt == il::Type::Bool ||
                                      qt == il::Type::Dynamic || qt == il::Type::Bool);
            if (isDynOrBool) {
                check::CertifiedDynamicParam dp;
                dp.paramIndex = static_cast<uint32_t>(i);
                dp.allowNumber = true;
                dp.allowBool = true;
                dp.allowUndefined = true;
                dp.allowNull = true;
                inf.opts.dynamicParams.push_back(dp);
            }
        }
    }
    return inf;
}

brass::verify::EquivStatus worstRecordStatus(const FnVerifyRecord& r) noexcept {
    auto rank = [](brass::verify::EquivStatus s) noexcept -> int {
        switch (s) {
            case brass::verify::EquivStatus::Counterexample:   return 3;
            case brass::verify::EquivStatus::Unknown:          return 2;
            case brass::verify::EquivStatus::Unsupported:      return 1;
            case brass::verify::EquivStatus::ProvenEquivalent: return 0;
        }
        return 2;
    };
    brass::verify::EquivStatus w = r.ilPassStatus;
    if (rank(r.ilMirStatus) > rank(w)) w = r.ilMirStatus;
    if (r.checkJsAst && rank(r.jsIlStatus) > rank(w)) w = r.jsIlStatus;
    return w;
}

struct VerifySummaryCounts {
    size_t total = 0;
    size_t proven = 0;
    size_t unsupported = 0;
    size_t unknown = 0;
    size_t counterexample = 0;
    size_t certFailure = 0;
    size_t fatal = 0;
};

VerifySummaryCounts computeSummary(const std::vector<FnVerifyRecord>& records) noexcept {
    VerifySummaryCounts c;
    c.total = records.size();
    for (const auto& r : records) {
        if (r.fatalFailure) ++c.fatal;
        if (r.ok) {
            ++c.proven;
            continue;
        }
        const auto w = worstRecordStatus(r);
        if (w == brass::verify::EquivStatus::Counterexample) ++c.counterexample;
        else if (w == brass::verify::EquivStatus::Unsupported) ++c.unsupported;
        else if (w == brass::verify::EquivStatus::Unknown) ++c.unknown;
        else ++c.certFailure;
    }
    return c;
}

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
        "  --rich                         Auto-infer dynamic/env/exception rich contracts per function\n"
        "  --best-effort                  Do not fail exit code on Unsupported/Unknown functions;\n"
        "                                 still fails on Counterexample or certificate recheck failures\n"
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
    bool richMode = false;
    bool bestEffort = false;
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
        } else if (arg == "--rich") {
            richMode = true;
        } else if (arg == "--best-effort") {
            bestEffort = true;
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

        const std::vector<std::string> uniqueNames = computeUniqueFunctionNames(postMod);
        il2mir::BronzeModuleAST ast = codegen::lowerToBrassAst(postMod, uniqueNames);
        il2mir::TranslatorOptions topts;
        topts.enable_optimizations = mirOpts;
        topts.verify_lowered_module = true;
        topts.pin_tls_register = true;
        topts.per_thread_module_data = false;
        codegen::setModuleTables(topts, postMod);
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
        auto isUserFn = [](const il::Function& f) noexcept {
            return !f.isExternal && !f.isEntryPoint;
        };
        const size_t nPre = preMod.functions.size();
        const size_t nPost = postMod.functions.size();
        std::vector<size_t> preToPost(nPre, nPost);
        std::vector<bool> matchedPost(nPost, false);
        bool allOk = true;

        // Pass 1: lock exact-index matches with identical (name, displayName).
        for (size_t i = 0; i < nPre && i < nPost; ++i) {
            const auto& preFn = preMod.functions[i];
            const auto& cand = postMod.functions[i];
            if (!isUserFn(preFn) || !isUserFn(cand)) continue;
            if (cand.name == preFn.name && cand.displayName == preFn.displayName) {
                preToPost[i] = i;
                matchedPost[i] = true;
            }
        }
        // Pass 2: exact (name, displayName) match when at least one is non-empty.
        for (size_t i = 0; i < nPre; ++i) {
            if (preToPost[i] < nPost) continue;
            const auto& preFn = preMod.functions[i];
            if (!isUserFn(preFn) || (preFn.name.empty() && preFn.displayName.empty())) continue;
            for (size_t j = 0; j < nPost; ++j) {
                if (matchedPost[j] || !isUserFn(postMod.functions[j])) continue;
                const auto& cand = postMod.functions[j];
                if (cand.name == preFn.name && cand.displayName == preFn.displayName) {
                    preToPost[i] = j;
                    matchedPost[j] = true;
                    break;
                }
            }
        }
        // Pass 3: non-empty name match.
        for (size_t i = 0; i < nPre; ++i) {
            if (preToPost[i] < nPost) continue;
            const auto& preFn = preMod.functions[i];
            if (!isUserFn(preFn) || preFn.name.empty()) continue;
            for (size_t j = 0; j < nPost; ++j) {
                if (matchedPost[j] || !isUserFn(postMod.functions[j])) continue;
                if (postMod.functions[j].name == preFn.name) {
                    preToPost[i] = j;
                    matchedPost[j] = true;
                    break;
                }
            }
        }
        // Pass 4: non-empty displayName match.
        for (size_t i = 0; i < nPre; ++i) {
            if (preToPost[i] < nPost) continue;
            const auto& preFn = preMod.functions[i];
            if (!isUserFn(preFn) || preFn.displayName.empty()) continue;
            for (size_t j = 0; j < nPost; ++j) {
                if (matchedPost[j] || !isUserFn(postMod.functions[j])) continue;
                const auto& cand = postMod.functions[j];
                if (!cand.displayName.empty() && cand.displayName == preFn.displayName) {
                    preToPost[i] = j;
                    matchedPost[j] = true;
                    break;
                }
            }
        }

        for (size_t preIdx = 0; preIdx < nPre; ++preIdx) {
            const auto& preFn = preMod.functions[preIdx];
            if (!isUserFn(preFn)) continue;
            const std::string displayName = preFn.displayName.empty() ? preFn.name : preFn.displayName;
            if (!fnFilter.empty() && preFn.name != fnFilter && preFn.displayName != fnFilter) continue;

            FnVerifyRecord rec;
            rec.name = displayName;
            const size_t postIdx = preToPost[preIdx];
            if (postIdx >= nPost) {
                rec.diagnostic = "function removed by Bronze IL optimizer";
                rec.fatalFailure = true;
                allOk = false;
                records.push_back(std::move(rec));
                continue;
            }
            const il::Function* postFn = &postMod.functions[postIdx];
            const std::string& mirName = uniqueNames[postIdx];
            const brass::Function* mirFn = mirName.empty() ? findMirFnForIl(*tr.module, *postFn)
                                                           : tr.module->get_function(mirName);
            if (!mirFn) {
                rec.diagnostic = "function missing in lowered Brass MIR module";
                rec.fatalFailure = true;
                allOk = false;
                records.push_back(std::move(rec));
                continue;
            }

            const RichInference richInf =
                richMode ? inferRichTvOptions(preMod, preFn, postMod, *postFn, tvOpts) : RichInference{tvOpts, {}};
            const check::CertifiedIlTvOptions& fnTvOpts = richInf.opts;
            rec.usedRich = check::usesRichIlMirTv(fnTvOpts);
            rec.dynamicParamCount = fnTvOpts.dynamicParams.size();
            rec.envSlotCount = fnTvOpts.envSlots.size();
            rec.allowExceptions = fnTvOpts.allowExceptions;

            brass::verify::CertifiedMirEquivResult jsIlCert;
            std::string jsIlRecheckErr;
            rec.checkJsAst = verifyJsAst;
            if (verifyJsAst) {
                if (rec.usedRich) {
                    jsIlCert.equiv.status = brass::verify::EquivStatus::Unsupported;
                    jsIlCert.equiv.diagnostic =
                        "rich dynamic/env/exception contracts are not yet supported by JS-to-IL TV";
                    rec.jsIlStatus = jsIlCert.equiv.status;
                    rec.jsIlCert = brass::verify::ProofCertificateKind::None;
                    rec.jsIlRechecked = false;
                } else {
                    jsIlCert = check::proveJsSourceToIlEquivCertified(src, preMod, preFn, fnTvOpts);
                    rec.jsIlStatus = jsIlCert.equiv.status;
                    rec.jsIlCert = jsIlCert.cert_kind;
                    rec.jsIlSteps = jsIlCert.proof_steps_checked;
                    if (jsIlCert.is_equivalent()) {
                        rec.jsIlRechecked = check::verifyJsSourceToIlCertificate(
                            src, preMod, preFn, jsIlCert, fnTvOpts, &jsIlRecheckErr);
                    }
                }
            }

            auto passCert = check::proveIlPassEquivCertified(preMod, preFn, postMod, *postFn, fnTvOpts);
            rec.ilPassStatus = passCert.equiv.status;
            rec.ilPassCert = passCert.cert_kind;
            rec.ilPassSteps = passCert.proof_steps_checked;
            std::string passRecheckErr;
            if (passCert.is_equivalent()) {
                rec.ilPassRechecked = check::verifyIlPassCertificate(
                    preMod, preFn, postMod, *postFn, passCert, fnTvOpts, &passRecheckErr);
            }

            auto mirCert = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, fnTvOpts);
            rec.ilMirStatus = mirCert.equiv.status;
            rec.ilMirCert = mirCert.cert_kind;
            rec.ilMirSteps = mirCert.proof_steps_checked;
            std::string mirRecheckErr;
            if (mirCert.is_equivalent()) {
                rec.ilMirRechecked = check::verifyIlToBrassMirCertificate(
                    postMod, *postFn, *mirFn, mirCert, fnTvOpts, &mirRecheckErr);
            }

            auto isFatalStage = [](const brass::verify::CertifiedMirEquivResult& c, bool rechecked) noexcept {
                if (c.equiv.status == brass::verify::EquivStatus::Counterexample) return true;
                if (c.equiv.is_equivalent() && (!c.independently_verified || !rechecked)) return true;
                return false;
            };

            const bool jsOk = !verifyJsAst || (jsIlCert.is_equivalent() && jsIlCert.independently_verified && rec.jsIlRechecked);
            bool baseOk = jsOk &&
                          passCert.is_equivalent() && passCert.independently_verified && rec.ilPassRechecked &&
                          mirCert.is_equivalent() && mirCert.independently_verified && rec.ilMirRechecked;
            rec.fatalFailure = (verifyJsAst && isFatalStage(jsIlCert, rec.jsIlRechecked)) ||
                               isFatalStage(passCert, rec.ilPassRechecked) ||
                               isFatalStage(mirCert, rec.ilMirRechecked);

            // If any EnvGetTdz slot lacks an EnvInitTdz in this function, also verify the
            // uninitialized TDZ-throw path so initialized=true cannot mask TDZ miscompilations.
            bool tdzPassOk = true;
            std::string tdzDiag;
            if (baseOk && !richInf.tdzCheckSlots.empty()) {
                check::CertifiedIlTvOptions tdzOpts = fnTvOpts;
                std::set<std::pair<uint32_t, uint32_t>> tdzSet(
                    richInf.tdzCheckSlots.begin(), richInf.tdzCheckSlots.end());
                for (auto& sl : tdzOpts.envSlots) {
                    if (tdzSet.count({sl.depth, sl.index}) != 0) sl.initialized = false;
                }
                auto tdzPass = check::proveIlPassEquivCertified(preMod, preFn, postMod, *postFn, tdzOpts);
                bool tdzPassRechecked = false;
                std::string tdzErr;
                if (tdzPass.is_equivalent()) {
                    tdzPassRechecked = check::verifyIlPassCertificate(
                        preMod, preFn, postMod, *postFn, tdzPass, tdzOpts, &tdzErr);
                }
                auto tdzMir = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, tdzOpts);
                bool tdzMirRechecked = false;
                std::string tdzMirErr;
                if (tdzMir.is_equivalent()) {
                    tdzMirRechecked = check::verifyIlToBrassMirCertificate(
                        postMod, *postFn, *mirFn, tdzMir, tdzOpts, &tdzMirErr);
                }
                if (isFatalStage(tdzPass, tdzPassRechecked) || isFatalStage(tdzMir, tdzMirRechecked)) {
                    rec.fatalFailure = true;
                }
                if (!(tdzPass.is_equivalent() && tdzPass.independently_verified && tdzPassRechecked)) {
                    tdzPassOk = false;
                    rec.ilPassStatus = tdzPass.equiv.status;
                    rec.ilPassCert = tdzPass.cert_kind;
                    rec.ilPassRechecked = tdzPassRechecked;
                    tdzDiag = "tdz_il_pass: " + (tdzPass.equiv.is_equivalent() ? tdzErr : tdzPass.equiv.diagnostic);
                } else if (!(tdzMir.is_equivalent() && tdzMir.independently_verified && tdzMirRechecked)) {
                    tdzPassOk = false;
                    rec.ilMirStatus = tdzMir.equiv.status;
                    rec.ilMirCert = tdzMir.cert_kind;
                    rec.ilMirRechecked = tdzMirRechecked;
                    tdzDiag = "tdz_il_to_mir: " + (tdzMir.equiv.is_equivalent() ? tdzMirErr : tdzMir.equiv.diagnostic);
                }
            }

            rec.ok = baseOk && tdzPassOk;
            if (!rec.ok) {
                if (!bestEffort || rec.fatalFailure) allOk = false;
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
                } else if (!rec.ilMirRechecked) {
                    rec.diagnostic = "il_to_brass_mir zero-SAT recheck: " + mirRecheckErr;
                } else {
                    rec.diagnostic = std::move(tdzDiag);
                }
            } else if (!bundleDir.empty()) {
                const std::string bundleName =
                    mirName.empty() ? (displayName.empty() ? ("fn_" + std::to_string(postIdx)) : displayName)
                                    : mirName;
                staged.push_back(StagedCertPair{bundleName, verifyJsAst, std::move(jsIlCert),
                                                std::move(passCert), std::move(mirCert)});
            }
            records.push_back(std::move(rec));
        }

        // Reject newly-synthesized user functions in postMod when verifying the whole module.
        if (fnFilter.empty()) {
            for (size_t postIdx = 0; postIdx < postMod.functions.size(); ++postIdx) {
                const auto& postFn = postMod.functions[postIdx];
                if (postFn.isExternal || postFn.isEntryPoint) continue;
                if (!matchedPost[postIdx]) {
                    FnVerifyRecord rec;
                    rec.name = postFn.displayName.empty() ? postFn.name : postFn.displayName;
                    rec.ok = false;
                    rec.fatalFailure = true;
                    rec.diagnostic = "newly-added defined function in post-opt IL has no pre-opt counterpart";
                    allOk = false;
                    records.push_back(std::move(rec));
                }
            }
        }

        if (records.empty() && (!bestEffort || !fnFilter.empty())) {
            return failEarly(fnFilter.empty() ? "no user functions found in '" + filePath + "'"
                                              : "no function matching --fn '" + fnFilter + "'");
        }

        std::string bundleErr;
        size_t bundleEntriesCount = 0;
        if (allOk && !bundleDir.empty()) {
            if (!staged.empty()) {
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
            } else if (!bestEffort) {
                bundleErr = "proof bundle produced zero entries";
                allOk = false;
            }
        }

        const VerifySummaryCounts summary = computeSummary(records);
        if (jsonOut) {
            std::ostringstream js;
            js << "{\"ok\":" << (allOk ? "true" : "false")
               << ",\"file\":\"" << jsonEsc(filePath) << "\""
               << ",\"rich\":" << (richMode ? "true" : "false")
               << ",\"bestEffort\":" << (bestEffort ? "true" : "false")
               << ",\"verifyJsAst\":" << (verifyJsAst ? "true" : "false")
               << ",\"mirOpts\":" << (mirOpts ? "true" : "false")
               << ",\"rawNoRewrite\":" << (rawNoRewrite ? "true" : "false")
               << ",\"summary\":{\"total\":" << summary.total
               << ",\"proven\":" << summary.proven
               << ",\"unsupported\":" << summary.unsupported
               << ",\"unknown\":" << summary.unknown
               << ",\"counterexample\":" << summary.counterexample
               << ",\"certFailure\":" << summary.certFailure
               << ",\"fatal\":" << summary.fatal << "}";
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
                   << ",\"ok\":" << (r.ok ? "true" : "false")
                   << ",\"fatal\":" << (r.fatalFailure ? "true" : "false");
                if (richMode) {
                    js << ",\"mode\":\"" << (r.usedRich ? "rich" : "pure") << "\""
                       << ",\"dynamicParams\":" << r.dynamicParamCount
                       << ",\"envSlots\":" << r.envSlotCount
                       << ",\"allowExceptions\":" << (r.allowExceptions ? "true" : "false");
                }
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
                std::printf("[%s] @%s", r.ok ? "PASS" : (r.fatalFailure || !bestEffort ? "FAIL" : "SKIP"), r.name.c_str());
                if (richMode) std::printf(" [%s]", r.usedRich ? "rich" : "pure");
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
            if (bestEffort || richMode) {
                std::printf("[summary] total=%zu proven=%zu unsupported=%zu unknown=%zu counterexample=%zu certFailure=%zu fatal=%zu\n",
                            summary.total, summary.proven, summary.unsupported, summary.unknown,
                            summary.counterexample, summary.certFailure, summary.fatal);
            }
            if (!bundleErr.empty()) {
                std::fprintf(stderr, "error: proof bundle export failed: %s\n", bundleErr.c_str());
            } else if (allOk && !bundleDir.empty() && bundleEntriesCount > 0) {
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

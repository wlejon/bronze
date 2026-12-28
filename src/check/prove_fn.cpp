#include "check/join_method_calls.h"
#include "check/prove_fn.h"

#include <cctype>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include "check/deterministic_check.h"
#include "check/prove_equiv.h"
#include "check/solve_fn.h"
#include "check/static_checker.h"
#include "il/verifier.h"
#include "lex/lexer.h"
#include "lower/lower.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/sha256.h"
#include "support/source.h"
#include "types/infer.h"

namespace bronze::check {
namespace {

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

bool isClassSource(std::string_view src) {
    size_t i = src.find_first_not_of(" \t\r\n(");
    if (i == std::string_view::npos) return false;
    if (src.substr(i, 7) == "export ") i = src.find_first_not_of(" \t\r\n", i + 7);
    return i != std::string_view::npos && src.substr(i, 5) == "class" &&
           (i + 5 == src.size() || !(std::isalnum(static_cast<unsigned char>(src[i + 5])) || src[i + 5] == '_' ||
                                     src[i + 5] == '$'));
}

// A class's source as a declaration (`class { ... }` gets `name`).
std::string classDeclarationSource(std::string_view src, const std::string& name) {
    std::string s(src);
    while (!s.empty() && (s.back() == ';' || std::isspace(static_cast<unsigned char>(s.back())))) s.pop_back();
    size_t i = s.find_first_not_of(" \t\r\n");
    if (i != std::string::npos && s[i] == '(' && s.back() == ')') {
        s = s.substr(i + 1, s.size() - i - 2);
        i = s.find_first_not_of(" \t\r\n");
    }
    if (i != std::string::npos && s.compare(i, 7, "export ") == 0) {
        s.erase(i, 7);
        i = s.find_first_not_of(" \t\r\n", i);
    }
    if (i == std::string::npos) return s;
    const size_t after = s.find_first_not_of(" \t\r\n", i + 5);
    if (after != std::string::npos && (s[after] == '{' || s.compare(after, 8, "extends ") == 0)) {
        s.insert(i + 5, " " + name);
    }
    return s;
}

// The source a proof of `opts.method` (a method of a class) or of a
// function runs on.
std::string proveSourceOf(std::string_view src, const ProveOptions& opts, const std::string& classFallback,
                          std::string* outFnName, std::string_view defaultName) {
    if (!opts.method.empty() && isClassSource(src)) {
        if (outFnName) *outFnName = opts.method;
        return classDeclarationSource(src, classFallback);
    }
    return normalizeJsFunctionSource(src, outFnName, defaultName);
}

}  // namespace

ProofCertificateReport proveJsFunction(std::string_view fnSource, const ProveOptions& opts) {
    ProofCertificateReport rep;

    std::string fnName;
    std::string defaultName = opts.fnName.empty() ? "__prove_target" : opts.fnName;
    if (!opts.method.empty() && !isClassSource(fnSource)) {
        rep.error = "method '" + opts.method + "': the first argument is not a class";
        return rep;
    }
    if (!opts.method.empty() && !opts.inverseFnSource.empty()) {
        rep.error = "method '" + opts.method + "': roundTripWith takes functions, not a class's method";
        return rep;
    }
    std::string normalized = proveSourceOf(fnSource, opts, "__ProveClass", &fnName, defaultName);
    if (fnName.empty()) fnName = defaultName;

    SourceSet sources;
    const auto& buf = sources.add("prove_target.js", normalized);
    DiagnosticSink diags;
    auto tokens = Lexer(buf, diags).lex();
    if (diags.hasErrors()) {
        rep.error = diags.render(buf);
        return rep;
    }
    auto astMod = Parser(std::move(tokens), diags).parseModule("prove_target.js");
    if (diags.hasErrors() || !astMod) {
        rep.error = diags.render(buf);
        return rep;
    }
    const std::vector<std::string>* hostGlobalsPtr =
        opts.hostGlobals.empty() ? nullptr : &opts.hostGlobals;
    auto inferred = types::inferModule(*astMod, diags, hostGlobalsPtr);
    if (diags.hasErrors() || !inferred) {
        rep.error = diags.render(buf);
        return rep;
    }
    auto ilMod = lower::lowerModule(*astMod, diags, &*inferred, hostGlobalsPtr, &sources);
    if (diags.hasErrors() || !ilMod) {
        rep.error = diags.render(buf);
        return rep;
    }

    joinMethodCalls(*ilMod);
    if (!opts.method.empty()) {
        bool found = false;
        for (const auto& f : ilMod->functions) {
            const std::string& dn = f.displayName;
            if (dn.size() > opts.method.size() && dn.compare(dn.size() - opts.method.size(), opts.method.size(),
                                                             opts.method) == 0 &&
                dn[dn.size() - opts.method.size() - 1] == '.') {
                found = true;
                break;
            }
        }
        if (!found) {
            rep.error = "method '" + opts.method + "': the class has no method of that name";
            return rep;
        }
    }

    // Every answer below would be about the value a free name has, which a
    // function recompiled from its source alone does not have.
    if (std::string freeVar = freeVariableReason(*ilMod); !freeVar.empty()) {
        rep.error = std::move(freeVar);
        return rep;
    }
    for (const auto& [label, src] : {std::pair<const char*, const std::string*>{"equivTo", &opts.equivalentToSource},
                                     std::pair<const char*, const std::string*>{"roundTripWith", &opts.inverseFnSource}}) {
        if (src->empty()) continue;
        il::Module otherMod;
        if (!lowerSingleSourceForEquiv(proveSourceOf(*src, opts, "__ProveOtherClass", nullptr, "__prove_target"),
                                       "prove_other.js", otherMod)) {
            continue;
        }
        if (std::string freeVar = freeVariableReason(otherMod); !freeVar.empty()) {
            rep.error = std::string(label) + " function: " + freeVar;
            return rep;
        }
    }

    // 1. Static symbolic hazard check
    DiagnosticSink checkDiags;
    CheckReport checkRep = checkModule(*astMod, &*inferred, &*ilMod, &checkDiags, opts.strictDomNullability);
    for (const auto& f : checkRep.findings) {
        rep.hazards.push_back(std::string(bugKindTag(f.kind)) + ": " + f.message);
    }
    // Also check literal division/modulo by zero in IL
    for (const auto& fn : ilMod->functions) {
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.instructions) {
                if ((inst.op == il::Op::Div || inst.op == il::Op::Mod) && inst.operands.size() >= 2) {
                    for (const auto& i2 : blk.instructions) {
                        if (i2.result == inst.operands[1] &&
                            ((i2.op == il::Op::ConstI32 && i2.immI32 == 0) ||
                             (i2.op == il::Op::ConstF64 && i2.immF64 == 0.0))) {
                            rep.hazards.push_back("div-by-zero: division or modulo by literal zero");
                        }
                    }
                }
            }
        }
    }
    rep.hazardFree = rep.hazards.empty();

    // 2. Deterministic lockstep audit
    std::vector<CheckDiagnostic> detDiags;
    checkDeterministicLockstep(*astMod, *ilMod, detDiags);
    for (const auto& d : detDiags) {
        rep.lockstepHazards.push_back(std::string(deterministicHazardTag(d.kind)) + ": " + d.message);
    }
    rep.deterministic = rep.lockstepHazards.empty();

    // 3. IL verification
    DiagnosticSink ilDiags;
    rep.proofsValid = il::verify(*ilMod, ilDiags) && !ilDiags.hasErrors();

    // 4. Optional equivalence proof against `opts.equivalentToSource`
    bool allSmtCertified = true;
    bool ranSmtProof = false;
    std::string eqCertKind;
    std::string rtCertKind;
    if (!opts.equivalentToSource.empty()) {
        rep.hasEquivalenceCheck = true;
        ranSmtProof = true;
        std::string normOther = proveSourceOf(opts.equivalentToSource, opts, "__ProveOtherClass", nullptr, fnName);
        std::string eqErr;
        EquivReport eq = proveSourceEquivalent(
            normalized, normOther, fnName, opts.domainMin, opts.domainMax, &eqErr);
        rep.equivalent = (eq.status == EquivStatus::Equivalent);
        rep.equivalenceDetail = eq.detail.empty() ? eqErr : eq.detail;
        allSmtCertified = allSmtCertified && rep.equivalent && eq.proofCertified;
        if (rep.equivalent && eq.proofCertified && !eq.proofCertKind.empty()) eqCertKind = eq.proofCertKind;
        if (eq.status == EquivStatus::Counterexample) {
            rep.hasCounterexample = true;
            rep.counterexampleArgs = eq.counterexampleArgs;
            rep.expectedOutput = eq.expectedOutput;
            rep.actualOutput = eq.actualOutput;
            rep.counterexampleFloats = eq.floatValues;
            rep.counterexampleCallsDiffer = eq.callsDiffer;
            if (!eq.functions.empty()) {
                rep.counterexampleSameObjectAs = eq.functions.front().sameObjectAs;
                rep.counterexampleSameObjects = eq.functions.front().sameObjects;
                rep.counterexampleParams = eq.functions.front().paramNames;
                rep.counterexampleArgKinds = eq.functions.front().argKinds;
            }
        }
    }

    // 5. Optional round-trip proof against `opts.inverseFnSource`
    if (!opts.inverseFnSource.empty()) {
        rep.hasRoundTripCheck = true;
        ranSmtProof = true;
        std::string encName;
        std::string decName;
        std::string encSrc = normalizeJsFunctionSource(fnSource, &encName, "__prove_encode");
        std::string decSrc = normalizeJsFunctionSource(opts.inverseFnSource, &decName, "__prove_decode");
        if (encName.empty()) encName = "__prove_encode";
        if (decName.empty()) decName = "__prove_decode";
        if (encName == decName) {
            decName = "__prove_decode_inv";
            size_t pos = decSrc.find(encName);
            if (pos != std::string::npos) {
                decSrc.replace(pos, encName.size(), decName);
            }
        }
        std::string combined = encSrc + "\n" + decSrc;
        std::string rtErr;
        EquivReport rt = proveRoundTripSource(
            combined, encName, decName, opts.domainMin, opts.domainMax, &rtErr);
        rep.roundTripProven = (rt.status == EquivStatus::Equivalent);
        rep.roundTripDetail = rt.detail.empty() ? rtErr : rt.detail;
        allSmtCertified = allSmtCertified && rep.roundTripProven && rt.proofCertified;
        if (rep.roundTripProven && rt.proofCertified && !rt.proofCertKind.empty()) {
            rtCertKind = rt.proofCertKind;
        }
        if (rt.status == EquivStatus::Counterexample) {
            rep.hasCounterexample = true;
            rep.counterexampleArgs = rt.counterexampleArgs;
            rep.expectedOutput = rt.expectedOutput;
            rep.actualOutput = rt.actualOutput;
            rep.counterexampleFloats = rt.floatValues;
        }
    }

    // 6. Optional test vector synthesis
    if (opts.synthesizeTests) {
        SynthTestsReport synth = synthesizeModuleTests(*ilMod, astMod.get(), "prove_target.js");
        rep.synthesizedTests = std::move(synth.tests);
        for (const auto& tc : rep.synthesizedTests) {
            if (tc.kind == SynthTestKind::HazardReproducer) {
                rep.hazards.push_back("smt-hazard: " + tc.hazardDescription);
                rep.hazardFree = false;
            }
        }
    }

    rep.smtProofCertified = ranSmtProof && allSmtCertified;
    if (rep.smtProofCertified) {
        if (!eqCertKind.empty() && !rtCertKind.empty() && eqCertKind != rtCertKind) {
            rep.smtProofCertKind = eqCertKind + "+" + rtCertKind;
        } else {
            rep.smtProofCertKind = !eqCertKind.empty() ? eqCertKind : rtCertKind;
        }
    } else if (ranSmtProof) {
        rep.smtProofCertKind = "unverified";
    }
    rep.verified = rep.hazardFree && rep.deterministic && rep.proofsValid &&
                   rep.equivalent && rep.roundTripProven;
    rep.sha256 = support::sha256Hex(normalized);

    std::ostringstream cert;
    cert << "{"
         << "\"schema\":\"bronze.proof.cert.v1\","
         << "\"function\":\"" << jsonEscape(fnName) << "\","
         << "\"verified\":" << (rep.verified ? "true" : "false") << ","
         << "\"hazardFree\":" << (rep.hazardFree ? "true" : "false") << ","
         << "\"deterministic\":" << (rep.deterministic ? "true" : "false") << ","
         << "\"proofsValid\":" << (rep.proofsValid ? "true" : "false") << ","
         << "\"equivalent\":" << (rep.equivalent ? "true" : "false") << ","
         << "\"roundTripProven\":" << (rep.roundTripProven ? "true" : "false") << ","
         << "\"smtProofCertified\":" << (rep.smtProofCertified ? "true" : "false") << ","
         << "\"smtProofCertKind\":\"" << jsonEscape(rep.smtProofCertKind) << "\","
         << "\"sha256\":\"" << rep.sha256 << "\""
         << "}";
    rep.certificateJson = cert.str();
    return rep;
}

}  // namespace bronze::check

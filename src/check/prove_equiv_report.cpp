#include "check/join_method_calls.h"
#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/il_interp.h"
#include "check/prove_equiv_sym.h"
#include "check/big_stack.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <verify/bv_solver.hpp>
#include <brass/verify/bv_theories.hpp>

#include "lex/lexer.h"
#include "lower/lower.h"
#include "modules/modules.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

#include "check/prove_equiv_detail.h"

namespace bronze::check {
namespace equiv_detail {

// A counterexample value as JS would print it: a double's bits as that
// double (shortest round-trip form), else the integer.
std::string cexValueText(int64_t v, bool isFloat) {
    // An object token (prove_equiv_heap getObjectToken): the value is an object.
    if ((static_cast<uint64_t>(v) >> 48) == 0x00B1u) return "object";
    if (!isFloat) return std::to_string(v);
    double d;
    std::memcpy(&d, &v, sizeof d);
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return d > 0 ? "Infinity" : "-Infinity";
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.17g", d);
    for (int prec = 1; prec < 17; ++prec) {
        char shorter[32];
        std::snprintf(shorter, sizeof shorter, "%.*g", prec, d);
        if (std::strtod(shorter, nullptr) == d) return shorter;
    }
    return buf;
}

// The same in JSON, where NaN and the infinities are strings.
std::string cexJson(int64_t v, bool isFloat) {
    std::string t = cexValueText(v, isFloat);
    if (t == "NaN" || t == "Infinity" || t == "-Infinity") return "\"" + t + "\"";
    return t;
}

const std::string& effectiveFnName(const il::Function& fn) {
    return !fn.displayName.empty() ? fn.displayName : fn.name;
}

bool functionMatchesName(const il::Function& fn, std::string_view query) {
    if (fn.name == query || fn.displayName == query) return true;
    auto pos = fn.name.rfind("::");
    if (pos != std::string::npos && std::string_view(fn.name).substr(pos + 2) == query) {
        return true;
    }
    if (!fn.displayName.empty()) {
        auto dot = fn.displayName.rfind('.');
        if (dot != std::string::npos && std::string_view(fn.displayName).substr(dot + 1) == query) {
            return true;
        }
    }
    return false;
}

bool ilFunctionsIdentical(const il::Module& modA, const il::Function& a,
                          const il::Module& modB, const il::Function& b) {
    if (a.blocks.size() != b.blocks.size() || a.params.size() != b.params.size()) return false;
    for (size_t bi = 0; bi < a.blocks.size(); ++bi) {
        const auto& ba = a.blocks[bi];
        const auto& bb = b.blocks[bi];
        if (ba.instructions.size() != bb.instructions.size()) return false;
        for (size_t ii = 0; ii < ba.instructions.size(); ++ii) {
            const auto& ia = ba.instructions[ii];
            const auto& ib = bb.instructions[ii];
            // The constant's bits: NaN is not equal to itself.
            if (ia.op != ib.op || ia.result != ib.result || ia.operands != ib.operands ||
                ia.immI32 != ib.immI32 || std::bit_cast<uint64_t>(ia.immF64) != std::bit_cast<uint64_t>(ib.immF64) ||
                ia.target.block != ib.target.block || ia.elseTarget.block != ib.elseTarget.block) {
                return false;
            }
            if (ia.keyIndex != ib.keyIndex) {
                std::string_view ka = (ia.keyIndex < modA.keyConstants.size())
                                          ? std::string_view(modA.keyConstants[ia.keyIndex])
                                          : std::string_view{};
                std::string_view kb = (ib.keyIndex < modB.keyConstants.size())
                                          ? std::string_view(modB.keyConstants[ib.keyIndex])
                                          : std::string_view{};
                if (ka != kb) return false;
            }
        }
    }
    return true;
}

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

void populateAssignedMethodDisplayNames(il::Module& mod) {
    for (const auto& fn : mod.functions) {
        std::unordered_map<il::ValueId, uint32_t> fnValToCallee;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.instructions) {
                if ((inst.op == il::Op::CreateFunction || inst.op == il::Op::FunctionRef) &&
                    inst.result != il::kNoValue && inst.calleeIndex < mod.functions.size()) {
                    fnValToCallee[inst.result] = inst.calleeIndex;
                } else if ((inst.op == il::Op::Box || inst.op == il::Op::Unbox) &&
                           !inst.operands.empty() && inst.result != il::kNoValue &&
                           fnValToCallee.count(inst.operands[0])) {
                    fnValToCallee[inst.result] = fnValToCallee[inst.operands[0]];
                } else if ((inst.op == il::Op::PropSet || inst.op == il::Op::MethodDef) &&
                           inst.operands.size() >= 2 && inst.keyIndex < mod.keyConstants.size()) {
                    auto it = fnValToCallee.find(inst.operands[1]);
                    if (it != fnValToCallee.end() && it->second < mod.functions.size()) {
                        il::Function& target = mod.functions[it->second];
                        if (target.displayName.empty() || target.displayName.find("anon") != std::string::npos) {
                            target.displayName = mod.keyConstants[inst.keyIndex];
                        }
                    }
                }
            }
        }
    }
}

bool lowerFileToModule(const std::string& path,
                       const std::vector<modules::ModuleRoot>& moduleRoots,
                       const std::string& importMapPath,
                       il::Module& outMod,
                       std::string& errorMsg) {
    SourceSet sources;
    DiagnosticSink diags;
    auto astMod = modules::loadProgram(path, sources, diags, {moduleRoots, importMapPath});
    if (diags.hasErrors() || !astMod) {
        errorMsg = diags.render(sources);
        return false;
    }
    auto inferred = types::inferModule(*astMod, diags);
    if (diags.hasErrors() || !inferred) {
        errorMsg = diags.render(sources);
        return false;
    }
    auto lowered = lower::lowerModule(*astMod, diags, &*inferred, nullptr, &sources);
    if (diags.hasErrors() || !lowered) {
        errorMsg = diags.render(sources);
        return false;
    }
    outMod = std::move(*lowered);
    joinMethodCalls(outMod);
    populateAssignedMethodDisplayNames(outMod);
    return true;
}

}  // namespace equiv_detail

bool lowerSingleSourceForEquiv(std::string_view src,
                               std::string_view virtualName,
                               il::Module& outMod,
                               std::string* errorOut) {
    SourceSet sources;
    const auto& buf = sources.add(std::string(virtualName), std::string(src));
    DiagnosticSink diags;
    auto tokens = Lexer(buf, diags).lex();
    if (diags.hasErrors()) {
        if (errorOut) *errorOut = diags.render(buf);
        return false;
    }
    auto astMod = Parser(std::move(tokens), diags).parseModule(std::string(virtualName));
    if (diags.hasErrors() || !astMod) {
        if (errorOut) *errorOut = diags.render(buf);
        return false;
    }
    auto inferred = types::inferModule(*astMod, diags);
    if (diags.hasErrors() || !inferred) {
        if (errorOut) *errorOut = diags.render(buf);
        return false;
    }
    auto lowered = lower::lowerModule(*astMod, diags, &*inferred, nullptr, &sources);
    if (diags.hasErrors() || !lowered) {
        if (errorOut) *errorOut = diags.render(buf);
        return false;
    }
    outMod = std::move(*lowered);
    joinMethodCalls(outMod);
    equiv_detail::populateAssignedMethodDisplayNames(outMod);
    return true;
}

std::string freeVariableReason(const il::Module& mod) {
    for (const auto& fn : mod.functions) {
        if (fn.isExternal) continue;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.instructions) {
                if (inst.op != il::Op::ResolveName) continue;
                std::string name = inst.keyIndex < mod.keyConstants.size()
                                       ? mod.keyConstants[inst.keyIndex] : std::string("?");
                return "free variable " + name +
                       ": the function's source is analysed, not its closure; pass the value "
                       "as a parameter or inline it";
            }
        }
    }
    return {};
}

namespace equiv_detail {


// The functions of `mod` a method call by `key` may run: those named `key`,
// `Cls.key` or `x_key` (findMethodCalleeInModule's resolution).
std::vector<uint32_t> methodsNamed(const il::Module& mod, const std::string& key) {
    std::vector<uint32_t> out;
    auto endsWith = [](const std::string& s, const std::string& suf) {
        return s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
    };
    for (size_t i = 0; i < mod.functions.size(); ++i) {
        const auto& f = mod.functions[i];
        if (f.isExternal || f.isEntryPoint || f.name == "main") continue;
        if (f.name == key || f.displayName == key || endsWith(f.displayName, "." + key) ||
            endsWith(f.name, "." + key) || endsWith(f.name, "_" + key)) {
            out.push_back(static_cast<uint32_t>(i));
        }
    }
    return out;
}

// Whether `a` and `b` are the same IL, and so is every function they call,
// make or name, pairwise (a cycle is taken as the same).
bool sameFunctionDeep(const il::Module& modA, uint32_t ai, const il::Module& modB, uint32_t bi,
                      std::set<std::pair<uint32_t, uint32_t>>& assumed) {
    if (ai >= modA.functions.size() || bi >= modB.functions.size()) return false;
    if (!assumed.insert({ai, bi}).second) return true;
    const il::Function& a = modA.functions[ai];
    const il::Function& b = modB.functions[bi];
    if (a.isExternal != b.isExternal) return false;
    if (!ilFunctionsIdentical(modA, a, modB, b)) return false;
    for (size_t bk = 0; bk < a.blocks.size(); ++bk) {
        for (size_t ik = 0; ik < a.blocks[bk].instructions.size(); ++ik) {
            const auto& ia = a.blocks[bk].instructions[ik];
            const auto& ib = b.blocks[bk].instructions[ik];
            if (ia.op == il::Op::Call || ia.op == il::Op::CreateFunction || ia.op == il::Op::FunctionRef) {
                if (!sameFunctionDeep(modA, ia.calleeIndex, modB, ib.calleeIndex, assumed)) return false;
            }
            if ((ia.directTarget != il::Instruction::kNoDirectTarget) !=
                (ib.directTarget != il::Instruction::kNoDirectTarget)) {
                return false;
            }
            if (ia.directTarget != il::Instruction::kNoDirectTarget &&
                !sameFunctionDeep(modA, ia.directTarget, modB, ib.directTarget, assumed)) {
                return false;
            }
            if ((ia.op == il::Op::MethodCall || ia.op == il::Op::MethodCallSpread) &&
                ia.keyIndex < modA.keyConstants.size()) {
                const auto ma = methodsNamed(modA, modA.keyConstants[ia.keyIndex]);
                const auto mb = methodsNamed(modB, modA.keyConstants[ia.keyIndex]);
                if (ma.size() != mb.size()) return false;
                for (size_t m = 0; m < ma.size(); ++m) {
                    if (!sameFunctionDeep(modA, ma[m], modB, mb[m], assumed)) return false;
                }
            }
        }
    }
    return true;
}


// Whether the two modules' inits are the same code, all they call too.
bool sameModuleInit(const il::Module& a, const il::Module& b) {
    auto entry = [](const il::Module& m) {
        for (uint32_t i = 0; i < m.functions.size(); ++i) {
            const auto& f = m.functions[i];
            if (!f.isExternal && (f.isEntryPoint || f.name == "main")) return i;
        }
        return UINT32_MAX;
    };
    const uint32_t ea = entry(a), eb = entry(b);
    if (ea == UINT32_MAX || eb == UINT32_MAX) return ea == eb;
    std::set<std::pair<uint32_t, uint32_t>> assumed;
    return sameFunctionDeep(a, ea, b, eb, assumed);
}


}  // namespace equiv_detail

using namespace equiv_detail;

const char* equivStatusTag(EquivStatus status) {
    switch (status) {
        case EquivStatus::Equivalent: return "EQUIVALENT";
        case EquivStatus::Bounded: return "BOUNDED";
        case EquivStatus::Counterexample: return "COUNTEREXAMPLE";
        case EquivStatus::Unknown: return "UNKNOWN";
    }
    return "UNKNOWN";
}

bool ProveEquivReport::allEquivalent() const {
    if (!unpaired.empty()) return false;
    if (functions.empty()) return !unchanged.empty();
    for (const auto& f : functions) {
        if (f.status != EquivStatus::Equivalent) return false;
    }
    return true;
}

bool ProveEquivReport::hasCounterexample() const {
    for (const auto& f : functions) {
        if (f.status == EquivStatus::Counterexample) return true;
    }
    return false;
}

std::string ProveEquivReport::renderText() const {
    std::ostringstream os;
    for (const auto& f : functions) {
        os << f.name << ": " << equivStatusTag(f.status);
        if (f.status == EquivStatus::Bounded) {
            os << " (";
            bool first = true;
            if (f.bounds.maxLoopIterations > 0) {
                os << "loop <= " << f.bounds.maxLoopIterations;
                first = false;
            }
            if (f.bounds.maxArrayLength > 0) {
                if (!first) os << ", ";
                os << "arrayLen <= " << f.bounds.maxArrayLength;
                first = false;
            }
            if (f.bounds.maxStringLength > 0) {
                if (!first) os << ", ";
                os << "stringLen <= " << f.bounds.maxStringLength;
                first = false;
            }
            if (!f.detail.empty()) {
                if (!first) os << "; ";
                os << f.detail;
            }
            os << ")";
        } else if (f.status == EquivStatus::Counterexample) {
            os << " (";
            for (size_t i = 0; i < f.counterexampleArgs.size(); ++i) {
                if (i > 0) os << ", ";
                std::string pname = (i < f.paramNames.size()) ? f.paramNames[i] : ("arg_" + std::to_string(i));
                if (i < f.sameObjectAs.size() && !f.sameObjectAs[i].empty()) {
                    os << pname << " = " << f.sameObjectAs[i];
                    continue;
                }
                const uint8_t k = i < f.argKinds.size() ? f.argKinds[i] : 0;
                os << pname << " = "
                   << (k == 2 ? std::string("undefined") : k == 3 ? std::string("null")
                                                                  : cexValueText(f.counterexampleArgs[i], f.floatValues));
            }
            os << ")";
            for (size_t g = 0; g < f.sameObjects.size(); ++g) {
                os << (g ? "; " : " with ");
                for (size_t m = 0; m < f.sameObjects[g].size(); ++m) os << (m ? " and " : "") << f.sameObjects[g][m];
                if (g + 1 == f.sameObjects.size()) os << " the same object";
            }
            auto retText = [&](bool threw, uint8_t kind, int64_t v) {
                if (threw) return std::string("throws");
                if (kind == 1) return std::string(v != 0 ? "true" : "false");
                if (kind == 2) return std::string("undefined");
                if (kind == 3) return std::string("null");
                return cexValueText(v, f.floatValues);
            };
            if (!f.callsDiffer.empty()) {
                os << " -> " << f.callsDiffer;
            } else {
                os << " -> old = " << retText(f.oldThrows, f.oldReturnKind, f.oldReturnValue)
                   << ", new = " << retText(f.newThrows, f.newReturnKind, f.newReturnValue);
            }
        } else if (f.status == EquivStatus::Unknown && !f.detail.empty()) {
            os << " (" << f.detail << ")";
        } else if (f.status == EquivStatus::Equivalent) {
            // What the proof takes for granted.
            const size_t at = f.detail.find(" (calls outside the module");
            if (at != std::string::npos) os << f.detail.substr(at);
        }
        if (f.calleeChangedOnly) os << " [its own code is the same: a function it calls changed]";
        os << "\n";
    }
    if (!unchanged.empty()) {
        os << unchanged.size() << " unchanged (not compared):";
        for (const auto& n : unchanged) os << " " << n;
        os << "\n";
    }
    if (!unpaired.empty()) {
        os << unpaired.size() << " not paired (added or removed beside same-named functions, not compared):";
        for (const auto& n : unpaired) os << " " << n;
        os << "\n";
    }
    return os.str();
}

std::string ProveEquivReport::renderJson() const {
    std::ostringstream os;
    os << "{\"functions\":[";
    for (size_t i = 0; i < functions.size(); ++i) {
        if (i > 0) os << ",";
        const auto& f = functions[i];
        os << "{\"name\":\"" << jsonEscape(f.name) << "\","
           << "\"status\":\"" << equivStatusTag(f.status) << "\","
           << "\"detail\":\"" << jsonEscape(f.detail) << "\"";
        if (f.calleeChangedOnly) os << ",\"calleeChangedOnly\":true";
        if (f.status == EquivStatus::Bounded || f.bounds.hasBounds()) {
            os << ",\"bounds\":{"
               << "\"loopTripCount\":" << f.bounds.maxLoopIterations << ","
               << "\"arrayLength\":" << f.bounds.maxArrayLength << ","
               << "\"stringLength\":" << f.bounds.maxStringLength << "}";
        }
        if (f.status == EquivStatus::Counterexample) {
            os << ",\"counterexample\":{\"params\":[";
            for (size_t j = 0; j < f.paramNames.size(); ++j) {
                if (j > 0) os << ",";
                os << "\"" << jsonEscape(f.paramNames[j]) << "\"";
            }
            os << "],\"args\":[";
            // An undefined argument is written as null, and named in argKinds.
            bool anyKind = false;
            for (size_t j = 0; j < f.counterexampleArgs.size(); ++j) {
                if (j > 0) os << ",";
                const uint8_t k = j < f.argKinds.size() ? f.argKinds[j] : 0;
                anyKind = anyKind || k == 2 || k == 3;
                os << ((k == 2 || k == 3) ? std::string("null") : cexJson(f.counterexampleArgs[j], f.floatValues));
            }
            if (anyKind) {
                os << "],\"argKinds\":[";
                for (size_t j = 0; j < f.counterexampleArgs.size(); ++j) {
                    const uint8_t k = j < f.argKinds.size() ? f.argKinds[j] : 0;
                    os << (j ? "," : "") << (k == 2 ? "\"undefined\"" : k == 3 ? "\"null\"" : "\"number\"");
                }
            }
            os << "]";
            if (!f.callsDiffer.empty()) {
                // What tells them apart is their calls, not what they return.
                os << ",\"callsDiffer\":\"" << jsonEscape(f.callsDiffer) << "\"";
            } else {
                os << ",\"oldReturn\":" << cexJson(f.oldReturnValue, f.floatValues)
                   << ",\"newReturn\":" << cexJson(f.newReturnValue, f.floatValues)
                   << ",\"oldThrows\":" << (f.oldThrows ? "true" : "false")
                   << ",\"newThrows\":" << (f.newThrows ? "true" : "false");
            }
            auto kindTag = [](uint8_t k) { return k == 1 ? "boolean" : k == 2 ? "undefined" : k == 3 ? "null" : "number"; };
            if (f.oldReturnKind != 0 || f.newReturnKind != 0) {
                os << ",\"oldReturnKind\":\"" << kindTag(f.oldReturnKind) << "\",\"newReturnKind\":\""
                   << kindTag(f.newReturnKind) << "\"";
            }
            if (!f.sameObjectAs.empty()) {
                os << ",\"sameObjectAs\":[";
                for (size_t j = 0; j < f.sameObjectAs.size(); ++j) {
                    if (j > 0) os << ",";
                    os << "\"" << jsonEscape(f.sameObjectAs[j]) << "\"";
                }
                os << "]";
            }
            if (!f.sameObjects.empty()) {
                os << ",\"sameObjects\":[";
                for (size_t g = 0; g < f.sameObjects.size(); ++g) {
                    os << (g ? ",[" : "[");
                    for (size_t m = 0; m < f.sameObjects[g].size(); ++m) {
                        os << (m ? "," : "") << "\"" << jsonEscape(f.sameObjects[g][m]) << "\"";
                    }
                    os << "]";
                }
                os << "]";
            }
            os << "}";
        }
        os << "}";
    }
    os << "]";
    if (!unchanged.empty()) {
        os << ",\"unchanged\":[";
        for (size_t i = 0; i < unchanged.size(); ++i) os << (i ? "," : "") << "\"" << jsonEscape(unchanged[i]) << "\"";
        os << "]";
    }
    if (!unpaired.empty()) {
        os << ",\"unpaired\":[";
        for (size_t i = 0; i < unpaired.size(); ++i) os << (i ? "," : "") << "\"" << jsonEscape(unpaired[i]) << "\"";
        os << "]";
    }
    os << ",\"allEquivalent\":" << (allEquivalent() ? "true" : "false") << "}\n";
    return os.str();
}

}  // namespace bronze::check

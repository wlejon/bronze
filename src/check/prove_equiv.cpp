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

namespace bronze::check {
namespace {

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
    populateAssignedMethodDisplayNames(outMod);
    return true;
}

}  // namespace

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
    populateAssignedMethodDisplayNames(outMod);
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

namespace {

// One aliasing of a function's objects (compareIlFunctionPair enumerates
// them). Paths are heap paths: "this", "arg_<i>", "this.p", "arg_0.q".
struct Aliasing {
    std::vector<std::string> argRoot;               // per parameter: the object it is, or ""
    std::vector<std::string> argToken;              // per parameter: the object whose token is its value, or ""
    std::map<std::string, std::string> seeds;       // field path -> the object it is (itself: its own token)
    bool grouped = false;                           // some objects are one (else: each its own token)
};

// The objects a run read or wrote through, and those it wrote a field of.
std::vector<uint32_t> methodsNamed(const il::Module& mod, const std::string& key);

// Whether `fn`, or a module function it calls or creates, makes a string: a
// string literal, a concatenation, a conversion to a string.
bool makesStrings(const il::Module& mod, uint32_t fi, std::set<uint32_t>& seen) {
    if (fi >= mod.functions.size() || !seen.insert(fi).second) return false;
    for (const auto& blk : mod.functions[fi].blocks) {
        for (const auto& inst : blk.instructions) {
            using Op = il::Op;
            switch (inst.op) {
                case Op::ConcatBegin: case Op::ConcatAppend: case Op::ConcatEnd: case Op::ConcatN: case Op::ToStr:
                    return true;
                case Op::Box:
                    if (inst.operands.empty() && inst.keyIndex < mod.keyConstants.size()) return true;
                    break;
                case Op::Call: case Op::CreateFunction: case Op::FunctionRef:
                    if (makesStrings(mod, inst.calleeIndex, seen)) return true;
                    break;
                case Op::MethodCall: case Op::MethodCallSpread:
                    if (inst.keyIndex < mod.keyConstants.size()) {
                        for (uint32_t m : methodsNamed(mod, mod.keyConstants[inst.keyIndex])) {
                            if (makesStrings(mod, m, seen)) return true;
                        }
                    }
                    break;
                default:
                    break;
            }
            if (inst.directTarget != il::Instruction::kNoDirectTarget &&
                makesStrings(mod, inst.directTarget, seen)) {
                return true;
            }
        }
    }
    return false;
}

// Whether it (or a function it may call) has a `+` that may be given a
// string: one not typed a number, or a concatenation.
bool plusOnNonNumbers(const il::Module& mod, uint32_t fi, std::set<uint32_t>& seen) {
    if (fi >= mod.functions.size() || !seen.insert(fi).second) return false;
    for (const auto& blk : mod.functions[fi].blocks) {
        for (const auto& inst : blk.instructions) {
            using Op = il::Op;
            switch (inst.op) {
                case Op::ConcatBegin: case Op::ConcatAppend: case Op::ConcatEnd: case Op::ConcatN: case Op::ToStr:
                    return true;
                case Op::Add:
                    if (inst.type != il::Type::I32 && inst.type != il::Type::F64) return true;
                    break;
                case Op::Call: case Op::CreateFunction: case Op::FunctionRef:
                    if (plusOnNonNumbers(mod, inst.calleeIndex, seen)) return true;
                    break;
                case Op::MethodCall: case Op::MethodCallSpread:
                    if (inst.keyIndex < mod.keyConstants.size()) {
                        for (uint32_t m : methodsNamed(mod, mod.keyConstants[inst.keyIndex])) {
                            if (plusOnNonNumbers(mod, m, seen)) return true;
                        }
                    }
                    break;
                default:
                    break;
            }
            if (inst.directTarget != il::Instruction::kNoDirectTarget &&
                plusOnNonNumbers(mod, inst.directTarget, seen)) {
                return true;
            }
        }
    }
    return false;
}

// Whether a string it makes may reach a `+` (taken over doubles, its
// encoding would be added as a number).
bool stringsMayMeetPlus(const il::Module& mod, const il::Function& fn) {
    for (uint32_t i = 0; i < mod.functions.size(); ++i) {
        if (&mod.functions[i] != &fn) continue;
        std::set<uint32_t> seenM, seenP;
        return makesStrings(mod, i, seenM) && plusOnNonNumbers(mod, i, seenP);
    }
    return true;
}


bool coneUnknownsAreTypeofTests(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root);
// The keys of fields a module compares with undefined or null (`o.k ===
// undefined`, `o.k == null`, `o.k ?? d`): of the whole module, since its
// functions are inlined into one another.
void nullTestedFieldKeys(const il::Module& mod, std::set<std::string>& out) {
    for (const auto& fn : mod.functions) {
        std::unordered_map<il::ValueId, const il::Instruction*> def;
        for (const auto& b : fn.blocks)
            for (const auto& i : b.instructions)
                if (i.result != il::kNoValue) def[i.result] = &i;
        auto fieldKey = [&](il::ValueId v) -> const std::string* {
            auto it = def.find(v);
            if (it == def.end() || it->second->op != il::Op::PropGet) return nullptr;
            return it->second->keyIndex < mod.keyConstants.size() ? &mod.keyConstants[it->second->keyIndex] : nullptr;
        };
        auto isNull = [&](il::ValueId v) {
            auto it = def.find(v);
            return it != def.end() && (it->second->op == il::Op::ConstUndefined || it->second->op == il::Op::ConstNull);
        };
        for (const auto& b : fn.blocks) {
            for (const auto& i : b.instructions) {
                const std::string* k = nullptr;
                if (i.op == il::Op::IsNullish && !i.operands.empty()) {
                    k = fieldKey(i.operands[0]);
                } else if ((i.op == il::Op::StrictEq || i.op == il::Op::LooseEq || i.op == il::Op::CmpEq ||
                            i.op == il::Op::CmpNe) && i.operands.size() == 2) {
                    if (isNull(i.operands[1])) k = fieldKey(i.operands[0]);
                    else if (isNull(i.operands[0])) k = fieldKey(i.operands[1]);
                }
                if (k) out.insert(*k);
            }
        }
    }
}
bool coneHasUf(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root, std::string_view name);

// The most terms a comparison's condition may have for the solver to be asked.
constexpr size_t kMaxSolveCone = 500000;

// The solver on a stack of its own: lowering arrays and UFs recurses as deep
// as a term (a module's objects compared after a call outside nest tens of
// thousands deep).
static brass::verify::SolveOutcome solveDeep(const brass::verify::BVContext& ctx, brass::verify::BVNodeId cond) {
    brass::verify::SolveOutcome out;
    runOnStack(kSymbolicEvalStack, [&] { out = brass::verify::solve_nonzero(ctx, cond); });
    return out;
}

// Whether, on the arguments `model` gives, the versions make different calls
// outside the module whatever those calls return: each version's calls in
// order (SymbolicHeapState::world, a chain of `call:` UFs, each keyed by the
// world before it), the way taken at each branch decided by the arguments
// alone (one decided by what a call returned: no answer). Where both make the
// same calls, given the same (the same term, or the same number), up to one
// where they call different functions, or one makes a call the other does
// not, they differ: a host whose calls return and throw nothing tells them
// apart. `out` says how.
bool callsDivergeUnder(const brass::verify::BVContext& ctx, brass::verify::BVNodeId oldW,
                       brass::verify::BVNodeId newW, brass::verify::BVNodeId start,
                       brass::verify::BVNodeId oldStart, brass::verify::BVNodeId newStart,
                       // Each version's "went past a bound" node (the calls
                       // past it are not in its world, so on those arguments
                       // neither may), then its "threw" node: each decided by
                       // the arguments alone. 0 for none.
                       const std::vector<brass::verify::BVNodeId>& notExceeded,
                       const std::vector<brass::verify::BVNodeId>& decided,
                       // Each version's results (return, kind, threw, what it
                       // left in the heap): a call they hold must be one its
                       // world has, or the world is not all its calls.
                       const std::vector<brass::verify::BVNodeId>& oldOut,
                       const std::vector<brass::verify::BVNodeId>& newOut,
                       const std::vector<uint64_t>& model, std::string& out) {
    using brass::verify::BVNodeId;
    using brass::verify::BVOp;
    const auto& nodes = ctx.nodes();
    std::vector<uint64_t> vals;
    ctx.evaluate_all(model, vals);
    // What a call returned (or an array) reaches: not decided by the arguments.
    // Whether a call threw is decided, for the host taken: one whose calls
    // throw nothing (a `throws:` UF evaluates to 0, as evaluate_all gives
    // every UF but Math's).
    std::vector<uint8_t> tainted(nodes.size(), 0);
    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& n = nodes[i];
        if (n.op == BVOp::UF && ctx.uf_symbol_name(n.imm).rfind("throws:", 0) == 0) {
            if (vals[i] != 0) return false;
        } else if (n.op == BVOp::Var) {
            // The caller's choice: an argument (its kind), or a field the
            // receiver or a parameter starts with. Any other (a module
            // variable or field init left unknown, a global's) is the host's
            // through what init's calls returned: not the model's to pick.
            const std::string& vn = n.imm < ctx.vars().size() ? ctx.vars()[n.imm].name : std::string();
            auto rooted = [&](const std::string& p) {
                return p == "this" || p.rfind("this.", 0) == 0 || p.rfind("this[", 0) == 0 || p.rfind("arg_", 0) == 0;
            };
            const bool callers = vn.rfind("arg_", 0) == 0 || vn.rfind("kind_", 0) == 0 ||
                                 (vn.rfind("heap:", 0) == 0 && rooted(vn.substr(5)));
            tainted[i] = callers ? 0 : 1;
        } else if (n.op == BVOp::UF || n.op == BVOp::ArrayVar || n.op == BVOp::Select || n.op == BVOp::Store) {
            tainted[i] = 1;
        } else if (n.op != BVOp::Var && n.op != BVOp::Const) {
            auto t = [&](BVNodeId c) { return c < i && tainted[c]; };
            tainted[i] = t(n.a) || t(n.b) || t(n.c);
        }
    }
    for (BVNodeId e : notExceeded) {
        if (e != 0 && (e >= nodes.size() || tainted[e] || (vals[e] & 1))) return false;
    }
    for (BVNodeId d : decided) {
        if (d != 0 && (d >= nodes.size() || tainted[d])) return false;
    }
    // A call's name, as one host function: `globalThis.host.f` is `host.f`.
    // Empty where the name may not say which function it is: an operation
    // taken as a call (`(PropGet)`, of a value of no known type), a computed
    // key (`o["h"]()` is `.h`'s call under another name), `f.call(o)`.
    auto callName = [&](BVNodeId c) -> std::string {
        std::string nm(ctx.uf_symbol_name(nodes[c].imm).substr(5));
        const bool isNew = nm.rfind("new ", 0) == 0;
        std::string rest = isNew ? nm.substr(4) : nm;
        for (bool again = true; again;) {
            again = false;
            for (const char* g : {"globalThis.", "window.", "self.", "global."}) {
                if (rest.rfind(g, 0) == 0) { rest = rest.substr(std::strlen(g)); again = true; }
            }
        }
        if (rest.empty() || rest[0] == '(' || rest.find_first_of("[]()") != std::string::npos) return "";
        for (const char* m : {".call", ".apply", ".bind"}) {
            const size_t l = std::strlen(m);
            if (rest.size() >= l && rest.compare(rest.size() - l, l, m) == 0) return "";
        }
        return (isNew ? "new " : "") + rest;
    };
    // (Each walks back to where its function began: module init's calls
    // before it are not the function's.)
    auto walk = [&](BVNodeId w, BVNodeId own, std::vector<BVNodeId>& calls, BVNodeId& base) {
        for (int guard = 0; guard < 100000; ++guard) {
            if (w == 0 || w == start || (own != 0 && w == own)) { base = start; break; }
            if (w >= nodes.size()) return false;
            const auto& n = nodes[w];
            if (n.op == BVOp::Ite) {
                if (n.a >= nodes.size() || tainted[n.a]) return false;
                w = (vals[n.a] & 1) ? n.b : n.c;
                continue;
            }
            if (n.op == BVOp::UF && ctx.uf_symbol_name(n.imm).rfind("call:", 0) == 0 && !ctx.uf_args(w).empty()) {
                // A builtin's own call is no host's to see, so not one of the
                // calls compared, where it calls nothing back as it runs:
                // given nothing, or a constructor that takes what it is
                // given without calling it (new FinalizationRegistry(cb)).
                // Any other (Float64Array.from(v) iterates v, which may be
                // the host's): no answer.
                std::string nm = callName(w);
                if (nm.empty()) return false;
                const bool isNew = nm.rfind("new ", 0) == 0;
                if (isNew) nm = nm.substr(4);
                const std::string root = nm.substr(0, nm.find_first_of(".[("));
                if (!isBuiltinGlobalName(root) && root != "FinalizationRegistry") {
                    calls.push_back(w);
                } else {
                    const bool inert = isNew && (root == "FinalizationRegistry" || root == "WeakRef") && nm == root;
                    if (!inert && ctx.uf_args(w).size() > 1) return false;
                }
                w = ctx.uf_args(w)[0];
                continue;
            }
            base = w;
            break;
        }
        std::reverse(calls.begin(), calls.end());
        return true;
    };
    std::vector<BVNodeId> oc, nc;
    BVNodeId ob = 0, nb = 0;
    if (!walk(oldW, oldStart, oc, ob) || !walk(newW, newStart, nc, nb) || ob != nb) return false;
    // The calls each world holds (every way, through each call's world):
    // the function's, and from where it began back, module init's.
    auto isCall = [&](BVNodeId c) {
        return nodes[c].op == BVOp::UF && ctx.uf_symbol_name(nodes[c].imm).rfind("call:", 0) == 0;
    };
    auto worldCalls = [&](std::vector<BVNodeId> stk, std::set<BVNodeId>& calls) {
        std::set<BVNodeId> seen;
        while (!stk.empty()) {
            const BVNodeId w = stk.back();
            stk.pop_back();
            if (w == 0 || w >= nodes.size() || !seen.insert(w).second) continue;
            const auto& n = nodes[w];
            if (n.op == BVOp::Ite) {
                stk.push_back(n.b);
                stk.push_back(n.c);
            } else if (isCall(w) && !ctx.uf_args(w).empty()) {
                calls.insert(w);
                stk.push_back(ctx.uf_args(w)[0]);
            }
        }
    };
    // Every call a version's results hold is one of those: otherwise its
    // world is not all the calls it made, and which it made is not known.
    auto accounted = [&](BVNodeId w, BVNodeId own, const std::vector<BVNodeId>& outs) {
        std::set<BVNodeId> calls;
        worldCalls({w, own, start}, calls);
        std::vector<BVNodeId> stk(outs.begin(), outs.end());
        std::vector<uint8_t> seen(nodes.size(), 0);
        while (!stk.empty()) {
            const BVNodeId v = stk.back();
            stk.pop_back();
            if (v == 0 || v >= nodes.size() || seen[v]) continue;
            seen[v] = 1;
            const auto& n = nodes[v];
            if (n.op == BVOp::UF) {
                // (An object init made of a builtin, `new Map()`, the n-th of
                // its kind, keyed by its number and no world: a value, no
                // call a host sees.)
                const bool builtinObject = [&] {
                    if (!isCall(v) || ctx.uf_args(v).empty() || nodes[ctx.uf_args(v)[0]].op != BVOp::Const) return false;
                    std::string nm(ctx.uf_symbol_name(nodes[v].imm).substr(5));
                    if (nm.rfind("new ", 0) == 0) nm = nm.substr(4);
                    return isBuiltinGlobalName(nm.substr(0, nm.find_first_of(".[(")));
                }();
                if (isCall(v) && !builtinObject && !calls.count(v)) return false;
                for (BVNodeId a : ctx.uf_args(v)) stk.push_back(a);
            } else if (n.op != BVOp::Var && n.op != BVOp::Const) {
                stk.push_back(n.a);
                stk.push_back(n.b);
                stk.push_back(n.c);
            }
        }
        return true;
    };
    if (!accounted(oldW, oldStart, oldOut) || !accounted(newW, newStart, newOut)) return false;
    auto name = [&](BVNodeId c) { return callName(c); };
    for (size_t i = 0;; ++i) {
        if (i == oc.size() || i == nc.size()) {
            if (oc.size() == nc.size()) return false;
            out = i == oc.size() ? "new calls " + name(nc[i]) + " where old makes no more calls outside the module"
                                 : "old calls " + name(oc[i]) + " where new makes no more calls outside the module";
            return true;
        }
        if (name(oc[i]) != name(nc[i])) {
            out = "old calls " + name(oc[i]) + " where new calls " + name(nc[i]);
            return true;
        }
        const auto& oa = ctx.uf_args(oc[i]);
        const auto& na = ctx.uf_args(nc[i]);
        if (oa.size() != na.size()) return false;
        for (size_t k = 1; k < oa.size(); ++k) {
            if (oa[k] == na[k]) continue;
            // (A key holds what the call may reach, not only what it is
            // given: keys that differ do not show it is given different
            // values, so the calls up to here must be the same.)
            if (tainted[oa[k]] || tainted[na[k]] || vals[oa[k]] != vals[na[k]]) return false;
        }
    }
}

// Where a comparison of one pair gathers the functions whose values reach
// what it compares (FunctionEquivResult::functionValues).
thread_local std::set<uint32_t>* t_functionValues = nullptr;

void collectFunctionValues(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root,
                           std::set<uint32_t>& out) {
    if (root == 0 || root >= ctx.nodes().size()) return;
    std::vector<brass::verify::BVNodeId> cone;
    std::vector<uint32_t> vars;
    ctx.compute_cone(root, cone, vars);
    for (brass::verify::BVNodeId id : cone) {
        const brass::verify::BVNode& n = ctx.nodes()[id];
        if (n.op == brass::verify::BVOp::Const && (n.imm >> 48) == 0x00F0u) {
            out.insert(static_cast<uint32_t>(n.imm & 0xFFFFFFFFu));
        }
    }
}

struct RunObjects {
    std::set<std::string> receivers;
    std::set<std::string> written;
    std::set<std::string> strings;   // receivers that are strings (values, not objects)
    std::set<std::pair<std::string, std::string>> compared;   // identities compared with ===
};

bool sameFunctionDeep(const il::Module& modA, uint32_t ai, const il::Module& modB, uint32_t bi,
                      std::set<std::pair<uint32_t, uint32_t>>& assumed);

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

FunctionEquivResult compareIlFunctionPairRoots(const il::Module& oldMod,
                                               const il::Function& oldFn,
                                               const il::Module& newMod,
                                               const il::Function& newFn,
                                               bool strictJs32Bitwise,
                                               int32_t domainMin,
                                               int32_t domainMax,
                                               const Aliasing* al,
                                               RunObjects* objs,
                                               bool intArgsOverDoubles = false,
                                               // Parameters that may also be undefined or null.
                                               const std::vector<bool>* kindedParams = nullptr) {
    const std::vector<std::string>* argRootPaths = al ? &al->argRoot : nullptr;
    using brass::verify::BVContext;
    using brass::verify::BVNodeId;
    using brass::verify::BVOp;
    using brass::verify::SolveOutcome;

    FunctionEquivResult res;
    res.name = !oldFn.displayName.empty() ? oldFn.displayName : oldFn.name;

    uint32_t oldParams = static_cast<uint32_t>(oldFn.callerParamCount());
    uint32_t newParams = static_cast<uint32_t>(newFn.callerParamCount());
    uint32_t numParams = std::max(oldParams, newParams);

    for (uint32_t i = 0; i < numParams; ++i) {
        std::string pname;
        if (i < oldParams && (oldFn.firstSourceParam() + i) < oldFn.params.size()) {
            pname = oldFn.params[oldFn.firstSourceParam() + i].name;
        } else if (i < newParams && (newFn.firstSourceParam() + i) < newFn.params.size()) {
            pname = newFn.params[newFn.firstSourceParam() + i].name;
        }
        if (pname.empty()) pname = "arg_" + std::to_string(i);
        res.paramNames.push_back(pname);
    }

    // intArgsOverDoubles: integer arguments (in the domain) computed with as
    // doubles, as JS does, where an integer result could pass 2^53.
    const bool floatMode = intArgsOverDoubles ||
                           ((domainMin == INT32_MIN && domainMax == INT32_MAX) &&
                            (functionRequiresFloatMode(oldMod, oldFn) || functionRequiresFloatMode(newMod, newFn)));
    res.floatValues = floatMode;

    BVContext ctx;
    std::vector<BVNodeId> argNodes;
    std::vector<BVNodeId> argInts;  // intArgsOverDoubles: each argument's integer
    argNodes.reserve(numParams);
    for (uint32_t i = 0; i < numParams; ++i) {
        if (intArgsOverDoubles) {
            BVNodeId asInt = ctx.make_sext(ctx.make_var("arg_" + std::to_string(i), 32), 32);
            argInts.push_back(asInt);
            argNodes.push_back(ctx.make_unary(BVOp::SiToFp, asInt, 64));
        } else if (floatMode) {
            argNodes.push_back(ctx.make_var("arg_" + std::to_string(i), 64, true));
        } else {
            BVNodeId raw32 = ctx.make_var("arg_" + std::to_string(i), 32);
            argNodes.push_back(ctx.make_sext(raw32, 32));
        }
    }
    // A parameter that may be undefined or null has a kind of its own, the
    // variables after the arguments' (the fields' come after them): null's
    // value is 0, as arithmetic takes it, and undefined's NaN over doubles.
    // As integers undefined's value is any int32, so only a counterexample
    // the replay (given undefined) confirms is taken from such a run.
    const std::vector<BVNodeId> argValueNodes = argNodes;
    std::vector<BVNodeId> argKindNodes;
    std::vector<size_t> kindVarOf(numParams, SIZE_MAX);
    BVNodeId kindsAllowed = 0;
    if (kindedParams) {
        argKindNodes.assign(numParams, ctx.make_const(kKindNumber, kKindWidth));
        for (uint32_t i = 0; i < numParams && i < kindedParams->size(); ++i) {
            if (!(*kindedParams)[i]) continue;
            kindVarOf[i] = ctx.vars().size();
            const BVNodeId k = ctx.make_var("kind_" + std::to_string(i), kKindWidth);
            argKindNodes[i] = k;
            const BVNodeId notBool = ctx.make_binary(BVOp::Ne, k, ctx.make_const(kKindBool, kKindWidth), 1);
            kindsAllowed = kindsAllowed == 0 ? notBool : ctx.make_binary(BVOp::And, kindsAllowed, notBool, 1);
            const BVNodeId isNull = ctx.make_binary(BVOp::Eq, k, ctx.make_const(kKindNull, kKindWidth), 1);
            BVNodeId v = ctx.make_ite(isNull, ctx.make_const(0, 64), argNodes[i]);   // +0 either way
            if (floatMode) {
                const BVNodeId isUndef = ctx.make_binary(BVOp::Eq, k, ctx.make_const(kKindNullish, kKindWidth), 1);
                v = ctx.make_ite(isUndef, ctx.make_const(0x7FF8000000000000ULL, 64), v);
            }
            argNodes[i] = v;
        }
    }
    const size_t heapBase = ctx.vars().size();

    SymbolicHeapTable heapTable(ctx, floatMode);
    heapTable.setDomainBounds(domainMin, domainMax);
    heapTable.setAllowUfCalls(true);
    heapTable.setOpaqueCalls(true);
    heapTable.addModuleNames(oldMod);
    heapTable.addModuleNames(newMod);
    heapTable.setPreferStringSeq(functionUsesStringOps(oldMod, oldFn) || functionUsesStringOps(newMod, newFn));
    {
        std::set<std::string> keys;
        nullTestedFieldKeys(oldMod, keys);
        nullTestedFieldKeys(newMod, keys);
        heapTable.setNullTestedKeys(std::move(keys));
    }
    // A parameter that is one object with others has that object's token as
    // its value (so === sees them as one); it is not an int32 of the domain.
    std::vector<bool> argIsObject(numParams, false);
    if (al) {
        for (uint32_t i = 0; i < numParams && i < al->argToken.size(); ++i) {
            if (al->argToken[i].empty()) continue;
            argNodes[i] = heapTable.getObjectToken(al->argToken[i]);
            argIsObject[i] = true;
        }
    }
    const std::map<std::string, std::string>* seeds = al ? &al->seeds : nullptr;
    BVNodeId oldRetNode = 0;
    BVNodeId newRetNode = 0;
    BVNodeId oldThrewNode = 0;
    BVNodeId newThrewNode = 0;
    BVNodeId oldExceededNode = 0;
    BVNodeId newExceededNode = 0;
    ProofBounds oldBounds;
    ProofBounds newBounds;
    std::string oldReason;
    std::string newReason;
    SymbolicHeapState oldFinalHeap;
    SymbolicHeapState newFinalHeap;
    bool oldHitUnroll = false;
    bool newHitUnroll = false;

    BVNodeId oldKind = 0;
    BVNodeId newKind = 0;
    BVNodeId oldUndefUse = 0;
    BVNodeId newUndefUse = 0;
    bool oldOk = false;
    bool newOk = false;
    // Each run reads the roots it learns are strings or arrays as such; one
    // learned in the new run that the old did not know is read again in
    // both, so the versions are read alike.
    for (int pass = 0; pass < 3; ++pass) {
        const size_t known = heapTable.learnedRoots();
        oldReason.clear();
        newReason.clear();
        oldOk = evalIlFunctionSymbolic(ctx, oldMod, oldFn, argNodes, strictJs32Bitwise,
                                       &oldRetNode, &oldReason, &heapTable, &oldFinalHeap,
                                       &oldHitUnroll, &oldThrewNode, &oldExceededNode, &oldBounds,
                                       &oldKind, argRootPaths, seeds, kindedParams ? &argKindNodes : nullptr,
                                       &oldUndefUse);
        newOk = evalIlFunctionSymbolic(ctx, newMod, newFn, argNodes, strictJs32Bitwise,
                                       &newRetNode, &newReason, &heapTable, &newFinalHeap,
                                       &newHitUnroll, &newThrewNode, &newExceededNode, &newBounds,
                                       &newKind, argRootPaths, seeds, kindedParams ? &argKindNodes : nullptr,
                                       &newUndefUse);
        if (!oldOk || !newOk || heapTable.learnedRoots() == known) break;
    }
    if (t_functionValues) {
        for (BVNodeId r : {oldRetNode, newRetNode, oldFinalHeap.world, newFinalHeap.world}) {
            collectFunctionValues(ctx, r, *t_functionValues);
        }
        for (const SymbolicHeapState* h : {&oldFinalHeap, &newFinalHeap}) {
            // What the function left (a throw's too: leftHeap), not what
            // module init put there and it left alone.
            for (const auto& [key, v] : h->writes) {
                if (h->initWrites) {
                    auto it = h->initWrites->find(key);
                    if (it != h->initWrites->end() && it->second == v) continue;
                }
                collectFunctionValues(ctx, v, *t_functionValues);
            }
        }
    }
    if (objs) {
        objs->receivers = heapTable.receivers();
        objs->written = heapTable.written();
        objs->compared = heapTable.compared();
        // Every write either version leaves (a builtin's too: push, fill)
        // is to a field of an object it used.
        for (const SymbolicHeapState* h : {&oldFinalHeap, &newFinalHeap}) {
            for (const auto& [key, v] : h->writes) {
                (void)v;
                const size_t dot = key.rfind('.');
                if (dot == std::string::npos || dot == 0) continue;
                // A field that holds another object is that object (its
                // copied keys are reached through the alias).
                const std::string obj = h->resolveObjPath(key.substr(0, dot));
                objs->written.insert(obj);
                objs->receivers.insert(obj);
            }
        }
        for (const std::string& r : objs->receivers) {
            if (heapTable.isStringRoot(r) || oldFinalHeap.isStringPath(r) || newFinalHeap.isStringPath(r)) {
                objs->strings.insert(r);
            }
        }
    }

    // An integer that may pass 2^53 is no longer exact as an int64: compare
    // over doubles instead, with the arguments still integers in the domain.
    // Not where a string made may reach a `+` not typed a number: an encoding
    // of one there unmarked would be a double, and a large one absorbs what
    // is added (stringsMayMeetPlus).
    if (!floatMode && ((!oldOk && oldReason.find("2^53") != std::string::npos) ||
                       (!newOk && newReason.find("2^53") != std::string::npos)) &&
        !stringsMayMeetPlus(oldMod, oldFn) && !stringsMayMeetPlus(newMod, newFn)) {
        FunctionEquivResult r = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                           domainMin, domainMax, al, objs, true, kindedParams);
        if (r.status == EquivStatus::Equivalent || r.status == EquivStatus::Bounded) {
            r.detail += " (computed as doubles, as JS does: past 2^53 an integer is rounded)";
        }
        return r;
    }
    // Module init stopped on a number only a double holds (a fraction): what
    // it left is each version's own over integers. Compared as doubles, with
    // the arguments still integers in the domain, as the 2^53 retry is.
    if (!floatMode && heapTable.initNeedsFloat() && !stringsMayMeetPlus(oldMod, oldFn) &&
        !stringsMayMeetPlus(newMod, newFn)) {
        FunctionEquivResult r = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                           domainMin, domainMax, al, objs, true, kindedParams);
        if (r.status == EquivStatus::Equivalent || r.status == EquivStatus::Bounded ||
            r.status == EquivStatus::Counterexample) {
            if (r.status != EquivStatus::Counterexample)
                r.detail += " (computed as doubles: module init holds fractions)";
            return r;
        }
    }
    const bool aliased = al != nullptr && al->grouped;
    if (!oldOk || !newOk || oldHitUnroll || newHitUnroll) {
        // The inductive proof has no aliasing of its own: only the unaliased run takes it.
        auto indRes = (aliased || kindedParams) ? FunctionEquivResult{}
                              : compareIlLoopFunctionPairInductive(
                                    oldMod, oldFn, newMod, newFn, strictJs32Bitwise, domainMin, domainMax);
        if (indRes.status != EquivStatus::Unknown) {
            return indRes;
        }
        if (!oldOk) {
            res.status = EquivStatus::Unknown;
            res.detail = "old function not symbolically decidable: " + oldReason;
            return res;
        }
        if (!newOk) {
            res.status = EquivStatus::Unknown;
            res.detail = "new function not symbolically decidable: " + newReason;
            return res;
        }
    }

    ProofBounds combinedBounds;
    combinedBounds.maxLoopIterations = std::max(oldBounds.maxLoopIterations, newBounds.maxLoopIterations);
    if (oldBounds.maxLoopIterations > 0 && newBounds.maxLoopIterations > 0) {
        combinedBounds.maxLoopIterations = std::min(oldBounds.maxLoopIterations, newBounds.maxLoopIterations);
    }
    combinedBounds.maxArrayLength = std::max(oldBounds.maxArrayLength, newBounds.maxArrayLength);
    combinedBounds.maxStringLength = std::max(oldBounds.maxStringLength, newBounds.maxStringLength);
    // Calls made over a world module init built from the bounded model,
    // where the inits differ (SymbolicHeapTable::noteInitWorldRead).
    if (heapTable.initWorldRead() && !sameModuleInit(oldMod, newMod)) {
        heapTable.setBoundedUsed(heapTable.usedBoundedArrayLen() || heapTable.initBoundedArr(),
                                 heapTable.usedBoundedStringLen() || heapTable.initBoundedStr());
    }
    if (heapTable.usedBoundedArrayLen() && combinedBounds.maxArrayLength == 0) {
        combinedBounds.maxArrayLength = static_cast<uint32_t>(kMaxBoundedSeqLen);
    }
    if (heapTable.usedBoundedStringLen() && combinedBounds.maxStringLength == 0) {
        combinedBounds.maxStringLength = static_cast<uint32_t>(kMaxBoundedSeqLen);
    }
    if ((oldHitUnroll || newHitUnroll) && combinedBounds.maxLoopIterations == 0) {
        combinedBounds.maxLoopIterations = 8;
    }
    const bool isBounded = oldHitUnroll || newHitUnroll || combinedBounds.hasBounds();

    BVNodeId zero1 = ctx.make_const(0, 1);
    BVNodeId oExc = (oldExceededNode != 0) ? oldExceededNode : zero1;
    BVNodeId nExc = (newExceededNode != 0) ? newExceededNode : zero1;
    BVNodeId neitherExceeded = ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::Or, oExc, nExc));

    auto applyDomainConstraints = [&](BVNodeId cond) {
        if (kindsAllowed != 0) cond = ctx.make_binary(BVOp::And, cond, kindsAllowed, 1);
        BVNodeId seqCond = heapTable.buildBoundedSeqConstraintCond();
        if (seqCond != 0) {
            cond = ctx.make_binary(BVOp::And, cond, seqCond);
        }
        if (domainMin > INT32_MIN || domainMax < INT32_MAX) {
            BVNodeId minNode = ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMin)), 64);
            BVNodeId maxNode = ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMax)), 64);
            auto constrainNode = [&](BVNodeId n) {
                if (domainMin > INT32_MIN) {
                    cond = ctx.make_binary(BVOp::And, cond, ctx.make_binary(BVOp::Sge, n, minNode));
                }
                if (domainMax < INT32_MAX) {
                    cond = ctx.make_binary(BVOp::And, cond, ctx.make_binary(BVOp::Sle, n, maxNode));
                }
            };
            for (size_t i = 0; i < argNodes.size(); ++i) {
                if (argIsObject[i]) continue;
                constrainNode(intArgsOverDoubles ? argInts[i] : argValueNodes[i]);
            }
            // Over doubles a field is any double; as integers, one in the domain.
            if (!floatMode) {
                for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                    const std::string& vp = heapTable.varPaths()[i];
                    if (heapTable.isBoundedLenPath(vp) || heapTable.isCharCodePath(vp)) continue;
                    constrainNode(heapTable.varNodes()[i]);
                }
                for (BVNodeId v : heapTable.havocValues()) constrainNode(v);
            }
        }
        return cond;
    };
    // An argument's value in a model: an int32, a double's bits, or (over
    // doubles with integer arguments) the bits of that integer as a double.
    auto argOfModel = [&](const std::vector<uint64_t>& model, size_t i) -> int64_t {
        if (intArgsOverDoubles) {
            const double d = static_cast<double>(static_cast<int32_t>(model[i]));
            int64_t bits = 0;
            std::memcpy(&bits, &d, sizeof bits);
            return bits;
        }
        return floatMode ? static_cast<int64_t>(model[i]) : static_cast<int64_t>(static_cast<int32_t>(model[i]));
    };

    // Each parameter's kind in a model (empty when none has one).
    auto kindsOfModel = [&](const std::vector<uint64_t>& model) {
        std::vector<uint8_t> kinds;
        if (heapBase == numParams) return kinds;
        kinds.assign(numParams, 0);
        for (uint32_t i = 0; i < numParams; ++i) {
            if (kindVarOf[i] != SIZE_MAX && kindVarOf[i] < model.size()) {
                kinds[i] = static_cast<uint8_t>(model[kindVarOf[i]]);
            }
        }
        return kinds;
    };

    // A proof that rests on calls outside the module says so.
    std::string callsNote;
    if (!heapTable.opaqueCallNames().empty()) {
        callsNote = " (calls outside the module, taken to act the same in both and not to call back into it:";
        for (const std::string& n : heapTable.opaqueCallNames()) callsNote += " " + n;
        callsNote += ")";
    }
    auto finalizeNoCounterexample = [&](std::string unbDetail) -> FunctionEquivResult {
        // As integers an undefined parameter's bits are any int32: a proof
        // holds only where none is used for its value (NaN in JS).
        BVNodeId undefUse = oldUndefUse == 0 ? newUndefUse
                          : newUndefUse == 0 ? oldUndefUse : ctx.make_binary(BVOp::Or, oldUndefUse, newUndefUse, 1);
        if (kindedParams && !floatMode && undefUse != 0 &&
            solveDeep(ctx, applyDomainConstraints(undefUse)).status != SolveOutcome::Unsat) {
            res.status = EquivStatus::Unknown;
            res.detail = "an undefined parameter may be used for its value (NaN in JS)";
            return res;
        }
        unbDetail += callsNote;
        if (!isBounded) {
            res.status = EquivStatus::Equivalent;
            res.detail = std::move(unbDetail);
            return res;
        }
        if (oExc != nExc) {
            BVNodeId excDiff = applyDomainConstraints(ctx.make_binary(BVOp::Ne, oExc, nExc));
            SolveOutcome excSat = solveDeep(ctx, excDiff);
            if (excSat.status == SolveOutcome::Sat) {
                const size_t totalVars = heapBase + heapTable.varNodes().size();
                std::vector<uint64_t> candModel = excSat.model;
                if (candModel.size() < totalVars) candModel.resize(totalVars, 0);
                if (intArgsOverDoubles || heapBase != numParams) {
                    // Integer arguments and double fields, or kinds: neither search fits.
                } else if (floatMode) {
                    minimizeFloatCounterexampleModel(ctx, excDiff, totalVars, candModel);
                } else {
                    minimizeCounterexampleModel(ctx, excDiff, totalVars, domainMin, domainMax, candModel);
                }
                std::vector<std::string> candNames = res.paramNames;
                std::vector<int64_t> candArgs(numParams, 0);
                for (uint32_t i = 0; i < numParams; ++i) candArgs[i] = argOfModel(candModel, i);
                for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                    candNames.push_back(heapTable.varPaths()[i]);
                    candArgs.push_back(floatMode ? static_cast<int64_t>(candModel[heapBase + i])
                                                 : static_cast<int64_t>(static_cast<int32_t>(candModel[heapBase + i])));
                }
                const std::vector<uint8_t> candKinds = kindsOfModel(candModel);
                InterpResult oRun = runIlFunctionConcrete(oldMod, oldFn, candNames, candArgs, 50000, floatMode,
                                                          nullptr, nullptr, &candKinds);
                InterpResult nRun = runIlFunctionConcrete(newMod, newFn, candNames, candArgs, 50000, floatMode,
                                                          nullptr, nullptr, &candKinds);
                int64_t oVal = 0, nVal = 0;
                if (oRun.completed && nRun.completed && concreteResultsDiverge(oRun, nRun, &oVal, &nVal)) {
                    res.status = EquivStatus::Counterexample;
                    res.paramNames = std::move(candNames);
                    res.counterexampleArgs = std::move(candArgs);
                    res.argKinds = candKinds;
                    res.oldReturnValue = oVal;
                    res.newReturnValue = nVal;
                    res.oldThrows = oRun.threw;
                    res.newThrows = nRun.threw;
                    res.detail = "counterexample found where loop trip count or return value diverges";
                    return res;
                }
            }
        }
        BVNodeId inBoundsCond = applyDomainConstraints(neitherExceeded);
        if (solveDeep(ctx, inBoundsCond).status != SolveOutcome::Sat) {
            res.status = EquivStatus::Unknown;
            res.detail = "loop minimum trip count exceeds bounded unroll limit";
            return res;
        }
        res.status = EquivStatus::Bounded;
        res.bounds = combinedBounds;
        res.detail = "proven equivalent for all inputs up to stated bounds" + callsNote;
        return res;
    };

    std::vector<std::string> checkedHeapPaths;
    BVNodeId heapMismatch = SymbolicHeapState::buildHeapMismatchCond(
        heapTable, oldFinalHeap, newFinalHeap, &checkedHeapPaths);
    // The calls outside the module made, and what they did, are the same.
    // (Where a version made none, on a path, it is where it began, which
    // module init's calls decide: the same "began" in both, there. Inside a
    // call's key it is what that call saw, and stays.)
    auto fromStart = [&](auto& self, BVNodeId w, BVNodeId start, int depth) -> BVNodeId {
        if (w == 0 || w == start) return heapTable.worldStart();
        if (depth > 32 || w >= ctx.nodes().size()) return w;
        const auto nd = ctx.nodes()[w];
        if (nd.op != BVOp::Ite) return w;
        return ctx.make_ite(nd.a, self(self, nd.b, start, depth + 1), self(self, nd.c, start, depth + 1));
    };
    const BVNodeId oldW = fromStart(fromStart, oldFinalHeap.world, oldFinalHeap.startWorld, 0);
    const BVNodeId newW = fromStart(fromStart, newFinalHeap.world, newFinalHeap.startWorld, 0);
    if (oldW != newW) {
        BVNodeId ow = oldW;
        BVNodeId nw = newW;
        BVNodeId worldDiff = ctx.make_binary(BVOp::Ne, ow, nw, 1);
        heapMismatch = heapMismatch == 0 ? worldDiff : ctx.make_binary(BVOp::Or, heapMismatch, worldDiff);
    }
    // An object the module made is told apart from the others by how its
    // init holds it; where the versions' inits differ in that, a write to
    // one may be to a different object in each.
    if (heapTable.moduleObjectsDiffer()) {
        for (const auto* h : {&oldFinalHeap, &newFinalHeap}) {
            for (const auto& [p, v] : h->writes) {
                // (Not one it left as init or a call outside left it: no
                // store of its own, whichever object that is.)
                // (Nor a character of a string: a string is a value, never
                // stored into.)
                const std::string strBase = p.substr(0, p.rfind('.') == std::string::npos ? p.size() : p.rfind('.'));
                if (h->isStringPath(strBase) || heapTable.isStringRoot(strBase)) continue;
                if (heapTable.isModuleObjectPath(p) && !h->leftAsFound.count(p)) {
                    res.status = EquivStatus::Unknown;
                    res.detail = "writes an object the module made, which the versions make differently";
                    return res;
                }
            }
        }
    }

    if (oldRetNode == newRetNode && oldKind == newKind && heapMismatch == 0 &&
        oldThrewNode == newThrewNode) {
        return finalizeNoCounterexample("proven equivalent by structural BV hash-consing");
    }

    BVNodeId valMismatch = 0;
    if (oldRetNode != newRetNode) {
        if (floatMode) {
            BVNodeId oldNaN = ctx.make_binary(BVOp::FNe, oldRetNode, oldRetNode, 1);
            BVNodeId newNaN = ctx.make_binary(BVOp::FNe, newRetNode, newRetNode, 1);
            BVNodeId bothNaN = ctx.make_binary(BVOp::And, oldNaN, newNaN, 1);
            BVNodeId bitEq = ctx.make_binary(BVOp::Eq, oldRetNode, newRetNode, 1);
            valMismatch = ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::Or, bothNaN, bitEq, 1), 1);
        } else {
            valMismatch = ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::Eq, oldRetNode, newRetNode));
        }
    }
    // `true`, `1` and `undefined` / `0` share bit-vectors; results of
    // different kinds differ in JS (`===`, typeof) all the same.
    if (oldKind != newKind) {
        BVNodeId kindMismatch = ctx.make_binary(BVOp::Ne, oldKind, newKind, 1);
        valMismatch = (valMismatch == 0) ? kindMismatch : ctx.make_binary(BVOp::Or, valMismatch, kindMismatch, 1);
    }
    if (heapMismatch != 0) {
        valMismatch = (valMismatch == 0) ? heapMismatch : ctx.make_binary(BVOp::Or, valMismatch, heapMismatch);
    }

    BVNodeId threwDiff = (oldThrewNode != newThrewNode)
                             ? ctx.make_binary(BVOp::Ne, oldThrewNode, newThrewNode) : 0;
    BVNodeId neitherThrew = ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::Or, oldThrewNode, newThrewNode));
    BVNodeId badCond = (valMismatch != 0) ? ctx.make_binary(BVOp::And, neitherThrew, valMismatch) : 0;
    // Both threw: what they wrote, and the calls outside they made, before
    // the throw still differ (what is thrown is not compared).
    if (heapMismatch != 0) {
        BVNodeId bothThrew = ctx.make_binary(BVOp::And, oldThrewNode, newThrewNode);
        BVNodeId thrownDiff = ctx.make_binary(BVOp::And, bothThrew, heapMismatch);
        badCond = (badCond == 0) ? thrownDiff : ctx.make_binary(BVOp::Or, badCond, thrownDiff);
    }
    if (threwDiff != 0) {
        badCond = (badCond == 0) ? threwDiff : ctx.make_binary(BVOp::Or, threwDiff, badCond);
    }
    if (isBounded) {
        badCond = ctx.make_binary(BVOp::And, badCond, neitherExceeded);
    }

    BVNodeId aliasCongruence = heapTable.buildAliasCongruenceCond();
    if (aliasCongruence != 0) {
        badCond = ctx.make_binary(BVOp::And, badCond, aliasCongruence);
    }
    badCond = applyDomainConstraints(badCond);

    {
        // A comparison too large to decide (a call outside in a loop leaves
        // every field it can reach unknown, each a term of all before it):
        // no answer, rather than minutes of theory lowering, or a stack
        // its recursion runs out of.
        std::vector<BVNodeId> coneNodes;
        std::vector<uint32_t> coneVars;
        ctx.compute_cone(badCond, coneNodes, coneVars);
        if (coneNodes.size() > kMaxSolveCone) {
            res.status = EquivStatus::Unknown;
            res.detail = "not proven: the comparison is too large to decide (" + std::to_string(coneNodes.size()) +
                         " terms)" + callsNote;
            return res;
        }
    }
    SolveOutcome satRes = solveDeep(ctx, badCond);

    if (satRes.status == SolveOutcome::Unsat) {
        return finalizeNoCounterexample(
            "proven equivalent across all symbolic inputs and post-states via CDCL bit-blasting");
    }

    if (satRes.status == SolveOutcome::Sat) {
        // What a version's run gave: its result, and what it changed in the
        // heap (not a field module init left, which holds init's calls).
        auto ownResults = [&](const SymbolicHeapState& h, std::vector<BVNodeId> o) {
            for (const auto& [key, v] : h.writes) {
                if (h.initWrites) {
                    auto it = h.initWrites->find(key);
                    if (it != h.initWrites->end() && it->second == v) continue;
                }
                o.push_back(v);
            }
            return o;
        };
        // Looking for a counterexample with parameters that may be undefined
        // or null, the replay decides typeof tests of them.
        const bool replayDecides = kindedParams && callsNote.empty() && coneUnknownsAreTypeofTests(ctx, badCond);
        if (!replayDecides && brass::verify::cone_has_arrays_or_uf(ctx, badCond)) {
            std::string differ;
            if (!callsNote.empty() && oldW != newW &&
                callsDivergeUnder(ctx, oldW, newW, heapTable.worldStart(), oldFinalHeap.startWorld,
                                  newFinalHeap.startWorld, {oldExceededNode, newExceededNode},
                                  {oldThrewNode, newThrewNode},
                                  ownResults(oldFinalHeap, {oldRetNode, oldKind, oldThrewNode}),
                                  ownResults(newFinalHeap, {newRetNode, newKind, newThrewNode}),
                                  satRes.model, differ)) {
                std::vector<uint64_t> m = satRes.model;
                const size_t totalVars = heapBase + heapTable.varNodes().size();
                if (m.size() < totalVars) m.resize(totalVars, 0);
                res.status = EquivStatus::Counterexample;
                res.callsDiffer = differ;
                res.detail = "the versions make different calls outside the module: " + differ;
                res.counterexampleArgs.resize(numParams, 0);
                for (uint32_t i = 0; i < numParams; ++i) res.counterexampleArgs[i] = argOfModel(m, i);
                res.argKinds = kindsOfModel(m);
                // The fields that decided the way taken (`this.id = 0`).
                for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                    res.paramNames.push_back(heapTable.varPaths()[i]);
                    res.counterexampleArgs.push_back(
                        floatMode ? static_cast<int64_t>(m[heapBase + i])
                                  : static_cast<int64_t>(static_cast<int32_t>(m[heapBase + i])));
                }
                return res;
            }
            res.status = EquivStatus::Unknown;
            res.detail = callsNote.empty()
                             ? (coneHasUf(ctx, badCond, "isstr")
                                    ? "not proven: where a value given to the function is a string it is compared "
                                      "with, the versions may differ (its strings are not modelled)"
                                    : "unproven under abstract array/UF theory")
                             : "not proven: the versions may differ in, or through, their calls outside the module" +
                                   callsNote.substr(callsNote.find(':'), callsNote.size() - 1 - callsNote.find(':'));
            return res;
        }
        res.status = EquivStatus::Counterexample;
        const size_t totalVars = heapBase + heapTable.varNodes().size();
        std::vector<uint64_t> bestModel = satRes.model;
        if (bestModel.size() < totalVars) bestModel.resize(totalVars, 0);
        if (intArgsOverDoubles || heapBase != numParams) {
            // Integer arguments and double fields, or kinds: neither search fits.
        } else if (floatMode) {
            minimizeFloatCounterexampleModel(ctx, badCond, totalVars, bestModel);
        } else {
            minimizeCounterexampleModel(ctx, badCond, totalVars, domainMin, domainMax, bestModel);
            for (size_t i = 0; i < totalVars; ++i) {
                int32_t signed32 = static_cast<int32_t>(static_cast<uint32_t>(bestModel[i]));
                bestModel[i] = static_cast<uint64_t>(static_cast<uint32_t>(signed32));
            }
        }
        res.counterexampleArgs.resize(numParams, 0);
        for (uint32_t i = 0; i < numParams; ++i) res.counterexampleArgs[i] = argOfModel(bestModel, i);
        res.argKinds = kindsOfModel(bestModel);
        if (!heapTable.varNodes().empty()) {
            for (size_t i = 0; i < heapTable.varNodes().size(); ++i) {
                res.paramNames.push_back(heapTable.varPaths()[i]);
                res.counterexampleArgs.push_back(
                    floatMode ? static_cast<int64_t>(bestModel[heapBase + i])
                              : static_cast<int64_t>(static_cast<int32_t>(bestModel[heapBase + i])));
            }
        }
        int64_t oldRet = static_cast<int64_t>(ctx.eval_concrete(oldRetNode, bestModel));
        int64_t newRet = static_cast<int64_t>(ctx.eval_concrete(newRetNode, bestModel));
        if (oldRet == newRet && !checkedHeapPaths.empty()) {
            for (const std::string& p : checkedHeapPaths) {
                int64_t ov = static_cast<int64_t>(
                    ctx.eval_concrete(oldFinalHeap.getFinalValue(heapTable, p), bestModel));
                int64_t nv = static_cast<int64_t>(
                    ctx.eval_concrete(newFinalHeap.getFinalValue(heapTable, p), bestModel));
                if (ov != nv) {
                    oldRet = ov;
                    newRet = nv;
                    res.detail = "counterexample found where post-state property `" + p + "` diverges";
                    break;
                }
            }
        }
        res.oldReturnValue = oldRet;
        res.newReturnValue = newRet;
        res.oldThrows = (ctx.eval_concrete(oldThrewNode, bestModel) != 0);
        res.newThrows = (ctx.eval_concrete(newThrewNode, bestModel) != 0);
        if (res.detail.empty() && oldKind != newKind) {
            uint64_t ok = ctx.eval_concrete(oldKind, bestModel);
            uint64_t nk = ctx.eval_concrete(newKind, bestModel);
            auto kindName = [](uint64_t k) {
                return k == kKindBool ? "a boolean" : k == kKindNullish ? "undefined" : k == kKindNull ? "null" : "a number";
            };
            if (ok != nk) {
                res.detail = std::string("counterexample found where the old function returns ") + kindName(ok) +
                             " and the new one " + kindName(nk);
            }
        }
        if (res.detail.empty()) {
            res.detail = "counterexample found where old and new return values diverge";
        }
        verifyCounterexampleWithReplay(oldMod, oldFn, newMod, newFn, res, floatMode, argRootPaths, seeds);
        return res;
    }

    res.status = EquivStatus::Unknown;
    res.detail = "solver returned UNKNOWN (unsupported non-linear op or resource bound)";
    return res;
}

// Heap paths: "this", "arg_<i>", and fields under them ("this.p.q").
size_t pathDepth(const std::string& p) { return static_cast<size_t>(std::count(p.begin(), p.end(), '.')); }
std::string pathParent(const std::string& p) {
    const size_t d = p.rfind('.');
    return d == std::string::npos ? std::string() : p.substr(0, d);
}
std::string pathKey(const std::string& p) {
    const size_t d = p.rfind('.');
    return d == std::string::npos ? p : p.substr(d + 1);
}
// A path whose object the caller gives: under the receiver or a parameter
// (not a local object, a module object or a computed element).
bool isInputObjectPath(const std::string& p) {
    if (p.find('[') != std::string::npos || p.find('@') != std::string::npos) return false;
    const std::string root = p.substr(0, p.find('.'));
    if (root == "this") return true;
    if (root.size() <= 4 || root.compare(0, 4, "arg_") != 0) return false;
    return std::all_of(root.begin() + 4, root.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// Whether the only unknown functions under `root` are typeof tests of what a
// value given to the function is (no arrays, no calls outside the module):
// a replay, which knows what each argument is, decides those.
bool coneHasUf(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root, std::string_view name) {
    if (root == 0 || root >= ctx.nodes().size()) return false;
    std::vector<brass::verify::BVNodeId> cone;
    std::vector<uint32_t> vars;
    ctx.compute_cone(root, cone, vars);
    for (brass::verify::BVNodeId id : cone) {
        const brass::verify::BVNode& n = ctx.nodes()[id];
        if (n.op == brass::verify::BVOp::UF && ctx.uf_symbol_name(n.imm) == name) return true;
    }
    return false;
}

bool coneUnknownsAreTypeofTests(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root) {
    using brass::verify::BVOp;
    const auto& nodes = ctx.nodes();
    if (root >= nodes.size()) return true;
    std::vector<uint8_t> vis(nodes.size(), 0);
    std::vector<brass::verify::BVNodeId> stk = {root};
    vis[root] = 1;
    while (!stk.empty()) {
        const auto u = stk.back();
        stk.pop_back();
        const auto& n = nodes[u];
        if (n.op == BVOp::ArrayVar || n.op == BVOp::Select || n.op == BVOp::Store) return false;
        if (n.op == BVOp::UF) {
            const std::string_view sym = ctx.uf_symbol_name(n.imm);
            if (sym != "typeof" && sym != "typeof:object") return false;
            continue;   // its arguments are constants: where the value came from, the tag
        }
        for (auto ch : {n.a, n.b, n.c}) {
            if (ch < nodes.size() && !vis[ch]) { vis[ch] = 1; stk.push_back(ch); }
        }
    }
    return true;
}

// The parameters a function tests for undefined or null: `p == null`,
// `p === undefined`, `p ?? d`, `typeof p` (a default value is the first).
void markKindTestedParams(const il::Function& fn, std::vector<bool>& out) {
    const il::ValueId first = static_cast<il::ValueId>(fn.firstSourceParam());
    const size_t count = fn.callerParamCount();
    std::unordered_map<il::ValueId, il::Op> defOp;
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk.instructions) {
            if (inst.result != il::kNoValue) defOp[inst.result] = inst.op;
        }
    }
    auto paramOf = [&](il::ValueId v) -> int64_t {
        return (v >= first && v < first + count) ? static_cast<int64_t>(v - first) : -1;
    };
    auto isNullConst = [&](il::ValueId v) {
        auto it = defOp.find(v);
        return it != defOp.end() && (it->second == il::Op::ConstUndefined || it->second == il::Op::ConstNull);
    };
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk.instructions) {
            if (inst.operands.empty()) continue;
            int64_t p = -1;
            switch (inst.op) {
                case il::Op::IsNullish:
                case il::Op::TypeOf:
                case il::Op::TypeOfIs:
                    p = paramOf(inst.operands[0]);
                    break;
                case il::Op::CmpEq:
                case il::Op::StrictEq:
                case il::Op::LooseEq:
                case il::Op::CmpNe:
                    if (inst.operands.size() < 2) break;
                    if (isNullConst(inst.operands[1])) p = paramOf(inst.operands[0]);
                    else if (isNullConst(inst.operands[0])) p = paramOf(inst.operands[1]);
                    break;
                default:
                    break;
            }
            if (p >= 0 && static_cast<size_t>(p) < out.size()) out[static_cast<size_t>(p)] = true;
        }
    }
}

}  // namespace

// The objects of a comparison are the ones the unaliased run read or wrote
// through: the receiver, parameters used as objects, and fields that are
// objects (`this.p`). Each way they can be the same objects is compared, with
// the members of a group sharing one object (fields, and identity: their
// values are its token). A grouping matters only where a group holds the
// receiver (whose identity no unaliased run can equal) or an object written
// through; otherwise the unaliased run, whose fields are independent, already
// covers it (and parameters' identity is their value, so one run covers
// `a === b`). The pair is equivalent when every aliasing is; the first
// aliasing with a counterexample, or that cannot be decided, is the answer.
static FunctionEquivResult compareIlFunctionPairAliasings(const il::Module& oldMod,
                                                          const il::Function& oldFn,
                                                          const il::Module& newMod,
                                                          const il::Function& newFn,
                                                          bool strictJs32Bitwise,
                                                          int32_t domainMin,
                                                          int32_t domainMax);
static FunctionEquivResult compareIlFunctionPairKinds(const il::Module& oldMod,
                                                      const il::Function& oldFn,
                                                      const il::Module& newMod,
                                                      const il::Function& newFn,
                                                      bool strictJs32Bitwise,
                                                      int32_t domainMin,
                                                      int32_t domainMax);

// Parameters are numbers (or objects) in what is proven. A parameter either
// version tests for undefined or null may also be one of those in a search
// for a counterexample, which the replay, given undefined or null, confirms.
FunctionEquivResult compareIlFunctionPair(const il::Module& oldMod,
                                          const il::Function& oldFn,
                                          const il::Module& newMod,
                                          const il::Function& newFn,
                                          bool strictJs32Bitwise,
                                          int32_t domainMin,
                                          int32_t domainMax) {
    std::set<uint32_t> functionValues;
    std::set<uint32_t>* outerSink = t_functionValues;
    t_functionValues = &functionValues;
    struct Restore {
        std::set<uint32_t>* prev;
        ~Restore() { t_functionValues = prev; }
    } restore{outerSink};
    FunctionEquivResult res = compareIlFunctionPairKinds(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                         domainMin, domainMax);
    res.functionValues.assign(functionValues.begin(), functionValues.end());
    return res;
}

static FunctionEquivResult compareIlFunctionPairKinds(const il::Module& oldMod,
                                                      const il::Function& oldFn,
                                                      const il::Module& newMod,
                                                      const il::Function& newFn,
                                                      bool strictJs32Bitwise,
                                                      int32_t domainMin,
                                                      int32_t domainMax) {
    FunctionEquivResult res = compareIlFunctionPairAliasings(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                             domainMin, domainMax);
    if (res.status == EquivStatus::Counterexample) return res;
    std::vector<bool> kinded(std::max(oldFn.callerParamCount(), newFn.callerParamCount()), false);
    markKindTestedParams(oldFn, kinded);
    markKindTestedParams(newFn, kinded);
    if (std::none_of(kinded.begin(), kinded.end(), [](bool b) { return b; })) return res;
    FunctionEquivResult k = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise, domainMin,
                                                       domainMax, nullptr, nullptr, false, &kinded);
    if (k.status == EquivStatus::Counterexample) return k;
    // The pair is proven only if it is where those parameters are undefined
    // or null too: otherwise it is proven for numbers, and undecided.
    const bool provenToo = k.status == EquivStatus::Equivalent || k.status == EquivStatus::Bounded;
    if (!provenToo && (res.status == EquivStatus::Equivalent || res.status == EquivStatus::Bounded)) {
        std::string names;
        for (size_t i = 0; i < kinded.size(); ++i) {
            if (!kinded[i]) continue;
            const std::string n = i < res.paramNames.size() ? res.paramNames[i] : "arg_" + std::to_string(i);
            names += (names.empty() ? "" : " or ") + n;
        }
        res.status = EquivStatus::Unknown;
        res.bounds = {};
        const std::string np = "not proven: ";
        res.detail = "proven for numbers; where " + names + " is undefined or null, " +
                     (k.detail.rfind(np, 0) == 0 ? k.detail.substr(np.size()) : k.detail);
    }
    return res;
}

static FunctionEquivResult compareIlFunctionPairAliasings(const il::Module& oldMod,
                                                          const il::Function& oldFn,
                                                          const il::Module& newMod,
                                                          const il::Function& newFn,
                                                          bool strictJs32Bitwise,
                                                          int32_t domainMin,
                                                          int32_t domainMax) {
    RunObjects objs;
    FunctionEquivResult base = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                          domainMin, domainMax, nullptr, &objs);
    const size_t numParams = std::max(oldFn.callerParamCount(), newFn.callerParamCount());
    auto paramIndex = [](const std::string& p) -> int64_t {
        return (p.size() > 4 && p.compare(0, 4, "arg_") == 0 && p.find('.') == std::string::npos)
                   ? static_cast<int64_t>(std::stoul(p.substr(4)))
                   : -1;
    };
    auto display = [&](const std::string& p) {
        const size_t dot = p.find('.');
        std::string root = p.substr(0, dot);
        const int64_t i = paramIndex(root);
        if (i >= 0 && static_cast<size_t>(i) < numParams && static_cast<size_t>(i) < base.paramNames.size()) {
            root = base.paramNames[static_cast<size_t>(i)];
        }
        return dot == std::string::npos ? root : root + p.substr(dot);
    };

    std::vector<std::string> nodes;
    bool elementObject = false;
    for (const std::string& r : objs.receivers) {
        if (objs.strings.count(r)) continue;
        if (r.find('[') != std::string::npos || r.find('@') != std::string::npos) {
            elementObject = true;
            continue;
        }
        if (isInputObjectPath(r)) nodes.push_back(r);
    }
    // A value compared with === to the receiver or to an object may be it:
    // it is one of the objects too (`v === this`).
    for (bool grew = true; grew;) {
        grew = false;
        for (const auto& [a, b] : objs.compared) {
            for (const auto& [x, y] : {std::pair{a, b}, std::pair{b, a}}) {
                const bool xObj = x == "this" || std::find(nodes.begin(), nodes.end(), x) != nodes.end();
                if (!xObj || !isInputObjectPath(y) || objs.strings.count(y)) continue;
                for (const std::string& p : {x, y}) {
                    if (std::find(nodes.begin(), nodes.end(), p) == nodes.end()) {
                        nodes.push_back(p);
                        grew = true;
                    }
                }
            }
        }
    }
    // Shallowest first, the receiver before parameters: a group's first is its representative.
    std::sort(nodes.begin(), nodes.end(), [](const std::string& a, const std::string& b) {
        const size_t da = pathDepth(a), db = pathDepth(b);
        if (da != db) return da < db;
        const bool ta = a.compare(0, 4, "this") == 0, tb = b.compare(0, 4, "this") == 0;
        if (ta != tb) return ta;
        return a < b;
    });

    // Where identities are compared, the unaliased run is run again with each
    // object its own token: distinct objects are never ===, and objects that
    // are one are the groupings' (where their fields are one from the start;
    // the unaliased run's own `a === b`, an equality of two values, kept their
    // fields apart up to it).
    auto isCompared = [&](const std::string& p) {
        for (const auto& [a, b] : objs.compared) {
            if (a == p || b == p) return true;
        }
        return false;
    };
    bool identity = false;
    for (const std::string& n : nodes) identity = identity || isCompared(n);
    if (identity) {
        Aliasing apart;
        apart.argRoot.assign(numParams, std::string());
        apart.argToken.assign(numParams, std::string());
        for (const std::string& n : nodes) {
            const int64_t i = paramIndex(n);
            if (i >= 0 && static_cast<size_t>(i) < numParams) {
                apart.argRoot[static_cast<size_t>(i)] = n;
                apart.argToken[static_cast<size_t>(i)] = n;
            } else if (pathDepth(n) > 0) {
                apart.seeds[n] = n;
            }
        }
        RunObjects again;
        base = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise, domainMin, domainMax,
                                          &apart, &again);
        objs.written.insert(again.written.begin(), again.written.end());
    }
    if (base.status != EquivStatus::Equivalent && base.status != EquivStatus::Bounded) return base;
    // An object at a computed index is not one path: `a[i]` may be `a[0]` or
    // any other object of the function, and writes through one are not seen
    // through the others.
    if (elementObject && !objs.written.empty()) {
        base.status = EquivStatus::Unknown;
        base.detail = "an object read at a computed index (a[i].x) may be any of the function's objects, "
                      "and that aliasing is not checked";
        return base;
    }
    if (nodes.size() < 2) return base;
    constexpr size_t kMaxObjects = 8;   // 4140 groupings, of which kMaxRuns are compared
    constexpr size_t kMaxRuns = 128;
    if (nodes.size() > kMaxObjects) {
        base.status = EquivStatus::Unknown;
        base.detail = "equivalent with no two of its " + std::to_string(nodes.size()) +
                      " objects the same; their aliasing (more than " + std::to_string(kMaxObjects) +
                      " objects) is not checked";
        return base;
    }

    const size_t k = nodes.size();
    std::unordered_map<std::string, size_t> nodeIndex;
    for (size_t i = 0; i < k; ++i) nodeIndex[nodes[i]] = i;
    // Restricted growth strings, all together (all 0) to all apart (0, 1, 2,
    // ...): block[i] is node i's group, at most one past block[0..i-1]'s largest.
    std::vector<size_t> block(k, 0);
    auto advance = [&]() {
        for (size_t i = k; i-- > 1;) {
            size_t mx = 0;
            for (size_t j = 0; j < i; ++j) mx = std::max(mx, block[j]);
            if (block[i] <= mx) {
                ++block[i];
                for (size_t j = i + 1; j < k; ++j) block[j] = 0;
                return true;
            }
        }
        return false;
    };
    // The fewest objects made one first: a counterexample names the least aliasing.
    std::vector<std::vector<size_t>> groupings;
    for (bool more = true; more; more = advance()) groupings.push_back(block);
    std::stable_sort(groupings.begin(), groupings.end(), [](const auto& a, const auto& b) {
        return *std::max_element(a.begin(), a.end()) > *std::max_element(b.begin(), b.end());
    });
    bool anyBounded = base.status == EquivStatus::Bounded;
    size_t runs = 0;
    for (const auto& grouping : groupings) {
        block = grouping;
        std::map<size_t, std::vector<size_t>> groups;
        for (size_t i = 0; i < k; ++i) groups[block[i]].push_back(i);
        if (groups.size() == k) continue;   // all apart: `base`
        bool matters = false;
        for (const auto& [g, members] : groups) {
            if (members.size() < 2) continue;
            for (size_t m : members) {
                matters = matters || nodes[m] == "this" || objs.written.count(nodes[m]) > 0 || isCompared(nodes[m]);
            }
        }
        if (!matters) continue;

        // Where each object is under this grouping: a group is its
        // representative's object, and a field path runs through the objects
        // its prefixes are.
        std::function<std::string(const std::string&)> canonPath;
        auto repOf = [&](size_t n) { return groups[block[n]].front(); };
        auto structPath = [&](size_t n) {
            const std::string& p = nodes[n];
            return pathDepth(p) == 0 ? p : canonPath(pathParent(p)) + "." + pathKey(p);
        };
        canonPath = [&](const std::string& p) -> std::string {
            auto it = nodeIndex.find(p);
            if (it != nodeIndex.end()) return structPath(repOf(it->second));
            if (pathDepth(p) == 0) return p;
            return canonPath(pathParent(p)) + "." + pathKey(p);
        };
        // Two nodes of different groups at one place are one object: not a grouping.
        std::map<std::string, size_t> at;
        bool valid = true;
        for (size_t i = 0; i < k && valid; ++i) {
            auto [it, fresh] = at.emplace(structPath(i), block[i]);
            valid = fresh || it->second == block[i];
        }
        if (!valid) continue;
        if (++runs > kMaxRuns) {
            base.status = EquivStatus::Unknown;
            base.detail = "equivalent with no two of its " + std::to_string(k) +
                          " objects the same; their aliasing (more than " + std::to_string(kMaxRuns) +
                          " groupings) is not checked";
            return base;
        }

        Aliasing al;
        al.grouped = true;
        al.argRoot.assign(numParams, std::string());
        al.argToken.assign(numParams, std::string());
        std::vector<std::vector<std::string>> together;
        for (const auto& [g, members] : groups) {
            if (members.size() < 2) {
                // Alone, but its identity is compared: its own object, as in the unaliased run.
                const std::string& p = nodes[members.front()];
                if (!identity) continue;
                if (const int64_t i = paramIndex(p); i >= 0 && static_cast<size_t>(i) < numParams) {
                    al.argToken[static_cast<size_t>(i)] = p;
                    al.argRoot[static_cast<size_t>(i)] = p;   // the replay's object for it
                } else if (pathDepth(p) > 0) {
                    al.seeds[structPath(members.front())] = structPath(members.front());
                }
                continue;
            }
            const std::string rep = structPath(members.front());
            std::vector<std::string> names;
            for (size_t m : members) {
                names.push_back(display(nodes[m]));
                const std::string& p = nodes[m];
                if (pathDepth(p) > 0) {
                    al.seeds[structPath(m)] = rep;
                } else if (const int64_t i = paramIndex(p); i >= 0 && static_cast<size_t>(i) < numParams) {
                    al.argToken[static_cast<size_t>(i)] = rep;
                    if (p != rep) al.argRoot[static_cast<size_t>(i)] = rep;
                }
            }
            together.push_back(std::move(names));
        }
        RunObjects runObjs;
        FunctionEquivResult r = compareIlFunctionPairRoots(oldMod, oldFn, newMod, newFn, strictJs32Bitwise,
                                                           domainMin, domainMax, &al, &runObjs);
        // An aliasing that reaches an object the unaliased run did not use
        // has groupings of its own, not enumerated here.
        std::set<std::string> known;
        for (size_t i = 0; i < k; ++i) known.insert(canonPath(nodes[i]));
        for (const std::string& rcv : runObjs.receivers) {
            if (runObjs.strings.count(rcv) || !isInputObjectPath(rcv) || known.count(rcv)) continue;
            r.status = EquivStatus::Unknown;
            r.detail = "an aliasing reaches " + display(rcv) + ", an object the unaliased run does not use; "
                       "its aliasing is not checked";
            break;
        }
        std::string together1;
        for (const auto& names : together) {
            if (!together1.empty()) together1 += "; ";
            for (size_t m = 0; m < names.size(); ++m) together1 += (m ? " and " : "") + names[m];
        }
        if (r.status == EquivStatus::Bounded) {
            anyBounded = true;
            continue;
        }
        if (r.status == EquivStatus::Equivalent) continue;
        r.detail = "with " + together1 + " the same object: " + r.detail;
        if (r.status == EquivStatus::Counterexample) {
            r.sameObjectAs.assign(numParams, std::string());
            for (size_t i = 0; i < numParams; ++i) {
                const std::string own = "arg_" + std::to_string(i);
                if (!al.argRoot[i].empty() && al.argRoot[i] != own) r.sameObjectAs[i] = display(al.argRoot[i]);
            }
            // A parameter that is its group's representative is the group's
            // receiver or field (`v` is `this.p`).
            for (const auto& [g, members] : groups) {
                const int64_t i = paramIndex(nodes[members.front()]);
                if (members.size() < 2 || i < 0 || static_cast<size_t>(i) >= numParams) continue;
                for (size_t m : members) {
                    if (paramIndex(nodes[m]) < 0) {
                        r.sameObjectAs[static_cast<size_t>(i)] = display(nodes[m]);
                        break;
                    }
                }
            }
            r.sameObjects = std::move(together);
        }
        return r;
    }
    if (anyBounded) base.status = EquivStatus::Bounded;
    base.detail += " (each aliasing of its " + std::to_string(k) + " objects checked)";
    return base;
}

namespace {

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

// Each comparable function under the function that creates it (kRoot for
// the module's top level), by name, each name's functions in source order.
struct ModuleLayout {
    static constexpr uint32_t kRoot = UINT32_MAX;
    std::map<uint32_t, std::map<std::string, std::vector<uint32_t>>> children;
};

ModuleLayout layoutOf(const il::Module& m) {
    const uint32_t n = static_cast<uint32_t>(m.functions.size());
    std::vector<uint32_t> parent(n, UINT32_MAX);
    for (int pass = 0; pass < 2; ++pass) {  // CreateFunction first, then FunctionRef
        const il::Op want = pass == 0 ? il::Op::CreateFunction : il::Op::FunctionRef;
        for (uint32_t i = 0; i < n; ++i) {
            for (const auto& blk : m.functions[i].blocks) {
                for (const auto& inst : blk.instructions) {
                    if (inst.op == want && inst.calleeIndex < n && inst.calleeIndex != i &&
                        parent[inst.calleeIndex] == UINT32_MAX) {
                        parent[inst.calleeIndex] = i;
                    }
                }
            }
        }
    }
    auto comparable = [&](uint32_t i) {
        const il::Function& f = m.functions[i];
        return !f.isExternal && !f.isEntryPoint && f.name != "main";
    };
    // Whose child each is: a function made by the module's entry (or by
    // nothing) is at the top level.
    ModuleLayout lay;
    for (uint32_t i = 0; i < n; ++i) {
        if (!comparable(i)) continue;
        const uint32_t p = (parent[i] != UINT32_MAX && comparable(parent[i])) ? parent[i] : ModuleLayout::kRoot;
        lay.children[p][effectiveFnName(m.functions[i])].push_back(i);
    }
    for (auto& [p, byName] : lay.children) {
        for (auto& [name, list] : byName) {
            std::stable_sort(list.begin(), list.end(), [&](uint32_t a, uint32_t b) {
                return m.functions[a].sourceBegin < m.functions[b].sourceBegin;
            });
        }
    }
    return lay;
}

// Same-named siblings of two versions paired: the longest run of unchanged
// ones in source order anchors, and between two anchors a run of equal
// length on both sides is paired in order; an unequal run is unpaired.
struct SiblingAlignment {
    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    std::vector<uint32_t> unpaired;
};

SiblingAlignment alignSiblings(const il::Module& oldMod, const std::vector<uint32_t>& oldList,
                               const il::Module& newMod, const std::vector<uint32_t>& newList) {
    const size_t no = oldList.size(), nn = newList.size();
    std::vector<std::vector<uint32_t>> lcs(no + 1, std::vector<uint32_t>(nn + 1, 0));
    std::vector<std::vector<char>> eq(no, std::vector<char>(nn, 0));
    for (size_t i = no; i-- > 0;) {
        for (size_t j = nn; j-- > 0;) {
            std::set<std::pair<uint32_t, uint32_t>> assumed;
            eq[i][j] = sameFunctionDeep(oldMod, oldList[i], newMod, newList[j], assumed) ? 1 : 0;
            lcs[i][j] = eq[i][j] ? lcs[i + 1][j + 1] + 1 : std::max(lcs[i + 1][j], lcs[i][j + 1]);
        }
    }
    std::vector<std::pair<size_t, size_t>> anchors;
    for (size_t i = 0, j = 0; i < no && j < nn;) {
        if (eq[i][j] && lcs[i][j] == lcs[i + 1][j + 1] + 1) {
            anchors.push_back({i, j});
            ++i, ++j;
        } else if (lcs[i + 1][j] >= lcs[i][j + 1]) {
            ++i;
        } else {
            ++j;
        }
    }
    anchors.push_back({no, nn});
    SiblingAlignment out;
    size_t pi = 0, pj = 0;
    for (const auto& [ai, aj] : anchors) {
        if (ai - pi == aj - pj) {
            for (size_t k = 0; k < ai - pi; ++k) out.pairs.push_back({oldList[pi + k], newList[pj + k]});
        } else {
            for (size_t k = pi; k < ai; ++k) out.unpaired.push_back(oldList[k]);
        }
        if (ai < no) out.pairs.push_back({oldList[ai], newList[aj]});
        pi = ai + 1, pj = aj + 1;
    }
    return out;
}

}  // namespace

ProveEquivReport proveModuleEquiv(const il::Module& oldMod,
                                  const il::Module& newMod,
                                  const std::string& fnFilter,
                                  bool changedOnly) {
    ProveEquivReport report;
    auto indexOf = [](const il::Module& m, const il::Function& f) {
        for (size_t i = 0; i < m.functions.size(); ++i) {
            if (&m.functions[i] == &f) return static_cast<uint32_t>(i);
        }
        return UINT32_MAX;
    };
    auto unchanged = [&](const il::Function& o, const il::Function& n) {
        std::set<std::pair<uint32_t, uint32_t>> assumed;
        return changedOnly && sameFunctionDeep(oldMod, indexOf(oldMod, o), newMod, indexOf(newMod, n), assumed);
    };
    std::map<uint32_t, uint32_t> pairOf;        // old function -> the new one it is paired with
    std::map<uint32_t, size_t> resultOf;        // old function -> its result in report.functions
    std::vector<uint32_t> oldOfResult;          // report.functions[i]'s old function
    auto compare = [&](const il::Function& o, const il::Function& n) {
        FunctionEquivResult r = compareIlFunctionPair(oldMod, o, newMod, n);
        r.calleeChangedOnly = changedOnly && ilFunctionsIdentical(oldMod, o, newMod, n);
        const uint32_t oi = indexOf(oldMod, o);
        pairOf[oi] = indexOf(newMod, n);
        resultOf[oi] = report.functions.size();
        oldOfResult.push_back(oi);
        report.functions.push_back(std::move(r));
    };
    // A proof that hands on a function value (returned, stored, given to a
    // call outside) compared it as the same function: it holds only where
    // that function is the same in both versions, or paired with itself and
    // proven. Demoted otherwise, and again for what rests on what was.
    auto sameDeep = [&](uint32_t t) {
        if (t >= oldMod.functions.size() || t >= newMod.functions.size()) return false;
        std::set<std::pair<uint32_t, uint32_t>> assumed;
        return sameFunctionDeep(oldMod, t, newMod, t, assumed);
    };
    auto settleFunctionValues = [&]() {
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t i = 0; i < report.functions.size(); ++i) {
                FunctionEquivResult& r = report.functions[i];
                if (r.status != EquivStatus::Equivalent && r.status != EquivStatus::Bounded) continue;
                const uint32_t self = i < oldOfResult.size() ? oldOfResult[i] : UINT32_MAX;
                for (uint32_t t : r.functionValues) {
                    if (t == self || sameDeep(t)) continue;
                    auto pIt = pairOf.find(t);
                    auto rIt = resultOf.find(t);
                    const bool proven = pIt != pairOf.end() && pIt->second == t && rIt != resultOf.end() &&
                                        (report.functions[rIt->second].status == EquivStatus::Equivalent ||
                                         report.functions[rIt->second].status == EquivStatus::Bounded);
                    if (proven) continue;
                    const il::Function& tf = oldMod.functions[t];
                    const std::string tn = effectiveFnName(tf).empty() ? std::string("<anonymous>") : effectiveFnName(tf);
                    r.status = EquivStatus::Unknown;
                    r.bounds = {};
                    r.detail = "not proven: it hands on the function " + tn +
                               ", which is not proven the same in both versions";
                    changed = true;
                    break;
                }
            }
        }
    };

    if (!fnFilter.empty()) {
        const il::Function* oldFn = nullptr;
        const il::Function* newFn = nullptr;
        for (const auto& f : oldMod.functions) {
            if (!f.isExternal && functionMatchesName(f, fnFilter)) {
                oldFn = &f;
                break;
            }
        }
        for (const auto& f : newMod.functions) {
            if (!f.isExternal && functionMatchesName(f, fnFilter)) {
                newFn = &f;
                break;
            }
        }
        if (!oldFn || !newFn) {
            FunctionEquivResult missing;
            missing.name = fnFilter;
            missing.status = EquivStatus::Unknown;
            missing.detail = !oldFn ? "function not found in old module"
                                    : "function not found in new module";
            report.functions.push_back(std::move(missing));
            return report;
        }
        if (unchanged(*oldFn, *newFn)) {
            report.unchanged.push_back(effectiveFnName(*oldFn));
            return report;
        }
        compare(*oldFn, *newFn);
        settleFunctionValues();
        return report;
    }

    // Functions are paired by where they are: a top-level function with a
    // top-level one of its name, a function's children with the children of
    // the function it is paired with. Same-named siblings (the callbacks of
    // a module, two `pick`s) are aligned in source order on those left
    // unchanged; between two such, an equal run is paired in order, and an
    // unequal one (a function added or removed there) is not paired at all,
    // nor is anything inside it: a pairing is never a guess.
    const ModuleLayout oldLay = layoutOf(oldMod);
    const ModuleLayout newLay = layoutOf(newMod);
    const std::map<std::string, std::vector<uint32_t>> noChildren;
    auto childrenOf = [&](const ModuleLayout& lay, uint32_t p) -> const std::map<std::string, std::vector<uint32_t>>& {
        auto it = lay.children.find(p);
        return it == lay.children.end() ? noChildren : it->second;
    };
    std::vector<uint32_t> unpairedOld;
    std::set<uint32_t> pairedNew;
    std::function<void(uint32_t)> unpairAll = [&](uint32_t o) {
        unpairedOld.push_back(o);
        for (const auto& [name, list] : childrenOf(oldLay, o)) {
            for (uint32_t c : list) unpairAll(c);
        }
    };
    std::function<void(uint32_t, uint32_t)> pairUnder = [&](uint32_t oldParent, uint32_t newParent) {
        const auto& newByName = childrenOf(newLay, newParent);
        for (const auto& [name, oldList] : childrenOf(oldLay, oldParent)) {
            auto it = newByName.find(name);
            const std::vector<uint32_t> empty;
            const SiblingAlignment al = alignSiblings(oldMod, oldList, newMod, it == newByName.end() ? empty : it->second);
            for (uint32_t o : al.unpaired) unpairAll(o);
            for (const auto& [oi, ni] : al.pairs) {
                const il::Function& o = oldMod.functions[oi];
                const il::Function& n = newMod.functions[ni];
                pairedNew.insert(ni);
                if (unchanged(o, n)) {
                    report.unchanged.push_back(effectiveFnName(o));
                } else {
                    compare(o, n);
                }
                pairUnder(oi, ni);
            }
        }
    };
    pairUnder(ModuleLayout::kRoot, ModuleLayout::kRoot);
    // Left unpaired inside a function that was: a name only one function has
    // in each version (no anonymous one) still names one function, whatever
    // encloses it.
    auto onlyOneNamed = [](const il::Module& m, const std::string& name, uint32_t& out) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < m.functions.size(); ++i) {
            const il::Function& f = m.functions[i];
            if (f.isExternal || f.isEntryPoint || f.name == "main" || effectiveFnName(f) != name) continue;
            out = i;
            ++count;
        }
        return count == 1;
    };
    for (uint32_t oi : unpairedOld) {
        const std::string& name = effectiveFnName(oldMod.functions[oi]);
        uint32_t oOnly = 0, ni = 0;
        if (name.empty() || name.front() == '<' || !onlyOneNamed(oldMod, name, oOnly) ||
            !onlyOneNamed(newMod, name, ni) || pairedNew.count(ni)) {
            report.unpaired.push_back(name);
            continue;
        }
        pairedNew.insert(ni);
        const il::Function& o = oldMod.functions[oi];
        const il::Function& n = newMod.functions[ni];
        if (unchanged(o, n)) {
            report.unchanged.push_back(name);
        } else {
            compare(o, n);
        }
    }

    if (report.functions.empty() && report.unchanged.empty() && report.unpaired.empty()) {
        const il::Function* oldMain = nullptr;
        const il::Function* newMain = nullptr;
        for (const auto& f : oldMod.functions) {
            if (f.isEntryPoint || f.name == "main") { oldMain = &f; break; }
        }
        for (const auto& f : newMod.functions) {
            if (f.isEntryPoint || f.name == "main") { newMain = &f; break; }
        }
        if (oldMain && newMain) {
            report.functions.push_back(compareIlFunctionPair(oldMod, *oldMain, newMod, *newMain));
        }
    }
    settleFunctionValues();
    return report;
}

ProveEquivReport proveSourceEquiv(std::string_view oldSrc,
                                  std::string_view newSrc,
                                  const std::string& fnFilter,
                                  std::string* errorOut) {
    il::Module oldMod;
    il::Module newMod;
    if (!lowerSingleSourceForEquiv(oldSrc, "old.js", oldMod, errorOut)) {
        return {};
    }
    if (!lowerSingleSourceForEquiv(newSrc, "new.js", newMod, errorOut)) {
        return {};
    }
    return proveModuleEquiv(oldMod, newMod, fnFilter);
}

EquivReport proveSourceEquivalent(std::string_view oldSrc, std::string_view newSrc,
                                  std::string_view fnFilter, int32_t domainMin,
                                  int32_t domainMax, std::string* errorOut) {
    EquivReport rep;
    rep.domainMin = domainMin;
    rep.domainMax = domainMax;
    il::Module oldMod, newMod;
    if (!lowerSingleSourceForEquiv(oldSrc, "old.js", oldMod, errorOut) ||
        !lowerSingleSourceForEquiv(newSrc, "new.js", newMod, errorOut)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = errorOut ? *errorOut : "failed to lower source";
        return rep;
    }
    // Two functions from two closures: a free name in either stands for a
    // value neither proof can see, so an answer about it would be about
    // some other program.
    for (const il::Module* m : {&oldMod, &newMod}) {
        std::string freeVar = freeVariableReason(*m);
        if (!freeVar.empty()) {
            rep.status = EquivStatus::Unknown;
            rep.detail = std::move(freeVar);
            return rep;
        }
    }

    auto populateReportFromFnResult = [&](FunctionEquivResult fnRes) {
        rep.status = fnRes.status;
        rep.fnName = fnRes.name;
        rep.detail = fnRes.detail;
        rep.bounds = fnRes.bounds;
        if (!fnRes.counterexampleArgs.empty()) {
            rep.counterexampleInput = fnRes.counterexampleArgs[0];
            rep.counterexampleArgs = fnRes.counterexampleArgs;
        }
        rep.expectedOutput = fnRes.oldReturnValue;
        rep.actualOutput = fnRes.newReturnValue;
        rep.floatValues = fnRes.floatValues;
        rep.callsDiffer = fnRes.callsDiffer;
        rep.functions.push_back(std::move(fnRes));
    };

    if (!fnFilter.empty()) {
        const il::Function* oldFn = nullptr;
        const il::Function* newFn = nullptr;
        for (const auto& f : oldMod.functions) {
            if (!f.isExternal && !f.isEntryPoint && f.name != "main" && functionMatchesName(f, fnFilter)) {
                oldFn = &f;
                break;
            }
        }
        for (const auto& f : newMod.functions) {
            if (!f.isExternal && !f.isEntryPoint && f.name != "main" && functionMatchesName(f, fnFilter)) {
                newFn = &f;
                break;
            }
        }
        if (!oldFn || !newFn) {
            rep.status = EquivStatus::Unknown;
            rep.detail = "target function not found";
            return rep;
        }
        populateReportFromFnResult(
            compareIlFunctionPair(oldMod, *oldFn, newMod, *newFn, true, domainMin, domainMax));
        return rep;
    }

    // Collect all matched non-entry functions/methods.
    struct FnPair {
        const il::Function* oldFn = nullptr;
        const il::Function* newFn = nullptr;
        bool modified = false;
    };
    std::vector<FnPair> allPairs;
    for (const auto& oldFn : oldMod.functions) {
        if (oldFn.isExternal || oldFn.isEntryPoint || oldFn.name == "main") continue;
        const std::string& oldKey = effectiveFnName(oldFn);
        for (const auto& newFn : newMod.functions) {
            if (newFn.isExternal || newFn.isEntryPoint || newFn.name == "main") continue;
            if (effectiveFnName(newFn) == oldKey ||
                functionMatchesName(newFn, oldKey) ||
                functionMatchesName(oldFn, effectiveFnName(newFn))) {
                bool same = ilFunctionsIdentical(oldMod, oldFn, newMod, newFn);
                allPairs.push_back({&oldFn, &newFn, !same});
                break;
            }
        }
    }
    if (allPairs.empty()) {
        const il::Function* oldFn = nullptr;
        const il::Function* newFn = nullptr;
        for (const auto& f : oldMod.functions) {
            if (!f.isExternal && !f.isEntryPoint && f.name != "main") { oldFn = &f; break; }
        }
        for (const auto& f : newMod.functions) {
            if (!f.isExternal && !f.isEntryPoint && f.name != "main") { newFn = &f; break; }
        }
        if (!oldFn || !newFn) {
            rep.status = EquivStatus::Unknown;
            rep.detail = "target function not found";
            return rep;
        }
        allPairs.push_back({oldFn, newFn, true});
    }

    std::vector<FnPair> targetPairs;
    for (const auto& p : allPairs) {
        if (p.modified) targetPairs.push_back(p);
    }
    if (targetPairs.empty()) {
        // No function changed at IL level: prefer methods (containing `.`) over synthetic constructors
        for (const auto& p : allPairs) {
            if (effectiveFnName(*p.oldFn).find('.') != std::string::npos) {
                targetPairs.push_back(p);
            }
        }
        if (targetPairs.empty()) targetPairs = allPairs;
    }

    for (const auto& p : targetPairs) {
        FunctionEquivResult fnRes = compareIlFunctionPair(
            oldMod, *p.oldFn, newMod, *p.newFn, true, domainMin, domainMax);
        if (fnRes.status != EquivStatus::Equivalent) {
            populateReportFromFnResult(std::move(fnRes));
            return rep;
        }
        if (rep.functions.empty()) {
            rep.status = fnRes.status;
            rep.fnName = fnRes.name;
            rep.detail = fnRes.detail;
        }
        rep.functions.push_back(std::move(fnRes));
    }
    return rep;
}

EquivReport proveRoundTripSource(std::string_view source, std::string_view encodeFnName,
                                 std::string_view decodeFnName, int32_t domainMin,
                                 int32_t domainMax, std::string* errorOut) {
    using brass::verify::BVContext;
    using brass::verify::BVNodeId;
    using brass::verify::BVOp;
    using brass::verify::SolveOutcome;

    EquivReport rep;
    rep.fnName = std::string(decodeFnName) + "(" + std::string(encodeFnName) + "(x))";
    rep.domainMin = domainMin;
    rep.domainMax = domainMax;
    il::Module mod;
    if (!lowerSingleSourceForEquiv(source, "roundtrip.js", mod, errorOut)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = errorOut ? *errorOut : "failed to lower source";
        return rep;
    }
    if (std::string freeVar = freeVariableReason(mod); !freeVar.empty()) {
        rep.status = EquivStatus::Unknown;
        rep.detail = std::move(freeVar);
        return rep;
    }
    const il::Function* encFn = nullptr;
    const il::Function* decFn = nullptr;
    for (const auto& f : mod.functions) {
        if (f.isExternal) continue;
        if (!encFn && functionMatchesName(f, encodeFnName)) encFn = &f;
        if (!decFn && functionMatchesName(f, decodeFnName)) decFn = &f;
    }
    if (!encFn || !decFn) {
        rep.status = EquivStatus::Unknown;
        rep.detail = !encFn ? "encode function not found" : "decode function not found";
        return rep;
    }
    BVContext ctx;
    BVNodeId raw32 = ctx.make_var("x", 32);
    BVNodeId xNode = ctx.make_sext(raw32, 32);
    SymbolicHeapTable heapTable(ctx);
    heapTable.setDomainBounds(domainMin, domainMax);
    BVNodeId encRet = 0, decRet = 0;
    BVNodeId encThrew = 0, decThrew = 0;
    std::string reason;
    if (!evalIlFunctionSymbolic(ctx, mod, *encFn, {xNode}, true, &encRet, &reason, &heapTable, nullptr, nullptr, &encThrew)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = "encode function not symbolically decidable: " + reason;
        return rep;
    }
    if (!evalIlFunctionSymbolic(ctx, mod, *decFn, {encRet}, true, &decRet, &reason, &heapTable, nullptr, nullptr, &decThrew)) {
        rep.status = EquivStatus::Unknown;
        rep.detail = "decode function not symbolically decidable: " + reason;
        return rep;
    }
    BVNodeId badCond = ctx.make_binary(BVOp::Or, decThrew, ctx.make_binary(BVOp::Ne, decRet, xNode));
    // An x encode throws on is outside its domain; decode throwing on what encode
    // produced is a round-trip failure, so only the encode side is excluded.
    badCond = ctx.make_binary(BVOp::And, badCond, ctx.make_unary(BVOp::Not, encThrew));
    if (domainMin > INT32_MIN) {
        BVNodeId minNode = ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMin)), 64);
        badCond = ctx.make_binary(BVOp::And, badCond, ctx.make_binary(BVOp::Sge, xNode, minNode));
    }
    if (domainMax < INT32_MAX) {
        BVNodeId maxNode = ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMax)), 64);
        badCond = ctx.make_binary(BVOp::And, badCond, ctx.make_binary(BVOp::Sle, xNode, maxNode));
    }
    SolveOutcome satRes = brass::verify::solve_nonzero(ctx, badCond);
    if (satRes.status == SolveOutcome::Unsat) {
        // Excluding the x encode throws on leaves nothing to refute when it
        // throws on every x: the round trip was never run, not proven.
        BVNodeId encOk = ctx.make_unary(BVOp::Not, encThrew);
        if (domainMin > INT32_MIN) {
            encOk = ctx.make_binary(BVOp::And, encOk,
                ctx.make_binary(BVOp::Sge, xNode, ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMin)), 64)));
        }
        if (domainMax < INT32_MAX) {
            encOk = ctx.make_binary(BVOp::And, encOk,
                ctx.make_binary(BVOp::Sle, xNode, ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(domainMax)), 64)));
        }
        if (brass::verify::solve_nonzero(ctx, encOk).status == SolveOutcome::Unsat) {
            rep.status = EquivStatus::Unknown;
            rep.detail = "encode throws on every x in the domain: the round trip is never run";
            FunctionEquivResult fnRes{rep.fnName, {"x"}, EquivStatus::Unknown, {}, 0, 0, rep.detail};
            rep.functions.push_back(std::move(fnRes));
            return rep;
        }
        rep.status = EquivStatus::ProvenEquivalent;
        rep.detail = "proven decode(encode(x)) === x across all symbolic inputs in domain";
        FunctionEquivResult fnRes{rep.fnName, {"x"}, EquivStatus::ProvenEquivalent, {}, 0, 0, rep.detail};
        rep.functions.push_back(std::move(fnRes));
        return rep;
    }
    if (satRes.status == SolveOutcome::Sat) {
        rep.status = EquivStatus::RefutedWithCounterexample;
        std::vector<uint64_t> bestModel = satRes.model.empty() ? std::vector<uint64_t>{0} : satRes.model;
        static constexpr int32_t kBoundaryCandidates[] = {
            0, 1, -1, 2, -2, 63, 64, 127, 128, -128, 255, 256,
            1073741823, 1073741824, -1073741823, -1073741824, INT32_MAX, INT32_MIN
        };
        for (int32_t c : kBoundaryCandidates) {
            if (c < domainMin || c > domainMax) continue;
            std::vector<uint64_t> cand{static_cast<uint64_t>(static_cast<uint32_t>(c))};
            if (ctx.eval_concrete(badCond, cand) != 0) {
                bestModel = std::move(cand);
                break;
            }
        }
        int32_t signed32 = static_cast<int32_t>(static_cast<uint32_t>(bestModel[0]));
        bestModel[0] = static_cast<uint64_t>(static_cast<uint32_t>(signed32));
        rep.counterexampleInput = static_cast<int64_t>(signed32);
        rep.counterexampleArgs = {rep.counterexampleInput};
        rep.expectedOutput = rep.counterexampleInput;
        rep.encodedIntermediate = static_cast<int64_t>(ctx.eval_concrete(encRet, bestModel));
        rep.actualOutput = static_cast<int64_t>(ctx.eval_concrete(decRet, bestModel));
        rep.detail = "refuted round-trip: found input x where decode(encode(x)) !== x";
        FunctionEquivResult fnRes{rep.fnName, {"x"}, EquivStatus::RefutedWithCounterexample,
                                  rep.counterexampleArgs, rep.expectedOutput, rep.actualOutput, rep.detail};
        rep.functions.push_back(std::move(fnRes));
        return rep;
    }
    rep.status = EquivStatus::Unknown;
    rep.detail = "solver returned UNKNOWN on round-trip condition";
    return rep;
}

int runProveEquiv(const std::string& oldPath,
                  const std::string& newPath,
                  const std::string& fnFilter,
                  bool jsonOutput,
                  std::ostream& out,
                  std::ostream& err,
                  const std::vector<modules::ModuleRoot>& moduleRoots,
                  const std::string& importMapPath,
                  bool changedOnly) {
    il::Module oldMod;
    il::Module newMod;
    std::string errMsg;
    if (!lowerFileToModule(oldPath, moduleRoots, importMapPath, oldMod, errMsg)) {
        err << errMsg;
        return 1;
    }
    if (!lowerFileToModule(newPath, moduleRoots, importMapPath, newMod, errMsg)) {
        err << errMsg;
        return 1;
    }

    ProveEquivReport report = proveModuleEquiv(oldMod, newMod, fnFilter, changedOnly);
    if (report.empty()) {
        err << "error: no matching functions found to compare between " << oldPath << " and " << newPath << "\n";
        return 1;
    }

    if (jsonOutput) {
        out << report.renderJson();
    } else {
        out << report.renderText();
    }

    if (report.hasCounterexample()) return 1;
    if (!report.allEquivalent()) return 2;
    return 0;
}

}  // namespace bronze::check

#include "check/il_to_js.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "opt/core/cfg.h"
#include "opt/core/loops.h"

namespace bronze::check {
namespace {

std::string formatF64Literal(double d) {
    if (std::isnan(d)) return "NaN";
    if (std::isinf(d)) return (d < 0) ? "(-Infinity)" : "Infinity";
    if (d == 0.0) return std::signbit(d) ? "(-0)" : "0";
    double intpart = 0.0;
    if (std::modf(d, &intpart) == 0.0 && std::fabs(d) < 9007199254740991.0) {
        long long iv = static_cast<long long>(d);
        if (iv < 0) return "(" + std::to_string(iv) + ")";
        return std::to_string(iv);
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", d);
    std::string s(buf);
    if (d < 0) return "(" + s + ")";
    return s;
}

bool isValidJsIdent(std::string_view s) {
    if (s.empty()) return false;
    auto okFirst = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
    };
    if (!okFirst(s[0])) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        char c = s[i];
        if (!okFirst(c) && !(c >= '0' && c <= '9')) return false;
    }
    return true;
}

bool isSafeMathProp(std::string_view k) {
    return k == "PI" || k == "E" || k == "LN2" || k == "LN10" ||
           k == "LOG2E" || k == "LOG10E" || k == "SQRT1_2" || k == "SQRT2";
}

bool isSafeMathMethod(std::string_view m) {
    return m == "abs" || m == "min" || m == "max" || m == "imul" ||
           m == "sign" || m == "clz32" || m == "floor" || m == "ceil" ||
           m == "trunc" || m == "round" || m == "fround" || m == "sqrt" ||
           m == "pow" || m == "sin" || m == "cos" || m == "tan" ||
           m == "asin" || m == "acos" || m == "atan" || m == "atan2" ||
           m == "sinh" || m == "cosh" || m == "tanh" || m == "asinh" ||
           m == "acosh" || m == "atanh" || m == "exp" || m == "expm1" ||
           m == "log" || m == "log1p" || m == "log10" || m == "cbrt" ||
           m == "hypot" || m == "log2";
}

bool isPureInlinableOp(il::Op op) {
    using Op = il::Op;
    switch (op) {
        case Op::ConstF64:
        case Op::ConstI32:
        case Op::ConstBool:
        case Op::ConstUndefined:
        case Op::ConstNull:
        case Op::Add:
        case Op::Sub:
        case Op::Neg:
        case Op::Mul:
        case Op::Div:
        case Op::Mod:
        case Op::Pow:
        case Op::ToInt32:
        case Op::BitAnd:
        case Op::BitOr:
        case Op::BitXor:
        case Op::Shl:
        case Op::Shr:
        case Op::UShr:
        case Op::CmpLt:
        case Op::CmpGt:
        case Op::CmpLe:
        case Op::CmpGe:
        case Op::CmpEq:
        case Op::CmpNe:
        case Op::NumTruthy:
        case Op::StrictEq:
        case Op::LooseEq:
        case Op::Box:
        case Op::Unbox:
        case Op::GlobalGet:
            return true;
        default:
            return false;
    }
}

struct Decompiler {
    const il::Module& mod;
    const il::Function& fn;
    const opt::Cfg cfg;
    const opt::DomTree dom;
    const opt::LoopForest loops;

    std::unordered_map<il::ValueId, std::string> valName;
    std::unordered_map<il::ValueId, const il::Instruction*> defInst;
    std::unordered_map<il::ValueId, uint32_t> useCount;
    std::unordered_set<il::ValueId> blockParamIds;
    std::unordered_set<il::ValueId> emittedTempVars;

    Decompiler(const il::Module& m, const il::Function& f)
        : mod(m), fn(f), cfg(f), dom(cfg), loops(cfg, dom) {}

    bool prepare(std::string* errOut) {
        if (fn.blocks.empty()) {
            if (errOut) *errOut = "empty function";
            return false;
        }
        uint32_t firstSrc = static_cast<uint32_t>(fn.firstSourceParam());
        for (size_t i = firstSrc; i < fn.params.size(); ++i) {
            std::string pn = fn.params[i].name;
            if (!isValidJsIdent(pn)) pn = "arg_" + std::to_string(i - firstSrc);
            valName[static_cast<il::ValueId>(i)] = pn;
        }
        for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
            if (!cfg.reachable(static_cast<il::BlockId>(bi))) continue;
            const auto& blk = fn.blocks[bi];
            if (blk.handler != il::kNoBlock) {
                if (errOut) *errOut = "exception handler blocks not supported";
                return false;
            }
            for (const auto& bp : blk.params) {
                blockParamIds.insert(bp.id);
                valName[bp.id] = "_p" + std::to_string(bp.id);
            }
            for (const auto& inst : blk.instructions) {
                if (inst.result != il::kNoValue) {
                    defInst[inst.result] = &inst;
                }
                for (il::ValueId op : inst.operands) ++useCount[op];
                for (il::ValueId a : inst.target.args) ++useCount[a];
                for (il::ValueId a : inst.elseTarget.args) ++useCount[a];
            }
        }
        return true;
    }

    std::string exprFor(il::ValueId id) {
        auto itN = valName.find(id);
        if (itN != valName.end()) return itN->second;
        auto itD = defInst.find(id);
        if (itD == defInst.end()) return "undefined";
        std::string built;
        if (formatInstExpr(*itD->second, built)) return built;
        return "_t" + std::to_string(id);
    }

    bool shouldInline(const il::Instruction& inst) const {
        if (inst.result == il::kNoValue) return false;
        if (inst.op == il::Op::ConstI32 || inst.op == il::Op::ConstF64 ||
            inst.op == il::Op::ConstBool || inst.op == il::Op::ConstUndefined ||
            inst.op == il::Op::ConstNull || inst.op == il::Op::GlobalGet ||
            inst.op == il::Op::Box || inst.op == il::Op::Unbox) {
            return true;
        }
        auto it = useCount.find(inst.result);
        uint32_t uses = (it != useCount.end()) ? it->second : 0u;
        return isPureInlinableOp(inst.op) && uses <= 1;
    }

    std::string getGlobalName(uint32_t keyIndex) const {
        if (keyIndex < mod.keyConstants.size()) return mod.keyConstants[keyIndex];
        return "";
    }

    bool isMathValue(il::ValueId id) const {
        auto it = defInst.find(id);
        if (it == defInst.end()) return false;
        const auto* inst = it->second;
        return inst->op == il::Op::GlobalGet && getGlobalName(inst->keyIndex) == "Math";
    }

    bool formatInstExpr(const il::Instruction& inst, std::string& out, std::string* errOut = nullptr) {
        using Op = il::Op;
        auto opStr = [&](size_t idx) -> std::string {
            return (idx < inst.operands.size()) ? exprFor(inst.operands[idx]) : "undefined";
        };
        switch (inst.op) {
            case Op::ConstF64:
                out = formatF64Literal(inst.immF64);
                return true;
            case Op::ConstI32:
                out = (inst.immI32 < 0) ? ("(" + std::to_string(inst.immI32) + ")")
                                        : std::to_string(inst.immI32);
                return true;
            case Op::ConstBool:
                out = (inst.immI32 != 0) ? "true" : "false";
                return true;
            case Op::ConstUndefined:
                out = "undefined";
                return true;
            case Op::ConstNull:
                out = "null";
                return true;
            case Op::Box:
            case Op::Unbox:
                out = opStr(0);
                return true;
            case Op::Neg:
                out = "(-" + opStr(0) + ")";
                return true;
            case Op::ToInt32:
                out = "(" + opStr(0) + " | 0)";
                return true;
            case Op::NumTruthy:
                out = "Boolean(" + opStr(0) + ")";
                return true;
            case Op::Add:
                out = "(" + opStr(0) + " + " + opStr(1) + ")";
                return true;
            case Op::Sub:
                out = "(" + opStr(0) + " - " + opStr(1) + ")";
                return true;
            case Op::Mul:
                out = "(" + opStr(0) + " * " + opStr(1) + ")";
                return true;
            case Op::Div:
                out = "(" + opStr(0) + " / " + opStr(1) + ")";
                return true;
            case Op::Mod:
                out = "(" + opStr(0) + " % " + opStr(1) + ")";
                return true;
            case Op::Pow:
                out = "(" + opStr(0) + " ** " + opStr(1) + ")";
                return true;
            case Op::BitAnd:
                out = "(" + opStr(0) + " & " + opStr(1) + ")";
                return true;
            case Op::BitOr:
                out = "(" + opStr(0) + " | " + opStr(1) + ")";
                return true;
            case Op::BitXor:
                out = "(" + opStr(0) + " ^ " + opStr(1) + ")";
                return true;
            case Op::Shl:
                out = "(" + opStr(0) + " << " + opStr(1) + ")";
                return true;
            case Op::Shr:
                out = "(" + opStr(0) + " >> " + opStr(1) + ")";
                return true;
            case Op::UShr:
                out = "(" + opStr(0) + " >>> " + opStr(1) + ")";
                return true;
            case Op::CmpLt:
                out = "(" + opStr(0) + " < " + opStr(1) + ")";
                return true;
            case Op::CmpGt:
                out = "(" + opStr(0) + " > " + opStr(1) + ")";
                return true;
            case Op::CmpLe:
                out = "(" + opStr(0) + " <= " + opStr(1) + ")";
                return true;
            case Op::CmpGe:
                out = "(" + opStr(0) + " >= " + opStr(1) + ")";
                return true;
            case Op::CmpEq:
            case Op::StrictEq:
                out = "(" + opStr(0) + " === " + opStr(1) + ")";
                return true;
            case Op::CmpNe:
                out = "(" + opStr(0) + " !== " + opStr(1) + ")";
                return true;
            case Op::LooseEq:
                out = "(" + opStr(0) + " == " + opStr(1) + ")";
                return true;
            case Op::GlobalGet: {
                std::string g = getGlobalName(inst.keyIndex);
                if (g == "Math" || g == "Number" || g == "NaN" || g == "Infinity") {
                    out = g;
                    return true;
                }
                if (errOut) *errOut = "unsupported global get: " + g;
                return false;
            }
            case Op::PropGet: {
                std::string k = getGlobalName(inst.keyIndex);
                if (k == "length") {
                    out = opStr(0) + ".length";
                    return true;
                }
                if (!inst.operands.empty() && isMathValue(inst.operands[0]) && isSafeMathProp(k)) {
                    out = "Math." + k;
                    return true;
                }
                if (isValidJsIdent(k)) {
                    out = opStr(0) + "." + k;
                    return true;
                }
                if (errOut) *errOut = "unsupported prop.get: " + k;
                return false;
            }
            case Op::ElemGet:
                out = opStr(0) + "[" + opStr(1) + "]";
                return true;
            case Op::MethodCall: {
                std::string m = getGlobalName(inst.keyIndex);
                if (!inst.operands.empty() && isMathValue(inst.operands[0]) && isSafeMathMethod(m)) {
                    std::ostringstream ss;
                    ss << "Math." << m << "(";
                    for (size_t i = 1; i < inst.operands.size(); ++i) {
                        if (i > 1) ss << ", ";
                        ss << exprFor(inst.operands[i]);
                    }
                    ss << ")";
                    out = ss.str();
                    return true;
                }
                if (errOut) *errOut = "unsupported method.call: " + m;
                return false;
            }
            default:
                if (errOut) *errOut = "unsupported IL instruction in decompiler";
                return false;
        }
    }

    // Finds the earliest post-branch merge block reachable from both `b1` and `b2`
    // without following loop backedges.
    il::BlockId findMergeBlock(il::BlockId b1, il::BlockId b2, il::BlockId stopBlock) const {
        if (b1 == b2) return b1;
        auto collectReach = [&](il::BlockId start) {
            std::vector<il::BlockId> order;
            std::vector<uint8_t> vis(fn.blocks.size(), 0);
            std::vector<il::BlockId> q = {start};
            if (start < fn.blocks.size() && start != stopBlock) vis[start] = 1;
            for (size_t qi = 0; qi < q.size(); ++qi) {
                il::BlockId u = q[qi];
                if (u >= fn.blocks.size() || u == stopBlock) continue;
                order.push_back(u);
                for (il::BlockId s : cfg.succs(u)) {
                    if (dom.dominates(s, u)) continue; // skip backedge
                    if (s < fn.blocks.size() && !vis[s]) {
                        vis[s] = 1;
                        q.push_back(s);
                    }
                }
            }
            return std::pair{order, vis};
        };
        auto [ord1, vis1] = collectReach(b1);
        auto [ord2, vis2] = collectReach(b2);
        (void)ord2;
        for (il::BlockId candidate : ord1) {
            if (candidate != stopBlock && vis2[candidate]) return candidate;
        }
        return stopBlock;
    }

    void emitJumpArgs(const il::BlockTarget& tgt, std::ostringstream& body, int indent) {
        if (tgt.block >= fn.blocks.size()) return;
        const auto& params = fn.blocks[tgt.block].params;
        for (size_t i = 0; i < params.size() && i < tgt.args.size(); ++i) {
            body << std::string(static_cast<size_t>(indent), ' ')
                 << valName[params[i].id] << " = " << exprFor(tgt.args[i]) << ";\n";
        }
    }

    bool emitRegion(il::BlockId blkId,
                    il::BlockId stopBlock,
                    il::BlockId continueTarget,
                    uint32_t activeLoopIdx,
                    std::ostringstream& body,
                    int indent,
                    int depth,
                    std::string* errOut) {
        if (depth > 48) {
            if (errOut) *errOut = "nesting depth exceeded in decompiler";
            return false;
        }
        il::BlockId cur = blkId;
        while (cur != il::kNoBlock && cur != stopBlock) {
            if (cur >= fn.blocks.size()) return false;
            const auto& blk = fn.blocks[cur];
            std::string pad(static_cast<size_t>(indent), ' ');

            // Check if this block is a loop header we have not yet entered
            uint32_t li = loops.headedBy(cur);
            if (li != opt::kNoLoop && li != activeLoopIdx && !blk.instructions.empty() &&
                blk.instructions.back().op == il::Op::Branch) {
                // Emit header body & loop condition
                for (size_t idx = 0; idx + 1 < blk.instructions.size(); ++idx) {
                    const auto& inst = blk.instructions[idx];
                    if (inst.op == il::Op::ElemSet) {
                        body << pad << exprFor(inst.operands[0]) << "[" << exprFor(inst.operands[1])
                             << "] = " << exprFor(inst.operands[2]) << ";\n";
                        continue;
                    }
                    std::string rhs;
                    if (!formatInstExpr(inst, rhs, errOut)) return false;
                    if (!shouldInline(inst) && inst.result != il::kNoValue) {
                        std::string vname = "_t" + std::to_string(inst.result);
                        valName[inst.result] = vname;
                        emittedTempVars.insert(inst.result);
                        body << pad << "const " << vname << " = " << rhs << ";\n";
                    }
                }
                const auto& br = blk.instructions.back();
                const auto& lp = loops.loop(li);
                bool thenIn = lp.contains(br.target.block);
                bool elseIn = lp.contains(br.elseTarget.block);
                if (thenIn == elseIn) {
                    if (errOut) *errOut = "non-standard loop header branch";
                    return false;
                }
                std::string condExpr = exprFor(br.operands[0]);
                const auto& bodyTgt = thenIn ? br.target : br.elseTarget;
                const auto& exitTgt = thenIn ? br.elseTarget : br.target;
                if (!thenIn) condExpr = "!(" + condExpr + ")";

                body << pad << "while (" << condExpr << ") {\n";
                emitJumpArgs(bodyTgt, body, indent + 2);
                if (!emitRegion(bodyTgt.block, cur, cur, li, body, indent + 2, depth + 1, errOut)) {
                    return false;
                }
                body << pad << "}\n";
                emitJumpArgs(exitTgt, body, indent);
                cur = exitTgt.block;
                continue;
            }

            if (blk.instructions.empty()) return false;
            for (size_t idx = 0; idx + 1 < blk.instructions.size(); ++idx) {
                const auto& inst = blk.instructions[idx];
                if (inst.op == il::Op::ElemSet) {
                    body << pad << exprFor(inst.operands[0]) << "[" << exprFor(inst.operands[1])
                         << "] = " << exprFor(inst.operands[2]) << ";\n";
                    continue;
                }
                std::string rhs;
                if (!formatInstExpr(inst, rhs, errOut)) return false;
                if (!shouldInline(inst) && inst.result != il::kNoValue) {
                    std::string vname = "_t" + std::to_string(inst.result);
                    valName[inst.result] = vname;
                    emittedTempVars.insert(inst.result);
                    body << pad << "const " << vname << " = " << rhs << ";\n";
                }
            }

            const auto& term = blk.instructions.back();
            using Op = il::Op;
            if (term.op == Op::Ret) {
                if (term.operands.empty()) body << pad << "return;\n";
                else body << pad << "return " << exprFor(term.operands[0]) << ";\n";
                return true;
            }
            if (term.op == Op::Jump) {
                emitJumpArgs(term.target, body, indent);
                if (term.target.block == stopBlock) {
                    return true;
                }
                if (term.target.block == continueTarget) {
                    body << pad << "continue;\n";
                    return true;
                }
                cur = term.target.block;
                continue;
            }
            if (term.op == Op::Branch) {
                std::string condExpr = exprFor(term.operands[0]);
                il::BlockId merge = findMergeBlock(term.target.block, term.elseTarget.block, stopBlock);
                body << pad << "if (" << condExpr << ") {\n";
                emitJumpArgs(term.target, body, indent + 2);
                if (!emitRegion(term.target.block, merge, continueTarget, activeLoopIdx, body,
                                indent + 2, depth + 1, errOut)) {
                    return false;
                }
                body << pad << "} else {\n";
                emitJumpArgs(term.elseTarget, body, indent + 2);
                if (!emitRegion(term.elseTarget.block, merge, continueTarget, activeLoopIdx, body,
                                indent + 2, depth + 1, errOut)) {
                    return false;
                }
                body << pad << "}\n";
                cur = merge;
                continue;
            }
            if (errOut) *errOut = "unsupported block terminator in decompiler";
            return false;
        }
        return true;
    }
};

}  // namespace

bool decompileIlFunctionToJs(const il::Module& mod,
                             const il::Function& fn,
                             std::string& outJs,
                             std::string* errOut) {
    Decompiler dec(mod, fn);
    if (!dec.prepare(errOut)) return false;

    std::ostringstream body;
    if (!dec.emitRegion(0, il::kNoBlock, il::kNoBlock, opt::kNoLoop, body, 2, 0, errOut)) {
        return false;
    }

    std::ostringstream header;
    std::string fnName = !fn.displayName.empty() ? fn.displayName : fn.name;
    if (!isValidJsIdent(fnName)) fnName = "optFn";
    header << "function " << fnName << "(";
    uint32_t firstSrc = static_cast<uint32_t>(fn.firstSourceParam());
    for (size_t i = firstSrc; i < fn.params.size(); ++i) {
        if (i > firstSrc) header << ", ";
        header << dec.valName[static_cast<il::ValueId>(i)];
    }
    header << ") {\n";

    std::vector<il::ValueId> sortedParams(dec.blockParamIds.begin(), dec.blockParamIds.end());
    std::sort(sortedParams.begin(), sortedParams.end());
    for (il::ValueId pid : sortedParams) {
        header << "  let " << dec.valName[pid] << " = undefined;\n";
    }
    header << body.str() << "}\n";
    outJs = header.str();
    return true;
}

}  // namespace bronze::check

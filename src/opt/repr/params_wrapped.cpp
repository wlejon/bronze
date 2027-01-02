// Rule 2b: a block parameter of type f64 whose every use is `to.int32` (or an
// edge into another such parameter) becomes the i32 that conversion gives.
//
// `x ^= x << 13` round a loop makes an i32, hands it to the header as a Number
// and takes its low 32 bits again at the top. ToInt32 of the value on each edge
// is ToInt32 of the parameter, so the conversion moves to the edges, where on
// the way round it undoes the `i32.to_f64` there; the edge into the loop pays it
// once. No other use sees the parameter, so nothing is lost with the rest of
// the double, whatever it was.
//
// The parameter gets a NEW id: under its old one it would be G's variable, and
// an exit made later would hand G what is left of it (carriedParams).

#include <cstdint>
#include <vector>

#include "opt/core/cfg.h"
#include "opt/core/uses.h"
#include "opt/repr/phases.h"
#include "opt/repr/rewrite.h"

namespace bronze::opt::repr {

using il::Op;
using il::Type;

bool wrapInt32Params(PhaseContext& ctx) {
    il::Function& fn = ctx.fn;
    const DefUse defs(fn);
    const Cfg cfg(fn);
    const auto paramOf = [&](ValueId v) {
        const DefSite& d = defs.def(v);
        return d.kind == DefSite::Kind::BlockParam && defs.type(v) == Type::F64 && d.block != 0;
    };
    // The value a use passes on: the parameter of the block the edge enters.
    const auto passedTo = [&](const UseSite& u) {
        const il::Instruction& term = fn.blocks[u.block].instructions[u.inst];
        const il::BlockTarget& to = u.kind == UseSite::Kind::ThenArg ? term.target : term.elseTarget;
        return fn.blocks[to.block].params[u.slot].id;
    };

    std::vector<ValueId> params;
    std::vector<uint8_t> wraps(fn.valueCount, 0);
    for (BlockId b : cfg.rpo()) {
        for (const il::BlockParam& p : fn.blocks[b].params) {
            if (!paramOf(p.id) || defs.unused(p.id)) continue;
            params.push_back(p.id);
            wraps[p.id] = 1;
        }
    }
    if (params.empty()) return false;
    for (bool again = true; again;) {
        again = false;
        for (ValueId p : params) {
            if (!wraps[p]) continue;
            for (const UseSite& u : defs.uses(p)) {
                const il::Instruction& inst = fn.blocks[u.block].instructions[u.inst];
                const bool fine = u.kind == UseSite::Kind::Operand
                                      ? inst.op == Op::ToInt32 && inst.type == Type::I32 && inst.boxType == Type::F64
                                      : wraps[passedTo(u)] != 0;
                if (fine) continue;
                wraps[p] = 0;
                again = true;
                break;
            }
        }
    }
    // Worth it where an i32 comes in on some edge, itself or through another.
    std::vector<uint8_t> gains(fn.valueCount, 0);
    for (bool again = true; again;) {
        again = false;
        for (ValueId p : params) {
            if (!wraps[p] || gains[p]) continue;
            const DefSite& d = defs.def(p);
            for (const Edge& e : cfg.inEdges(d.block)) {
                const ValueId a = edgeArgs(fn, e)[d.index];
                const il::Instruction* from = defs.defInst(fn, a);
                const bool i32 = from != nullptr && (from->op == Op::I32ToF64 || (from->op == Op::UShr && from->type == Type::F64));
                if (!i32 && !(a < gains.size() && gains[a])) continue;
                gains[p] = 1;
                again = true;
                break;
            }
        }
    }

    std::vector<ValueId> fresh(fn.valueCount, kNoValue);
    bool any = false;
    for (ValueId p : params) {
        if (!gains[p]) continue;
        fresh[p] = newValue(fn);
        any = true;
    }
    if (!any) return false;

    EditPlan edits;
    std::vector<ValueId> replaced(fn.valueCount, kNoValue);
    for (ValueId p : params) {
        if (!gains[p]) continue;
        const DefSite d = defs.def(p);
        for (const Edge& e : cfg.inEdges(d.block)) {
            ValueId& arg = edgeTarget(fn, e)->args[d.index];
            if (arg < fresh.size() && fresh[arg] != kNoValue) {
                arg = fresh[arg];
                continue;
            }
            const il::Instruction* from = defs.defInst(fn, arg);
            if (from != nullptr && from->op == Op::I32ToF64) {
                arg = from->operands[0];
                continue;
            }
            const auto& insts = fn.blocks[e.from].instructions;
            il::Instruction conv;
            conv.type = Type::I32;
            conv.result = newValue(fn);
            conv.span = insts.back().span;
            conv.inlineScope = insts.back().inlineScope;
            if (from != nullptr && from->op == Op::UShr) {
                conv.op = Op::UShr;
                conv.operands = from->operands;
            } else {
                conv.op = Op::ToInt32;
                conv.boxType = Type::F64;
                conv.operands = {arg};
            }
            arg = conv.result;
            edits.insertBefore(e.from, insts.size() - 1, std::move(conv));
        }
        for (const UseSite& u : defs.uses(p)) {
            if (u.kind != UseSite::Kind::Operand) continue;
            const ValueId was = fn.blocks[u.block].instructions[u.inst].result;
            replaced[was] = fresh[p];
            fn.noteReplaced(was, fresh[p]);
            edits.remove(u.block, u.inst);
        }
        fn.blocks[d.block].params[d.index] = il::BlockParam{fresh[p], Type::I32};
        fn.carriedParams.push_back(fresh[p]);
        ++ctx.stats.paramsUnboxed;
    }
    edits.apply(fn);
    replaceAllUses(fn, replaced);
    return true;
}

}  // namespace bronze::opt::repr

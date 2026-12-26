#include "opt/core/remake.h"

namespace bronze::opt {

namespace {

bool isConstant(const il::Instruction& inst) {
    switch (inst.op) {
        case il::Op::ConstF64:
        case il::Op::ConstI32:
        case il::Op::ConstBool:
        case il::Op::ConstUndefined:
        case il::Op::ConstNull:
        case il::Op::ModuleEnvGet:   // set once, before anything reads it
            return true;
        default:
            return false;
    }
}

}  // namespace

std::vector<il::Instruction> remadeValue(const il::Function& fn, const DefUse& defs, ValueId v) {
    const il::Instruction* d = defs.defInst(fn, v);
    if (d && isConstant(*d)) return {*d};
    for (const UseSite& u : defs.uses(v)) {
        const il::Instruction& use = fn.blocks[u.block].instructions[u.inst];
        if (use.op != il::Op::ModuleEnvSet) continue;
        il::Instruction get;
        get.op = il::Op::ModuleEnvGet;
        get.type = il::Type::Dynamic;
        get.span = use.span;
        return {get};
    }
    if (d && d->op == il::Op::Box && d->operands.size() == 1) {
        const il::Instruction* of = defs.defInst(fn, d->operands[0]);
        if (of && isConstant(*of)) return {*of, *d};
    }
    return {};
}

}  // namespace bronze::opt

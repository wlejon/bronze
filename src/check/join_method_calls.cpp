#include "check/join_method_calls.h"

#include <algorithm>
#include <cstddef>
#include <vector>

namespace bronze::check {

namespace {

// The provers take a read of a property and a conversion to do nothing else
// (a getter they know of they follow as a call).
bool leavesMethods(const il::Instruction& inst) {
    using Op = il::Op;
    switch (inst.op) {
        case Op::PropGet: case Op::ElemGet: case Op::EnvGet: case Op::EnvGetTdz: case Op::ModuleEnvGet: case Op::GlobalGet:
        case Op::ConstF64: case Op::ConstI32: case Op::ConstBool: case Op::ConstNull: case Op::ConstUndefined:
        case Op::Box: case Op::Unbox: case Op::ToNumeric: case Op::ToInt32: case Op::Neg: case Op::BitNot:
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::Pow:
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr:
        case Op::RelLt: case Op::RelGt: case Op::RelLe: case Op::RelGe: case Op::StrictEq: case Op::LooseEq:
        case Op::TypeOf: case Op::TypeOfIs: case Op::IsNullish: case Op::ArrayLiteral: case Op::ObjectLiteral:
        case Op::CreateFunction: case Op::FunctionRef:
            return true;
        default:
            return false;
    }
}

size_t usesOf(const il::Function& fn, il::ValueId v) {
    size_t n = 0;
    const auto in = [&](const std::vector<il::ValueId>& vs) { n += static_cast<size_t>(std::count(vs.begin(), vs.end(), v)); };
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& i : b.instructions) {
            in(i.operands);
            in(i.target.args);
            in(i.elseTarget.args);
        }
    }
    return n;
}

}  // namespace

void joinMethodCalls(il::Module& mod) {
    for (il::Function& fn : mod.functions) {
        for (il::Block& block : fn.blocks) {
            auto& insts = block.instructions;
            for (size_t c = 0; c < insts.size(); ++c) {
                if (insts[c].op != il::Op::DynamicCall || insts[c].operands.size() < 2) continue;
                const il::ValueId method = insts[c].operands[0], recv = insts[c].operands[1];
                size_t r = c;
                while (r > 0 && insts[r - 1].result != method && leavesMethods(insts[r - 1])) --r;
                if (r == 0 || insts[r - 1].op != il::Op::PropGet || insts[r - 1].result != method ||
                    insts[r - 1].operands[0] != recv || usesOf(fn, method) != 1) {
                    continue;
                }
                const il::Instruction read = insts[--r];
                insts[c].op = il::Op::MethodCall;
                insts[c].keyIndex = read.keyIndex;
                insts[c].icIndex = read.icIndex;
                insts[c].operands.erase(insts[c].operands.begin());
                insts.erase(insts.begin() + static_cast<std::ptrdiff_t>(r));
                --c;
            }
        }
    }
}

}  // namespace bronze::check

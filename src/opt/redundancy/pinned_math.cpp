// PINNED MATH INTRINSIC LOWERING (deterministic, zero-guard):
// When `module.mathPinned` is true (lockdown froze `Math` and made the global
// binding read-only) and every argument to a 1- or 2-arg pure `Math.*` call
// (`imul`, `clz32`, `abs`, `floor`, `ceil`, `trunc`, `round`, `sign`,
// `fround`, `min`, `max`) is statically proven to be a JS Number, lower
// `method.call %Math, <key>, args...` directly to `math.*` + `box` without
// speculative guards or deopt exits.

#include "opt/redundancy/jobs.h"

#include <string_view>
#include <unordered_map>
#include <vector>

#include "opt/core/uses.h"

namespace bronze::opt::redundancy {

namespace {

bool isPinnedMathMethodReturningNumber(std::string_view m) noexcept {
    return m == "abs" || m == "min" || m == "max" || m == "imul" ||
           m == "clz32" || m == "sign" || m == "fround" || m == "trunc" ||
           m == "floor" || m == "ceil" || m == "round" || m == "sqrt" ||
           m == "sin" || m == "cos" || m == "tan" || m == "pow" ||
           m == "exp" || m == "log";
}

bool matchLowerableMathMethod(std::string_view m, size_t argc, il::Intrinsic& outIntr) noexcept {
    if (m == "imul" && argc == 2) { outIntr = il::Intrinsic::MathImul; return true; }
    if (m == "clz32" && argc == 1) { outIntr = il::Intrinsic::MathClz32; return true; }
    if (m == "abs" && argc == 1) { outIntr = il::Intrinsic::MathAbs; return true; }
    if (m == "floor" && argc == 1) { outIntr = il::Intrinsic::MathFloor; return true; }
    if (m == "ceil" && argc == 1) { outIntr = il::Intrinsic::MathCeil; return true; }
    if (m == "trunc" && argc == 1) { outIntr = il::Intrinsic::MathTrunc; return true; }
    if (m == "round" && argc == 1) { outIntr = il::Intrinsic::MathRound; return true; }
    if (m == "sign" && argc == 1) { outIntr = il::Intrinsic::MathSign; return true; }
    if (m == "fround" && argc == 1) { outIntr = il::Intrinsic::MathFround; return true; }
    if (m == "min" && argc == 2) { outIntr = il::Intrinsic::MathMin; return true; }
    if (m == "max" && argc == 2) { outIntr = il::Intrinsic::MathMax; return true; }
    return false;
}

bool isProvablyNumber(const il::Module& mod, const il::Function& fn, const DefUse& defs,
                      il::ValueId v, int depth, std::unordered_map<il::ValueId, bool>& memo) {
    if (v == il::kNoValue || depth <= 0) return false;
    if (auto it = memo.find(v); it != memo.end()) return it->second;
    const il::Type ty = defs.type(v);
    if (ty == il::Type::F64 || ty == il::Type::I32) {
        memo[v] = true;
        return true;
    }
    const il::Instruction* def = defs.defInst(fn, v);
    if (!def) {
        memo[v] = false;
        return false;
    }
    // Guard against cyclic phi/def traversal (shouldn't happen in SSA defs, defensive).
    memo[v] = false;
    bool ok = false;
    switch (def->op) {
        case il::Op::ConstF64:
        case il::Op::ConstI32:
        case il::Op::ToInt32:
        case il::Op::UnboxF64:
        case il::Op::UnboxI32:
        case il::Op::I32ToF64:
            ok = true;
            break;
        case il::Op::Box:
            if (!def->operands.empty() &&
                (def->boxType == il::Type::F64 || def->boxType == il::Type::I32)) {
                const il::Type innerTy = defs.type(def->operands[0]);
                ok = innerTy == il::Type::F64 || innerTy == il::Type::I32 ||
                     isProvablyNumber(mod, fn, defs, def->operands[0], depth - 1, memo);
            }
            break;
        case il::Op::MathFn:
            ok = (def->type == il::Type::F64 || def->type == il::Type::I32);
            break;
        case il::Op::MethodCall: {
            if (mod.mathPinned && !def->operands.empty() && def->keyIndex < mod.keyConstants.size()) {
                const il::Instruction* recv = defs.defInst(fn, def->operands[0]);
                if (recv && recv->op == il::Op::GlobalGet &&
                    recv->keyIndex < mod.keyConstants.size() &&
                    mod.keyConstants[recv->keyIndex] == "Math" &&
                    isPinnedMathMethodReturningNumber(mod.keyConstants[def->keyIndex])) {
                    ok = true;
                }
            }
            break;
        }
        case il::Op::BitOr:
        case il::Op::BitAnd:
        case il::Op::BitXor:
        case il::Op::Shl:
        case il::Op::Shr:
        case il::Op::UShr:
        case il::Op::Sub:
        case il::Op::Mul:
        case il::Op::Div:
        case il::Op::Mod:
            // In ECMA-262, mixing Number and BigInt throws TypeError; any normal
            // completion when at least one operand is a Number produces a JS Number.
            ok = def->operands.size() == 2 &&
                 (isProvablyNumber(mod, fn, defs, def->operands[0], depth - 1, memo) ||
                  isProvablyNumber(mod, fn, defs, def->operands[1], depth - 1, memo));
            break;
        case il::Op::Add:
            // Number + Number always produces a Number (never string concat or BigInt).
            ok = def->operands.size() == 2 &&
                 isProvablyNumber(mod, fn, defs, def->operands[0], depth - 1, memo) &&
                 isProvablyNumber(mod, fn, defs, def->operands[1], depth - 1, memo);
            break;
        case il::Op::Neg:
        case il::Op::BitNot:
        case il::Op::NumericStep:
            ok = def->operands.size() == 1 &&
                 isProvablyNumber(mod, fn, defs, def->operands[0], depth - 1, memo);
            break;
        default:
            ok = false;
            break;
    }
    memo[v] = ok;
    return ok;
}

}  // namespace

bool runPinnedMathLowering(JobContext& ctx) {
    if (!ctx.module.mathPinned) return false;
    const DefUse defs(ctx.fn);
    std::unordered_map<il::ValueId, bool> numMemo;

    // Pass 1 (read-only): identify eligible Math.* calls and safe intra-block,
    // no-ResumePoint Box(F64/I32) peelings before mutating any block so DefUse
    // indices remain valid and peeled values always dominate in resume twins.
    struct PlannedCall {
        il::Intrinsic intr = il::Intrinsic::MathAbs;
        std::vector<std::pair<il::ValueId, il::Type>> args;
    };
    std::unordered_map<const il::Instruction*, PlannedCall> planned;
    std::vector<uint8_t> blockHasPlanned(ctx.fn.blocks.size(), 0);
    for (size_t bIdx = 0; bIdx < ctx.fn.blocks.size(); ++bIdx) {
        const il::Block& blk = ctx.fn.blocks[bIdx];
        std::unordered_map<il::ValueId, std::pair<il::ValueId, il::Type>> boxedScalars;
        for (const il::Instruction& inst : blk.instructions) {
            if (inst.op == il::Op::ResumePoint) {
                // Never peel a Box across a ResumePoint: a resume twin only
                // carries values in the ResumePoint's state list, not the
                // unboxed operand of an earlier Box.
                boxedScalars.clear();
                continue;
            }
            if (inst.op == il::Op::Box && inst.operands.size() == 1 && inst.result != il::kNoValue &&
                (inst.boxType == il::Type::F64 || inst.boxType == il::Type::I32) &&
                defs.type(inst.operands[0]) == inst.boxType) {
                boxedScalars[inst.result] = {inst.operands[0], inst.boxType};
            }
            if (inst.op != il::Op::MethodCall || inst.type != il::Type::Dynamic ||
                inst.operands.size() < 2 || inst.keyIndex >= ctx.module.keyConstants.size()) {
                continue;
            }
            const il::Instruction* recv = defs.defInst(ctx.fn, inst.operands[0]);
            if (!recv || recv->op != il::Op::GlobalGet ||
                recv->keyIndex >= ctx.module.keyConstants.size() ||
                ctx.module.keyConstants[recv->keyIndex] != "Math") {
                continue;
            }
            il::Intrinsic intr = il::Intrinsic::MathAbs;
            const size_t argc = inst.operands.size() - 1;
            if (!matchLowerableMathMethod(ctx.module.keyConstants[inst.keyIndex], argc, intr)) {
                continue;
            }
            bool allNumeric = true;
            for (size_t k = 1; k < inst.operands.size(); ++k) {
                if (!isProvablyNumber(ctx.module, ctx.fn, defs, inst.operands[k], 12, numMemo)) {
                    allNumeric = false;
                    break;
                }
            }
            if (allNumeric) {
                PlannedCall pc;
                pc.intr = intr;
                pc.args.reserve(argc);
                for (size_t k = 1; k < inst.operands.size(); ++k) {
                    il::ValueId a = inst.operands[k];
                    il::Type aty = defs.type(a);
                    if (auto bit = boxedScalars.find(a); bit != boxedScalars.end()) {
                        a = bit->second.first;
                        aty = bit->second.second;
                    }
                    pc.args.push_back({a, aty});
                }
                planned[&inst] = std::move(pc);
                blockHasPlanned[bIdx] = 1;
            }
        }
    }
    if (planned.empty()) return false;

    // Pass 2: rewrite planned calls in place (preserving inst.result and Dynamic type).
    for (size_t bIdx = 0; bIdx < ctx.fn.blocks.size(); ++bIdx) {
        if (!blockHasPlanned[bIdx]) continue;
        il::Block& blk = ctx.fn.blocks[bIdx];
        std::vector<il::Instruction> out;
        out.reserve(blk.instructions.size() + 4);
        for (il::Instruction& inst : blk.instructions) {
            auto pit = planned.find(&inst);
            if (pit == planned.end()) {
                out.push_back(std::move(inst));
                continue;
            }
            const il::Intrinsic intr = pit->second.intr;
            const bool isIntIntr = (intr == il::Intrinsic::MathImul || intr == il::Intrinsic::MathClz32);
            std::vector<il::ValueId> mathArgs;
            mathArgs.reserve(pit->second.args.size());
            for (const auto& [origA, origTy] : pit->second.args) {
                il::ValueId a = origA;
                il::Type aty = origTy;
                if (isIntIntr) {
                    if (aty != il::Type::I32) {
                        il::Instruction conv;
                        conv.op = il::Op::ToInt32;
                        conv.type = il::Type::I32;
                        conv.boxType = aty;
                        conv.result = newValue(ctx.fn);
                        conv.operands = {a};
                        conv.span = inst.span;
                        conv.inlineScope = inst.inlineScope;
                        a = conv.result;
                        out.push_back(std::move(conv));
                    }
                } else {
                    if (aty == il::Type::I32) {
                        il::Instruction conv;
                        conv.op = il::Op::I32ToF64;
                        conv.type = il::Type::F64;
                        conv.result = newValue(ctx.fn);
                        conv.operands = {a};
                        conv.span = inst.span;
                        conv.inlineScope = inst.inlineScope;
                        a = conv.result;
                        out.push_back(std::move(conv));
                    } else if (aty == il::Type::Dynamic) {
                        il::Instruction unb;
                        unb.op = il::Op::UnboxF64;
                        unb.type = il::Type::F64;
                        unb.result = newValue(ctx.fn);
                        unb.operands = {a};
                        unb.span = inst.span;
                        unb.inlineScope = inst.inlineScope;
                        a = unb.result;
                        out.push_back(std::move(unb));
                    }
                }
                mathArgs.push_back(a);
            }

            const il::Type resType = isIntIntr ? il::Type::I32 : il::Type::F64;
            il::Instruction mf;
            mf.op = il::Op::MathFn;
            mf.type = resType;
            mf.immI32 = static_cast<int32_t>(intr);
            mf.result = newValue(ctx.fn);
            mf.operands = std::move(mathArgs);
            mf.span = inst.span;
            mf.inlineScope = inst.inlineScope;
            const il::ValueId mfRes = mf.result;
            out.push_back(std::move(mf));

            if (inst.result != il::kNoValue) {
                il::Instruction bx;
                bx.op = il::Op::Box;
                bx.type = il::Type::Dynamic;
                bx.boxType = resType;
                bx.result = inst.result;
                bx.operands = {mfRes};
                bx.span = inst.span;
                bx.inlineScope = inst.inlineScope;
                out.push_back(std::move(bx));
            }
        }
        blk.instructions = std::move(out);
    }
    return true;
}

}  // namespace bronze::opt::redundancy

#include "codegen-brass/il_to_brass_ast.h"
#include "abi/bronze_abi.h"
#include "codegen-brass/il2mir/il_abi.h"
#include "il/feedback_site.h"
#include "support/parallel.h"
#include "support/source.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace bronze::codegen {

static_assert(il2mir::kSlowSiteArms == bronze::il::kSlowSiteArms, "one slow site's indices, counted twice");
static_assert(il2mir::kHasOwnWrite == bronze::il::kHasOwnWrite && il2mir::kHasOwnNumber == bronze::il::kHasOwnNumber &&
                  il2mir::kHasOwnSlotShift == bronze::il::kHasOwnSlotShift,
              "shape.has_own's immediate is read alike on both sides");
static_assert(il2mir::kDenseDynamic == bronze::il::kDenseDynamic &&
                  il2mir::kDenseNumbers == bronze::il::kDenseNumbers &&
                  il2mir::kDenseIndexMask == bronze::il::kDenseIndexMask &&
                  il2mir::kElemLoadNumber == bronze::il::kElemLoadNumber &&
                  il2mir::kStoreNumber == bronze::il::kStoreNumber && il2mir::kStoreGrow == bronze::il::kStoreGrow,
              "the NUMBERS, Dynamic and StoreGrow forms of is.dense_array, elem.load and elem.store, named twice");
static_assert(il2mir::kShapeTurnArm == bronze::il::kShapeTurnArm && il2mir::kShapeTurnArm < il2mir::kSlowSiteArms &&
                  il2mir::kLastShapeArm == bronze::il::kLastShapeArm,
              "the shape turns' indices, named twice");
static_assert(il2mir::kCallCountArm == bronze::il::kCallCountArm, "a call's count, named twice");
static_assert(il2mir::kAllocCountArm == bronze::il::kAllocCountArm &&
                  il2mir::kAllocTenuredArm == bronze::il::kAllocTenuredArm,
              "an allocation site's counts, named twice");
static_assert(il2mir::kLoopCountOffset == bronze::il::kLoopCountOffset &&
                  il2mir::kLoopCountOffset < bronze::il::kFunctionSlowSites,
              "a function's loop count, named twice");

static_assert(il2mir::kLiteralElementWriteMode == static_cast<uint32_t>(il::kWriteLiteralElement),
              "the array literal element write mode is one number on both sides");
static_assert(il2mir::kDefineWriteMode == static_cast<uint32_t>(il::kWriteDefine),
              "the backend's define mode must be the IL's");

namespace {

constexpr il2mir::BronzeType mapType(il::Type t) noexcept {
    switch (t) {
        case il::Type::Void: return il2mir::BronzeType::Void;
        case il::Type::Bool: return il2mir::BronzeType::Bool;
        case il::Type::I32: return il2mir::BronzeType::I32;
        case il::Type::F64: return il2mir::BronzeType::F64;
        case il::Type::Str: return il2mir::BronzeType::Str;
        case il::Type::Dynamic: return il2mir::BronzeType::Dynamic;
        case il::Type::Ptr: return il2mir::BronzeType::Ptr;
    }
    return il2mir::BronzeType::Unknown;
}

il2mir::BronzeBlockTarget mapBlockTarget(const il::BlockTarget& target) {
    il2mir::BronzeBlockTarget bt;
    bt.block_id = target.block;
    bt.args = target.args;
    return bt;
}

struct LowerContext {
    const il::Module& module;
    const std::vector<std::string>& uniqueNames;
    const std::vector<LineTable>& lineTables;
    const std::string& fnName(size_t idx) const noexcept {
        if (idx < uniqueNames.size() && !uniqueNames[idx].empty()) {
            return uniqueNames[idx];
        }
        if (idx < module.functions.size()) {
            return module.functions[idx].name;
        }
        static const std::string kUnknownFn = "?";
        return kUnknownFn;
    }

    const std::string& keyString(uint32_t keyIndex) const noexcept {
        if (keyIndex < module.keyConstants.size()) {
            return module.keyConstants[keyIndex];
        }
        static const std::string kEmptyString;
        return kEmptyString;
    }
};

il2mir::BronzeInstruction lowerInstruction(const il::Instruction& inst, const LowerContext& ctx) {
    il2mir::BronzeInstruction out;
    out.result_id = (inst.result != il::kNoValue) ? inst.result : UINT32_MAX;
    out.result_type = mapType(inst.type);

    if (inst.op != il::Op::GlobalGet) {
        out.operands = inst.operands;
    }
    if (inst.op == il::Op::Jump) {
        out.target = mapBlockTarget(inst.target);
    } else if (inst.op == il::Op::Branch) {
        out.target = mapBlockTarget(inst.target);
        out.else_target = mapBlockTarget(inst.elseTarget);
    }

    // The (line, column) brass records as the instruction's debug location,
    // which is what an Error.stack frame reports (bronze_pc_entry).
    if ((inst.span.begin != 0 || inst.span.end != 0) && inst.span.file < ctx.lineTables.size()) {
        const SourceBuffer::LineCol lc = ctx.lineTables[inst.span.file].lineCol(inst.span.begin);
        out.line = lc.line;
        out.column = lc.column;
        out.file = inst.span.file;
    }
    out.slow_site = inst.slowSite;
    out.inline_scope = inst.inlineScope;

    switch (inst.op) {
        // --- Constants ---
        case il::Op::ConstF64:
            out.op = il2mir::BronzeOp::ConstF64;
            out.imm_f64 = inst.immF64;
            break;
        case il::Op::ConstI32:
            out.op = il2mir::BronzeOp::ConstI32;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ConstBool:
            out.op = il2mir::BronzeOp::ConstBool;
            out.imm_bool = (inst.immI32 != 0);
            break;
        case il::Op::ConstUndefined:
            out.op = il2mir::BronzeOp::ConstUndefined;
            break;
        case il::Op::ConstNull:
            out.op = il2mir::BronzeOp::ConstNull;
            break;
        case il::Op::ConstBigInt:
            out.op = il2mir::BronzeOp::ConstBigInt;
            out.string_literal = ctx.keyString(inst.keyIndex);
            break;

        // --- Arithmetic & String Operations ---
        case il::Op::Add: out.op = il2mir::BronzeOp::Add; break;
        case il::Op::ConcatBegin:
            out.op = il2mir::BronzeOp::ConcatBegin;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ConcatAppend: out.op = il2mir::BronzeOp::ConcatAppend; break;
        case il::Op::ConcatEnd: out.op = il2mir::BronzeOp::ConcatEnd; break;
        case il::Op::Sub:
            out.op = il2mir::BronzeOp::Sub;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::Neg: out.op = il2mir::BronzeOp::Neg; break;
        case il::Op::Mul: out.op = il2mir::BronzeOp::Mul; break;
        case il::Op::Div: out.op = il2mir::BronzeOp::Div; break;
        case il::Op::Mod: out.op = il2mir::BronzeOp::Mod; break;
        case il::Op::Pow: out.op = il2mir::BronzeOp::Pow; break;
        case il::Op::ToNumeric: out.op = il2mir::BronzeOp::ToNumeric; break;
        case il::Op::ToPropertyKey: out.op = il2mir::BronzeOp::ToPropertyKey; break;
        case il::Op::NumericStep:
            out.op = il2mir::BronzeOp::NumericStep;
            out.imm_i64 = (inst.immI32 > 0) ? 1 : -1;
            break;
        case il::Op::ToInt32:
            out.op = il2mir::BronzeOp::ToInt32;
            break;

        // --- Bitwise Operations ---
        case il::Op::BitAnd: out.op = il2mir::BronzeOp::BitAnd; break;
        case il::Op::BitOr: out.op = il2mir::BronzeOp::BitOr; break;
        case il::Op::BitXor: out.op = il2mir::BronzeOp::BitXor; break;
        case il::Op::Shl: out.op = il2mir::BronzeOp::Shl; break;
        case il::Op::Shr: out.op = il2mir::BronzeOp::Shr; break;
        case il::Op::UShr: out.op = il2mir::BronzeOp::UShr; break;
        case il::Op::BitNot: out.op = il2mir::BronzeOp::BitNot; break;

        // --- Comparisons & Predicates ---
        case il::Op::CmpLt: out.op = il2mir::BronzeOp::CmpLt; break;
        case il::Op::CmpGt: out.op = il2mir::BronzeOp::CmpGt; break;
        case il::Op::CmpLe: out.op = il2mir::BronzeOp::CmpLe; break;
        case il::Op::CmpGe: out.op = il2mir::BronzeOp::CmpGe; break;
        case il::Op::CmpEq: out.op = il2mir::BronzeOp::CmpEq; break;
        case il::Op::CmpNe: out.op = il2mir::BronzeOp::CmpNe; break;
        case il::Op::NumTruthy: out.op = il2mir::BronzeOp::NumTruthy; break;
        case il::Op::StrictEq:
            out.op = il2mir::BronzeOp::StrictEq;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::LooseEq: out.op = il2mir::BronzeOp::LooseEq; break;
        case il::Op::RelLt: out.op = il2mir::BronzeOp::RelLt; break;
        case il::Op::RelGt: out.op = il2mir::BronzeOp::RelGt; break;
        case il::Op::RelLe: out.op = il2mir::BronzeOp::RelLe; break;
        case il::Op::RelGe: out.op = il2mir::BronzeOp::RelGe; break;
        case il::Op::TypeOf: out.op = il2mir::BronzeOp::TypeOf; break;
        case il::Op::ToStr:
            static_assert(il2mir::kToStrKeepNumber == il::kToStrKeepNumber);
            out.op = il2mir::BronzeOp::ToStr;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::InstanceOf: out.op = il2mir::BronzeOp::InstanceOf; break;
        case il::Op::In: out.op = il2mir::BronzeOp::In; break;
        case il::Op::IsNullish: out.op = il2mir::BronzeOp::IsNullish; break;
        case il::Op::IsNumber: out.op = il2mir::BronzeOp::IsNumber; break;
        case il::Op::IsDenseArray:
            out.op = il2mir::BronzeOp::IsDenseArray;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::IsTypedArray:
            out.op = il2mir::BronzeOp::IsTypedArray;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::IsPlainArray: out.op = il2mir::BronzeOp::IsPlainArray; break;

        // --- Control Flow & Call Termination ---
        case il::Op::Ret: out.op = il2mir::BronzeOp::Ret; break;
        case il::Op::Throw: out.op = il2mir::BronzeOp::Throw; break;
        case il::Op::ExcTake: out.op = il2mir::BronzeOp::ExcTake; break;
        case il::Op::Jump: out.op = il2mir::BronzeOp::Jump; break;
        case il::Op::Branch: out.op = il2mir::BronzeOp::Branch; break;
        case il::Op::Call:
            out.op = il2mir::BronzeOp::Call;
            out.callee_name = ctx.fnName(inst.calleeIndex);
            out.env_hops = (inst.callEnvHops != il::Instruction::kNoEnvHops) ? inst.callEnvHops : UINT32_MAX;
            break;

        // --- Boxing / Unboxing ---
        case il::Op::Box:
            out.op = il2mir::BronzeOp::Box;
            out.box_type = mapType(inst.boxType);
            out.index = inst.keyIndex;
            if (inst.operands.empty()) {
                out.string_literal = 'k';
                out.string_literal += std::to_string(inst.keyIndex);
            }
            break;
        case il::Op::Unbox:
            out.op = il2mir::BronzeOp::Unbox;
            break;

        // --- Properties & Elements ---
        case il::Op::PropGet:
            out.op = il2mir::BronzeOp::PropGet;
            out.index = inst.keyIndex;
            out.depth = inst.icIndex;
            out.ic_index = inst.icIndex;
            break;
        case il::Op::SuperGet:
            out.op = il2mir::BronzeOp::SuperGet;
            out.index = inst.keyIndex;
            break;
        case il::Op::SuperSet:
            out.op = il2mir::BronzeOp::SuperSet;
            out.index = inst.keyIndex;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::PropSet:
            if (il::isDefineWrite(inst)) {
                // A definition keeps the key and its cache entry.
                out.op = il2mir::BronzeOp::PropDefine;
                out.imm_i64 = il2mir::kDefineWriteMode;
                out.index = inst.keyIndex;
                out.depth = inst.icIndex;
                out.ic_index = inst.icIndex;
                break;
            }
            out.op = il2mir::BronzeOp::PropSet;
            out.index = inst.keyIndex;
            out.depth = inst.icIndex;
            out.ic_index = inst.icIndex;
            out.imm_i64 = inst.immI32;
            break;
        // An elem.set's mode in index.
        case il::Op::ElemGet:
            out.op = il2mir::BronzeOp::ElemGet;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ElemSet:
            out.op = il::isDefineWrite(inst) ? il2mir::BronzeOp::ElemDefine : il2mir::BronzeOp::ElemSet;
            out.index = static_cast<uint32_t>(il::writeMode(inst));
            out.imm_i64 = inst.immI32 & ~il::kWriteModeMask;
            break;

        // --- Dynamic Calls & Objects ---
        case il::Op::DynamicCall:
            out.op = il2mir::BronzeOp::CallDynamic;
            out.param_count = inst.operands.size() >= 2 ? static_cast<uint32_t>(inst.operands.size() - 2) : 0;
            break;
        case il::Op::FunctionRef:
            out.op = il2mir::BronzeOp::FuncRef;
            out.callee_name = ctx.fnName(inst.calleeIndex);
            break;
        case il::Op::Construct:
            out.op = il2mir::BronzeOp::Construct;
            out.param_count = inst.operands.empty() ? 0 : static_cast<uint32_t>(inst.operands.size() - 1);
            break;
        case il::Op::CreateObject:
            out.op = il2mir::BronzeOp::CreateObject;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::CoroStart:
            out.op = il2mir::BronzeOp::CoroStart;
            out.callee_name = ctx.fnName(inst.calleeIndex);
            out.imm_i64 = inst.immI32;
            out.param_count = static_cast<uint32_t>(inst.operands.size());
            break;
        case il::Op::CoroSuspend:
            out.op = il2mir::BronzeOp::CoroSuspend;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::CoroMode: out.op = il2mir::BronzeOp::CoroMode; break;
        case il::Op::DynamicImport:
            out.op = il2mir::BronzeOp::DynamicImport;
            out.index = inst.keyIndex;
            out.string_literal = ctx.keyString(inst.keyIndex);
            break;
        case il::Op::ModuleNamespace: out.op = il2mir::BronzeOp::ModuleNamespace; break;
        case il::Op::ForInKeys:
            out.op = il2mir::BronzeOp::ForInKeys;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ForInGuard: out.op = il2mir::BronzeOp::ForInGuard; break;
        case il::Op::ForInSame: out.op = il2mir::BronzeOp::ForInSame; break;
        case il::Op::ForInLive: out.op = il2mir::BronzeOp::ForInLive; break;
        case il::Op::MethodDef:
            out.op = il2mir::BronzeOp::MethodDef;
            out.index = inst.keyIndex;
            break;
        case il::Op::MethodDefComputed: out.op = il2mir::BronzeOp::MethodDefComputed; break;
        case il::Op::AccessorDef:
            out.op = il2mir::BronzeOp::AccessorDef;
            out.index = inst.keyIndex;
            out.string_literal = ctx.keyString(inst.keyIndex);
            out.imm_bool = (inst.immI32 != 0);
            break;
        case il::Op::AccessorDefComputed:
            out.op = il2mir::BronzeOp::AccessorDefComputed;
            out.imm_bool = (inst.immI32 != 0);
            break;
        case il::Op::DefineOwnAttr:
            out.op = il2mir::BronzeOp::DefineOwnAttr;
            out.index = inst.keyIndex;
            out.string_literal = ctx.keyString(inst.keyIndex);
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::GetNewTarget: out.op = il2mir::BronzeOp::GetNewTarget; break;
        case il::Op::ImportMeta:
            out.op = il2mir::BronzeOp::ImportMeta;
            out.index = inst.keyIndex;
            out.string_literal = ctx.keyString(inst.keyIndex);
            break;
        case il::Op::SuperBase: out.op = il2mir::BronzeOp::SuperBase; break;
        case il::Op::SuperCall:
            out.op = il2mir::BronzeOp::SuperCall;
            out.param_count = inst.operands.size() >= 2 ? static_cast<uint32_t>(inst.operands.size() - 2) : 0;
            break;
        case il::Op::SuperCallSpread: out.op = il2mir::BronzeOp::SuperCallSpread; break;
        case il::Op::TemplateCached:
            out.op = il2mir::BronzeOp::TemplateCached;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::TemplateObject:
            out.op = il2mir::BronzeOp::TemplateObject;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::PropDelete:
            out.op = il2mir::BronzeOp::PropDelete;
            out.index = inst.keyIndex;
            out.string_literal = ctx.keyString(inst.keyIndex);
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ElemDelete:
            out.op = il2mir::BronzeOp::ElemDelete;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::GlobalGet:
            // A cached read: calls the per-key thunk that queries the module's cache slot.
            out.op = il2mir::BronzeOp::Call;
            out.index = inst.keyIndex;
            out.callee_name = globalReadThunkName(inst.keyIndex);
            break;
        case il::Op::ResolveName:
            out.op = il2mir::BronzeOp::NameResolve;
            out.string_literal = ctx.keyString(inst.keyIndex);
            out.index = (inst.immI32 != 0) ? 1 : 0;
            break;
        case il::Op::ImmutableAssign:
            out.op = il2mir::BronzeOp::ImmutableAssign;
            out.string_literal = ctx.keyString(inst.keyIndex);
            break;
        case il::Op::ClassExtend: out.op = il2mir::BronzeOp::ClassExtend; break;
        case il::Op::PrivateNew: out.op = il2mir::BronzeOp::PrivateNew; break;
        case il::Op::PrivateHas:
            out.op = il2mir::BronzeOp::PrivateHas;
            out.string_literal = ctx.keyString(inst.keyIndex);
            break;
        case il::Op::PrivateGet:
            out.op = il2mir::BronzeOp::PrivateGet;
            out.string_literal = ctx.keyString(inst.keyIndex);
            break;
        case il::Op::PrivateAdd: out.op = il2mir::BronzeOp::PrivateAdd; break;
        case il::Op::PrivateSet:
            out.op = il2mir::BronzeOp::PrivateSet;
            out.string_literal = ctx.keyString(inst.keyIndex);
            break;
        case il::Op::PrivateMisuse:
            out.op = il2mir::BronzeOp::PrivateMisuse;
            out.string_literal = ctx.keyString(inst.keyIndex);
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::IterOpen: out.op = il2mir::BronzeOp::IterOpen; break;
        case il::Op::AsyncIterOpen: out.op = il2mir::BronzeOp::AsyncIterOpen; break;
        case il::Op::AsyncIterNext: out.op = il2mir::BronzeOp::AsyncIterNext; break;
        case il::Op::AsyncIterClose:
            out.op = il2mir::BronzeOp::AsyncIterClose;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::DisposeOpen: out.op = il2mir::BronzeOp::DisposeOpen; break;
        case il::Op::DisposeAdd:
            out.op = il2mir::BronzeOp::DisposeAdd;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::DisposeSync:
            out.op = il2mir::BronzeOp::DisposeSync;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::DisposeAsync:
            out.op = il2mir::BronzeOp::DisposeAsync;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::IterStep: out.op = il2mir::BronzeOp::IterStep; break;
        case il::Op::IterValue: out.op = il2mir::BronzeOp::IterValue; break;
        case il::Op::IterClose:
            out.op = il2mir::BronzeOp::IterClose;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::IterRest: out.op = il2mir::BronzeOp::IterRest; break;
        case il::Op::IterDelegate: out.op = il2mir::BronzeOp::IterDelegate; break;
        case il::Op::PatternCheck:
            out.op = il2mir::BronzeOp::PatternCheck;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ArrayAppend: out.op = il2mir::BronzeOp::ArrayAppend; break;
        case il::Op::ArraySpread: out.op = il2mir::BronzeOp::ArraySpread; break;
        case il::Op::ObjectSpread: out.op = il2mir::BronzeOp::ObjectSpread; break;
        case il::Op::ObjectLitProto: out.op = il2mir::BronzeOp::ObjectLitProto; break;
        case il::Op::ObjectRest: out.op = il2mir::BronzeOp::ObjectRest; break;
        case il::Op::DynamicCallSpread: out.op = il2mir::BronzeOp::DynamicCallSpread; break;
        case il::Op::MethodCall:
            out.op = il2mir::BronzeOp::MethodCall;
            out.index = inst.keyIndex;
            out.depth = inst.icIndex;
            out.ic_index = inst.icIndex;
            out.imm_i64 = inst.immI32;
            out.param_count = inst.operands.size() > 1 ? static_cast<uint32_t>(inst.operands.size() - 1) : 0;
            break;
        case il::Op::ApplyArgs:
            out.op = il2mir::BronzeOp::ApplyArgs;
            out.index = inst.keyIndex;
            out.ic_index = inst.icIndex;
            out.param_count = inst.operands.size() > 3 ? static_cast<uint32_t>(inst.operands.size() - 3) : 0;
            break;
        case il::Op::MethodCallSpread:
            out.op = il2mir::BronzeOp::MethodCallSpread;
            out.index = inst.keyIndex;
            out.depth = inst.icIndex;
            out.ic_index = inst.icIndex;
            break;
        case il::Op::ConstructSpread: out.op = il2mir::BronzeOp::ConstructSpread; break;
        case il::Op::CreateArray:
            out.op = il2mir::BronzeOp::CreateArray;
            out.param_count = static_cast<uint32_t>(inst.immI32);
            break;
        case il::Op::CreateFunction:
            out.op = il2mir::BronzeOp::CreateFunc;
            out.callee_name = ctx.fnName(inst.calleeIndex);
            out.param_count = static_cast<uint32_t>(inst.immI32);
            break;
        case il::Op::EnvCreate:
            out.op = il2mir::BronzeOp::EnvCreate;
            out.param_count = static_cast<uint32_t>(inst.immI32);
            break;
        case il::Op::EnvGet:
            out.op = il2mir::BronzeOp::EnvGet;
            out.depth = inst.envDepth;
            out.index = inst.envIndex;
            break;
        case il::Op::EnvSet:
            out.op = il2mir::BronzeOp::EnvSet;
            out.depth = inst.envDepth;
            out.index = inst.envIndex;
            break;
        case il::Op::EnvInitTdz:
            out.op = il2mir::BronzeOp::EnvInitTdz;
            out.depth = inst.envDepth;
            out.index = inst.envIndex;
            break;
        case il::Op::EnvGetTdz:
            out.op = il2mir::BronzeOp::EnvGetTdz;
            out.depth = inst.envDepth;
            out.index = inst.envIndex;
            out.string_literal = ctx.keyString(inst.keyIndex);
            break;
        case il::Op::ModuleEnvSet: out.op = il2mir::BronzeOp::ModuleEnvSet; break;
        case il::Op::ModuleEnvGet: out.op = il2mir::BronzeOp::ModuleEnvGet; break;
        case il::Op::Print: out.op = il2mir::BronzeOp::Print; break;
        case il::Op::PrintErr: out.op = il2mir::BronzeOp::PrintErr; break;
        case il::Op::PrintSpread: out.op = il2mir::BronzeOp::PrintSpread; break;
        case il::Op::PrintSpreadErr: out.op = il2mir::BronzeOp::PrintSpreadErr; break;
        case il::Op::KeepAlive: out.op = il2mir::BronzeOp::KeepAlive; break;

        // --- Speculation (il_op.h) ---
        case il::Op::ResumePoint:
            out.op = il2mir::BronzeOp::ResumePoint;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::Leave:
            out.op = il2mir::BronzeOp::Leave;
            out.imm_i64 = inst.immI32;
            out.callee_name = ctx.fnName(inst.calleeIndex);
            out.index = inst.calleeIndex;
            break;
        case il::Op::ResumeCall:
            out.op = il2mir::BronzeOp::ResumeCall;
            out.imm_i64 = inst.immI32;
            out.callee_name = ctx.fnName(inst.calleeIndex);
            out.index = inst.calleeIndex;
            break;
        case il::Op::LoadShape: out.op = il2mir::BronzeOp::LoadShape; break;
        case il::Op::ShapeCell:
            out.op = il2mir::BronzeOp::ShapeCell;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::PtrEq: out.op = il2mir::BronzeOp::PtrEq; break;
        case il::Op::ShapeIn: out.op = il2mir::BronzeOp::ShapeIn; break;
        case il::Op::ShapeHasOwn:
            out.op = il2mir::BronzeOp::ShapeHasOwn;
            out.imm_i64 = inst.immI32;
            out.index = inst.keyIndex;
            break;
        case il::Op::ShapeLacks:
            out.op = il2mir::BronzeOp::ShapeLacks;
            out.index = inst.keyIndex;
            break;
        case il::Op::ShapeProto: out.op = il2mir::BronzeOp::ShapeProto; break;
        case il::Op::IsObject: out.op = il2mir::BronzeOp::IsObject; break;
        case il::Op::SlotLoad:
            out.op = il2mir::BronzeOp::SlotLoad;
            out.imm_i64 = inst.immI32 | (inst.boxType == il::Type::F64 ? il2mir::kSlotLoadNumber : 0);
            break;
        case il::Op::SlotStore:
            out.op = il2mir::BronzeOp::SlotStore;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::IsI32: out.op = il2mir::BronzeOp::IsI32; break;
        case il::Op::UnboxI32: out.op = il2mir::BronzeOp::UnboxI32; break;
        case il::Op::UnboxF64: out.op = il2mir::BronzeOp::UnboxF64; break;
        case il::Op::I32ToF64: out.op = il2mir::BronzeOp::I32ToF64; break;
        case il::Op::AddWouldOvf: out.op = il2mir::BronzeOp::AddWouldOvf; break;
        case il::Op::SubWouldOvf: out.op = il2mir::BronzeOp::SubWouldOvf; break;
        case il::Op::MulWouldOvf: out.op = il2mir::BronzeOp::MulWouldOvf; break;
        case il::Op::FnCodeIs:
            out.op = il2mir::BronzeOp::FnCodeIs;
            out.callee_name = ctx.fnName(inst.calleeIndex);
            out.index = inst.calleeIndex;
            break;
        case il::Op::FnEnv: out.op = il2mir::BronzeOp::FnEnv; break;
        case il::Op::ArrayLength: out.op = il2mir::BronzeOp::ArrayLength; break;
        case il::Op::ElemLoad:
            out.op = il2mir::BronzeOp::ElemLoad;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ElemStore:
            out.op = il2mir::BronzeOp::ElemStore;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::InBounds:
            out.op = il2mir::BronzeOp::InBounds;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::IsHole: out.op = il2mir::BronzeOp::IsHole; break;
        case il::Op::IsUninit: out.op = il2mir::BronzeOp::IsUninit; break;
        case il::Op::IsArray: out.op = il2mir::BronzeOp::IsArray; break;
        case il::Op::TypedLength: out.op = il2mir::BronzeOp::TypedLength; break;
        case il::Op::TypedLoad:
            out.op = il2mir::BronzeOp::TypedLoad;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::TypedStore:
            out.op = il2mir::BronzeOp::TypedStore;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::TypedAtomic:
            out.op = il2mir::BronzeOp::TypedAtomic;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::FnNativeIs:
            out.op = il2mir::BronzeOp::FnNativeIs;
            out.imm_i64 = inst.immI32;
            if (const il::IntrinsicInfo* info = il::intrinsicInfo(inst.immI32)) out.callee_name = info->native;
            break;
        case il::Op::MathFn:
            out.op = il2mir::BronzeOp::MathFn;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ObjectLiteral:
            out.op = il2mir::BronzeOp::ObjectLiteral;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ArrayLiteral: out.op = il2mir::BronzeOp::ArrayLiteral; break;
        case il::Op::FnConstructs: out.op = il2mir::BronzeOp::FnConstructs; break;
        case il::Op::FnInstanceShape: out.op = il2mir::BronzeOp::FnInstanceShape; break;
        case il::Op::CreateThis: out.op = il2mir::BronzeOp::CreateThis; break;
        case il::Op::ShapeStore: out.op = il2mir::BronzeOp::ShapeStore; break;
        case il::Op::ProtoCell:
            out.op = il2mir::BronzeOp::ProtoCell;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ProtoPublish:
            out.op = il2mir::BronzeOp::ProtoPublish;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::MemberCell:
            out.op = il2mir::BronzeOp::MemberCell;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::MemberClosure:
            out.op = il2mir::BronzeOp::MemberClosure;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::MemberPublish:
            out.op = il2mir::BronzeOp::MemberPublish;
            out.imm_i64 = inst.immI32;
            if (inst.immI32 >= 0 && static_cast<size_t>(inst.immI32) < ctx.module.memberCells.size() &&
                ctx.module.memberCells[inst.immI32].kind != il::Module::MemberKind::Absent &&
                ctx.module.memberCells[inst.immI32].kind != il::Module::MemberKind::Data) {
                out.index = ctx.module.memberCells[inst.immI32].callee;
                out.callee_name = ctx.fnName(out.index);
            }
            break;
        case il::Op::ConstructResult: out.op = il2mir::BronzeOp::ConstructResult; break;
        case il::Op::ConcatN: out.op = il2mir::BronzeOp::ConcatN; break;
        case il::Op::ArrayPush:
            out.op = il2mir::BronzeOp::ArrayPush;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::ArrayPop:
            out.op = il2mir::BronzeOp::ArrayPop;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::IsCollection:
            out.op = il2mir::BronzeOp::IsCollection;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::CollectionOp:
            out.op = il2mir::BronzeOp::CollectionOp;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::TypeOfIs:
            // il_lowering_ops.cpp lower_typeof_is numbers the kinds the same way.
            static_assert(il::kTypeOfUndefined == 0 && il::kTypeOfObject == 1 && il::kTypeOfBoolean == 2 &&
                          il::kTypeOfNumber == 3 && il::kTypeOfString == 4 && il::kTypeOfSymbol == 5 &&
                          il::kTypeOfBigInt == 6 && il::kTypeOfFunction == 7);
            out.op = il2mir::BronzeOp::TypeOfIs;
            out.imm_i64 = inst.immI32;
            break;
        case il::Op::StringLength:
            out.op = il2mir::BronzeOp::StringLength;
            break;
        case il::Op::StringCharCodeAt:
            out.op = il2mir::BronzeOp::StringCharCodeAt;
            break;
        case il::Op::StringInternProbe:
            out.op = il2mir::BronzeOp::StringInternProbe;
            break;
        case il::Op::IsPlainFunction:
            out.op = il2mir::BronzeOp::IsPlainFunction;
            break;
    }

    return out;
}

il2mir::BronzeFunction convertFunction(const il::Function& fn, size_t fnIdx,
                                       const std::vector<std::string>& uniqueNames, const LowerContext& ctx,
                                       std::vector<uint32_t>* globalReadKeys, bool skipBody = false);

} // namespace

std::string globalReadThunkName(uint32_t keyIndex) {
    return "__bronze_global_read_k" + std::to_string(keyIndex);
}

il2mir::BronzeModuleAST lowerToBrassAst(
    const il::Module& module,
    const std::vector<std::string>& uniqueNames,
    std::vector<uint32_t>* globalReadKeys,
    const DeferredBodies* deferred,
    size_t buildThreads
) {
    il2mir::BronzeModuleAST ast;
    ast.name = !module.name.empty() ? module.name : (!module.sourceFiles.empty() ? module.sourceFiles[0] : "");
    ast.source_files = module.sourceFiles;
    ast.functions.resize(module.functions.size());

    if (globalReadKeys) {
        globalReadKeys->clear();
    }

    // The module's own line index and not one built from `sourceTexts`,
    // which `--no-fn-source` has emptied by now.
    const std::vector<LineTable>& lineTables = module.lineTables;
    const LowerContext ctx{module, uniqueNames, lineTables};

    // Functions convert independently (the conversion reads the module and
    // writes only its own function), so modules with >= 64 functions split
    // across the bounded worker pool. Read keys are sorted and deduplicated
    // below, keeping output byte-identical at any thread count.
    const size_t count = module.functions.size();
    std::vector<uint8_t> superseded(count, 0);
    for (size_t i = 0; i < count; ++i) {
        const il::Function& f = module.functions[i];
        if (f.blocks.empty()) continue;
        if (f.isSpeculated() && f.speculatedFrom < count) superseded[f.speculatedFrom] = 1;
    }
    const size_t threads = count >= 64 ? threadsForWork(buildThreads, count, count, 64) : 1;
    std::vector<std::vector<uint32_t>> chunkKeys(threads);
    auto convertRange = [&](size_t chunk) {
        const size_t begin = count * chunk / threads;
        const size_t end = count * (chunk + 1) / threads;
        for (size_t fnIdx = begin; fnIdx < end; ++fnIdx) {
            const bool skipBody = deferred && fnIdx < deferred->deferred.size() && deferred->deferred[fnIdx] != 0;
            ast.functions[fnIdx] = convertFunction(module.functions[fnIdx], fnIdx, uniqueNames, ctx,
                                                   globalReadKeys ? &chunkKeys[chunk] : nullptr, skipBody);
            if (superseded[fnIdx] && !module.functions[fnIdx].isSpeculated() &&
                !module.functions[fnIdx].isOptimistic()) {
                ast.functions[fnIdx].superseded_generic = true;
            }
        }
    };
    if (threads == 1) {
        convertRange(0);
    } else {
        std::vector<size_t> chunks(threads);
        for (size_t t = 0; t < threads; ++t) chunks[t] = t;
        parallelForEach(chunks, threads, convertRange);
    }
    if (globalReadKeys) {
        for (const auto& keys : chunkKeys) globalReadKeys->insert(globalReadKeys->end(), keys.begin(), keys.end());
    }
    if (deferred) {
        for (size_t fnIdx = 0; fnIdx < count && fnIdx < deferred->deferred.size(); ++fnIdx) {
            if (!deferred->deferred[fnIdx]) continue;
            il2mir::BronzeFunction& bfn = ast.functions[fnIdx];
            bfn.body_deferred = true;
            for (const auto& [callee, params] : deferred->createFuncs[fnIdx]) {
                bfn.create_funcs.emplace_back(ctx.fnName(callee), params);
            }
        }
    }

    if (globalReadKeys && !globalReadKeys->empty()) {
        std::sort(globalReadKeys->begin(), globalReadKeys->end());
        globalReadKeys->erase(std::unique(globalReadKeys->begin(), globalReadKeys->end()),
                              globalReadKeys->end());
    }

    return ast;
}

il2mir::BronzeFunction lowerFunctionToBrassAst(const il::Module& module, const il::Function& fn, size_t fnIdx,
                                               const std::vector<std::string>& uniqueNames) {
    const LowerContext ctx{module, uniqueNames, module.lineTables};
    return convertFunction(fn, fnIdx, uniqueNames, ctx, nullptr);
}

namespace {

il2mir::BronzeFunction convertFunction(const il::Function& fn, size_t fnIdx,
                                       const std::vector<std::string>& uniqueNames, const LowerContext& ctx,
                                       std::vector<uint32_t>* globalReadKeys, bool skipBody) {
    {
        il2mir::BronzeFunction bfn;
        bfn.name = (fnIdx < uniqueNames.size() && !uniqueNames[fnIdx].empty())
                       ? uniqueNames[fnIdx]
                       : fn.name;
        bfn.return_type = (fn.returnType == il::Type::Bool)
                              ? il2mir::BronzeType::I32
                              : mapType(fn.returnType);
        bfn.is_exported = fn.isExported;
        bfn.is_import = fn.isExternal;
        bfn.coro_kind = fn.coroKind;
        for (const il::Function::InlineScope& scope : fn.inlineScopes) {
            il2mir::BronzeFunction::InlineScope out;
            out.callee = ctx.fnName(scope.callee);
            out.parent = scope.parent;
            if ((scope.call.begin != 0 || scope.call.end != 0) && scope.call.file < ctx.lineTables.size()) {
                const SourceBuffer::LineCol lc = ctx.lineTables[scope.call.file].lineCol(scope.call.begin);
                out.line = lc.line;
                out.column = lc.column;
                out.file = scope.call.file;
            }
            bfn.inline_scopes.push_back(std::move(out));
        }
        bfn.is_toplevel = (fn.descFlags & BRONZE_FN_DESC_TOPLEVEL) != 0;
        bfn.entry_slow_site = fn.entrySlowSite;
        // What the spent harvest saw of the function: never entered, or
        // entered too seldom and briefly to be hot (opt/speculate
        // Evidence::heat). Its sites lower to the runtime helpers alone and
        // brass compiles it for size (mir Function::is_cold): its time is
        // negligible either way. Without a harvest every function is
        // optimized.
        auto hasBackedgeLoop = [](const il::Function& f) -> bool {
            const size_t nb = f.blocks.size();
            if (nb == 0) return false;
            std::unordered_map<il::BlockId, size_t> idToIdx;
            idToIdx.reserve(nb);
            for (size_t bi = 0; bi < nb; ++bi) idToIdx[f.blocks[bi].id] = bi;
            std::vector<uint8_t> color(nb, 0);  // 0=unvisited, 1=on-stack, 2=done
            std::vector<std::pair<size_t, size_t>> stack;
            auto collectEdges = [&](size_t bi, std::vector<size_t>& out) {
                const auto& blk = f.blocks[bi];
                if (blk.handler != il::kNoBlock) {
                    if (auto it = idToIdx.find(blk.handler); it != idToIdx.end()) out.push_back(it->second);
                }
                if (blk.instructions.empty()) return;
                const auto& term = blk.instructions.back();
                if (term.op == il::Op::Jump) {
                    if (auto it = idToIdx.find(term.target.block); it != idToIdx.end()) out.push_back(it->second);
                } else if (term.op == il::Op::Branch) {
                    if (auto it = idToIdx.find(term.target.block); it != idToIdx.end()) out.push_back(it->second);
                    if (auto it = idToIdx.find(term.elseTarget.block); it != idToIdx.end()) out.push_back(it->second);
                }
            };
            std::vector<std::vector<size_t>> succs(nb);
            for (size_t bi = 0; bi < nb; ++bi) collectEdges(bi, succs[bi]);
            for (size_t start = 0; start < nb; ++start) {
                if (color[start] != 0) continue;
                color[start] = 1;
                stack.emplace_back(start, 0);
                while (!stack.empty()) {
                    auto& [u, ei] = stack.back();
                    if (ei == succs[u].size()) {
                        color[u] = 2;
                        stack.pop_back();
                        continue;
                    }
                    const size_t v = succs[u][ei++];
                    if (color[v] == 1) return true;
                    if (color[v] == 0) {
                        color[v] = 1;
                        stack.emplace_back(v, 0);
                    }
                }
            }
            return false;
        };
        const bool heatCold = fn.heat == il::Function::Heat::Never || fn.heat == il::Function::Heat::Entered;
        bfn.is_specialized = fn.isSpeculated() || fn.isOptimistic();
        bfn.is_hot = fn.heat == il::Function::Heat::Hot;
        bfn.cold = heatCold || (bfn.is_toplevel && !bfn.is_specialized && !hasBackedgeLoop(fn));
        // Counted by its index (BrassBackend::coldEntryCount), the table one
        // word a function of the module.
        if (heatCold && !fn.blocks.empty()) bfn.cold_entry = static_cast<uint32_t>(fnIdx);

        bfn.params.reserve(fn.params.size());
        for (size_t p = 0; p < fn.params.size(); ++p) {
            bfn.params.push_back({static_cast<uint32_t>(p), mapType(fn.params[p].type)});
        }

        if (fn.blocks.empty()) return bfn;
        if (skipBody) {
            if (globalReadKeys) {
                for (const auto& block : fn.blocks) {
                    for (const auto& inst : block.instructions) {
                        if (inst.op == il::Op::GlobalGet) globalReadKeys->push_back(inst.keyIndex);
                    }
                }
            }
            return bfn;
        }

        bfn.blocks.reserve(fn.blocks.size());
        for (const auto& block : fn.blocks) {
            il2mir::BronzeBlock bblk;
            bblk.id = block.id;
            bblk.handler_id = (block.handler != il::kNoBlock) ? block.handler : UINT32_MAX;
            bblk.cold = block.cold;

            bblk.params.reserve(block.params.size());
            for (const auto& p : block.params) {
                bblk.params.push_back({p.id, mapType(p.type)});
            }

            auto isGcFreeForYoungSlot = [](const il::Instruction& ins) -> bool {
                switch (ins.op) {
                    case il::Op::ConstI32:
                    case il::Op::ConstF64:
                    case il::Op::ConstBool:
                    case il::Op::ConstNull:
                    case il::Op::ConstUndefined:
                    case il::Op::UnboxI32:
                    case il::Op::UnboxF64:
                    case il::Op::I32ToF64:
                    case il::Op::IsObject:
                    case il::Op::IsNumber:
                    case il::Op::IsI32:
                    case il::Op::IsNullish:
                    case il::Op::IsHole:
                    case il::Op::LoadShape:
                    case il::Op::ShapeCell:
                    case il::Op::ShapeIn:
                    case il::Op::PtrEq:
                    case il::Op::ShapeStore:
                    case il::Op::SlotLoad:
                    case il::Op::SlotStore:
                    case il::Op::EnvGet:
                    case il::Op::ModuleEnvGet:
                    case il::Op::ResumePoint:
                        return true;
                    case il::Op::Box:
                        return ins.boxType == il::Type::F64 || ins.boxType == il::Type::I32 ||
                               ins.boxType == il::Type::Bool;
                    default:
                        return false;
                }
            };
            std::vector<il::ValueId> youngReceivers;
            bblk.instructions.reserve(block.instructions.size());
            for (const auto& inst : block.instructions) {
                if (globalReadKeys && inst.op == il::Op::GlobalGet) {
                    globalReadKeys->push_back(inst.keyIndex);
                }
                il2mir::BronzeInstruction lowered = lowerInstruction(inst, ctx);
                if (inst.op == il::Op::CreateObject || inst.op == il::Op::CreateThis) {
                    youngReceivers.clear();
                    const bool pretenured =
                        inst.slowSite != il::Instruction::kNoSlowSite &&
                        std::find(ctx.module.pretenureSites.begin(), ctx.module.pretenureSites.end(),
                                  inst.slowSite) != ctx.module.pretenureSites.end();
                    if (!pretenured && inst.result != il::kNoValue) {
                        youngReceivers.push_back(inst.result);
                    }
                } else if (inst.op == il::Op::SlotStore && !youngReceivers.empty() && !inst.operands.empty() &&
                           inst.immI32 >= 0 && inst.immI32 < BRONZE_ABI_OBJ_OVERFLOW_SLOT &&
                           std::find(youngReceivers.begin(), youngReceivers.end(), inst.operands[0]) !=
                               youngReceivers.end()) {
                    lowered.imm_i64 |= il2mir::kSlotStoreNoBarrier;
                } else if (!isGcFreeForYoungSlot(inst)) {
                    youngReceivers.clear();
                }
                bblk.instructions.push_back(std::move(lowered));
            }
            bfn.blocks.push_back(std::move(bblk));
        }

        return bfn;
    }
}

} // namespace

} // namespace bronze::codegen

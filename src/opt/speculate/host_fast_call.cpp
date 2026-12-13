#include "opt/speculate/host_fast_call.h"

#include <cassert>
#include <limits>

#include "abi/bronze_abi_layout.h"

namespace bronze::opt::speculate {

namespace {

il::Type ilTypeOfHostFast(abi::HostFastType t) {
    switch (t) {
        case abi::HostFastType::Void: return il::Type::Void;
        case abi::HostFastType::Bool: return il::Type::Bool;
        case abi::HostFastType::F64: return il::Type::F64;
        case abi::HostFastType::HostPtr:
        case abi::HostFastType::JsValue:
        case abi::HostFastType::Float32Array:
        case abi::HostFastType::Int32Array:
        case abi::HostFastType::Uint32Array:
        case abi::HostFastType::TypedArrayAny:
        case abi::HostFastType::Float64Array:
        case abi::HostFastType::Uint8Array:
        case abi::HostFastType::OptF64:
        case abi::HostFastType::OptBool: return il::Type::Dynamic;
    }
    return il::Type::Void;
}

int32_t typedArrayGuardKind(abi::HostFastType t) {
    switch (t) {
        case abi::HostFastType::Float32Array: return BRONZE_ABI_TA_KIND_FLOAT32;
        case abi::HostFastType::Float64Array: return BRONZE_ABI_TA_KIND_FLOAT64;
        case abi::HostFastType::Int32Array: return BRONZE_ABI_TA_KIND_INT32;
        case abi::HostFastType::Uint32Array: return BRONZE_ABI_TA_KIND_UINT32;
        case abi::HostFastType::Uint8Array: return BRONZE_ABI_TA_KIND_UINT8;
        case abi::HostFastType::TypedArrayAny: return il::kTypedArrayAnyKind;
        default: return -1;
    }
}

uint32_t findOrAddNativeImport(il::Module& module, const std::string& importName, const std::string& sig,
                               const std::string& fnPrefix, il::Type retType,
                               const std::vector<il::Type>& paramTypes) {
    for (const auto& imp : module.nativeImports) {
        if (imp.name == importName && imp.signature == sig) {
            return imp.functionIndex;
        }
    }
    const uint32_t importIdx = static_cast<uint32_t>(module.nativeImports.size());
    const uint32_t fnIdx = static_cast<uint32_t>(module.functions.size());
    il::Function decl;
    decl.name = fnPrefix + std::to_string(importIdx);
    decl.isExternal = true;
    decl.returnType = retType;
    for (size_t i = 0; i < paramTypes.size(); ++i) {
        decl.params.push_back({"p" + std::to_string(i), paramTypes[i]});
    }
    module.functions.push_back(std::move(decl));

    il::Module::NativeImport imp;
    imp.name = importName;
    imp.signature = sig;
    imp.functionIndex = fnIdx;
    module.nativeImports.push_back(std::move(imp));
    return fnIdx;
}

uint32_t internBrandUnwrapHelper(il::Module& module) {
    constexpr const char* kName = "__bronze_unwrap_host_brand_fast";
    for (uint32_t i = 0; i < module.functions.size(); ++i) {
        if (module.functions[i].name == kName) return i;
    }
    const uint32_t fnIdx = static_cast<uint32_t>(module.functions.size());
    il::Function decl;
    decl.name = kName;
    decl.isExternal = true;
    decl.returnType = il::Type::Dynamic;
    decl.params.push_back({"obj", il::Type::Dynamic});
    decl.params.push_back({"brand", il::Type::Dynamic});
    module.functions.push_back(std::move(decl));
    return fnIdx;
}

uint32_t internHostBrandImport(il::Module& module, const std::string& className) {
    return findOrAddNativeImport(module, "hostbrand " + className, "", "__bronze_host_brand_",
                                 il::Type::Dynamic, {});
}

uint32_t internHostFastImport(il::Module& module, const abi::HostFastDesc& desc) {
    std::vector<il::Type> params;
    if (desc.hasReceiver) params.push_back(il::Type::Dynamic);
    for (uint32_t i = 0; i < desc.paramCount; ++i) {
        params.push_back(ilTypeOfHostFast(desc.paramTypes[i]));
    }
    return findOrAddNativeImport(module, "hostfast " + desc.key, desc.signature, "__bronze_host_fast_",
                                 ilTypeOfHostFast(desc.returnType), params);
}

ValueId emitCallExternal(GuardBuilder& b, uint32_t calleeIdx, il::Type retType, std::vector<ValueId> operands) {
    il::Instruction call;
    call.op = il::Op::Call;
    call.type = retType;
    call.calleeIndex = calleeIdx;
    call.operands = std::move(operands);
    return b.emitInst(std::move(call));
}

}  // namespace

uint32_t internHostGenericImport(il::Module& module, const abi::HostFastDesc& desc) {
    return findOrAddNativeImport(module, "hostgeneric " + desc.key, "", "__bronze_host_generic_",
                                 il::Type::Dynamic, {});
}

ValueId emitHostFastCallValue(GuardBuilder& b, const abi::HostFastDesc& desc, ValueId receiver,
                              const std::vector<ValueId>& args, BlockId fallbackBlock) {
    il::Module& module = b.context().module;

    // 1. Guard/coerce all scalar and TypedArray arguments BEFORE unwrapping
    //    pointers so a failed argument guard transfers cleanly to `fallbackBlock`
    //    with zero side effects.
    std::vector<ValueId> coercedArgs;
    coercedArgs.reserve(desc.paramCount);
    std::vector<ValueId> owners;
    struct PendingHostPtrArg {
        size_t argIndex;
        ValueId boxed;
        const std::string* className;
    };
    std::vector<PendingHostPtrArg> pendingHostPtrs;
    for (uint32_t i = 0; i < desc.paramCount; ++i) {
        const abi::HostFastType pt = desc.paramTypes[i];
        const bool present = i < args.size();
        if (!present) {
            if (pt == abi::HostFastType::F64) {
                // Match embed_bind.h TypeCodec<double>::fromJs(undefined()) == NaN.
                coercedArgs.push_back(b.constF64(std::numeric_limits<double>::quiet_NaN()));
            } else if (pt == abi::HostFastType::Bool) {
                coercedArgs.push_back(b.emit(il::Op::ConstBool, il::Type::Bool, {}, 0));
            } else if (pt == abi::HostFastType::HostPtr) {
                // Missing required HostClass* argument must throw TypeError via generic path.
                b.jump(fallbackBlock, {});
                return b.constUndefined();
            } else {
                coercedArgs.push_back(b.constUndefined());
            }
            continue;
        }
        const ValueId a = args[i];
        const il::Type at = b.typeOf(a);
        if (pt == abi::HostFastType::F64) {
            if (at == il::Type::F64) {
                coercedArgs.push_back(a);
            } else if (at == il::Type::I32) {
                coercedArgs.push_back(b.emit(il::Op::I32ToF64, il::Type::F64, {a}));
            } else {
                const ValueId dynA = b.box(a);
                const BlockId next = b.newBlock();
                b.branch(b.emit(il::Op::IsNumber, il::Type::Bool, {dynA}), next, {}, fallbackBlock, {});
                b.moveTo(next);
                coercedArgs.push_back(b.emit(il::Op::UnboxF64, il::Type::F64, {dynA}));
            }
        } else if (pt == abi::HostFastType::OptF64) {
            const ValueId dynA = b.box(a);
            if (at != il::Type::F64 && at != il::Type::I32) {
                const BlockId chkUndef = b.newBlock();
                const BlockId next = b.newBlock();
                b.branch(b.emit(il::Op::IsNumber, il::Type::Bool, {dynA}), next, {}, chkUndef, {});
                b.moveTo(chkUndef);
                const ValueId isUndef =
                    b.emit(il::Op::StrictEq, il::Type::Bool, {dynA, b.constUndefined()},
                           il::kStrictEqInternedOrUndefRhs);
                b.branch(isUndef, next, {}, fallbackBlock, {});
                b.moveTo(next);
            }
            coercedArgs.push_back(dynA);
        } else if (pt == abi::HostFastType::OptBool) {
            coercedArgs.push_back(b.box(a));
        } else if (pt == abi::HostFastType::Bool) {
            if (at == il::Type::Bool) {
                coercedArgs.push_back(a);
            } else if (at == il::Type::F64) {
                coercedArgs.push_back(b.emit(il::Op::NumTruthy, il::Type::Bool, {a}));
            } else if (at == il::Type::I32) {
                coercedArgs.push_back(b.emit(il::Op::CmpNe, il::Type::Bool, {a, b.constI32(0)}));
            } else {
                coercedArgs.push_back(b.emit(il::Op::Unbox, il::Type::Bool, {b.box(a)}));
            }
        } else if (pt == abi::HostFastType::HostPtr) {
            const ValueId boxed = b.box(a);
            pendingHostPtrs.push_back({coercedArgs.size(), boxed, &desc.paramClasses[i]});
            coercedArgs.push_back(boxed);
            owners.push_back(boxed);
        } else if (const int32_t taKind = typedArrayGuardKind(pt); taKind >= 0) {
            const ValueId boxed = b.box(a);
            const BlockId next = b.newBlock();
            const ValueId ok = b.emit(il::Op::IsTypedArray, il::Type::Bool, {boxed}, taKind);
            b.branch(ok, next, {}, fallbackBlock, {});
            b.moveTo(next);
            coercedArgs.push_back(boxed);
            owners.push_back(boxed);
        } else {
            const ValueId boxed = b.box(a);
            coercedArgs.push_back(boxed);
            if (!desc.isNoexceptLeaf) owners.push_back(boxed);
        }
    }

    // 2. Unwrap receiver and HostClass* parameter handles inline (with cold subclass/cross-realm fallback).
    std::vector<ValueId> callOperands;
    callOperands.reserve(coercedArgs.size() + (desc.hasReceiver ? 1 : 0));
    uint32_t unwrapFnIdx = UINT32_MAX;
    if (desc.hasReceiver || !pendingHostPtrs.empty()) {
        unwrapFnIdx = internBrandUnwrapHelper(module);
    }
    if (desc.hasReceiver) {
        const uint32_t brandFnIdx = internHostBrandImport(module, desc.receiverClass);
        const ValueId brandTag = emitCallExternal(b, brandFnIdx, il::Type::Dynamic, {});
        const ValueId selfPtr = emitCallExternal(b, unwrapFnIdx, il::Type::Dynamic, {receiver, brandTag});
        callOperands.push_back(selfPtr);
        owners.push_back(receiver);
    }
    for (const PendingHostPtrArg& hp : pendingHostPtrs) {
        const uint32_t brandFnIdx = internHostBrandImport(module, *hp.className);
        const ValueId brandTag = emitCallExternal(b, brandFnIdx, il::Type::Dynamic, {});
        coercedArgs[hp.argIndex] = emitCallExternal(b, unwrapFnIdx, il::Type::Dynamic, {hp.boxed, brandTag});
    }
    for (ValueId v : coercedArgs) callOperands.push_back(v);

    // 3. Call the typed C-ABI fast thunk directly.
    const uint32_t fastFnIdx = internHostFastImport(module, desc);
    const il::Type retIlType = ilTypeOfHostFast(desc.returnType);
    const ValueId rawRet = emitCallExternal(b, fastFnIdx, retIlType, std::move(callOperands));

    // 4. Keep receiver (and non-leaf JsValue args) alive across the C++ call.
    if (!owners.empty()) {
        il::Instruction keep;
        keep.op = il::Op::KeepAlive;
        keep.type = il::Type::Void;
        keep.operands = std::move(owners);
        b.emitInst(std::move(keep));
    }

    // 5. Box return value to Dynamic (downstream redundancy/unboxing elides boxing when unused).
    switch (desc.returnType) {
        case abi::HostFastType::Void:
            return b.constUndefined();
        case abi::HostFastType::Bool:
        case abi::HostFastType::F64:
            return b.box(rawRet);
        case abi::HostFastType::HostPtr:
        case abi::HostFastType::JsValue:
            return rawRet;
        case abi::HostFastType::Float32Array:
        case abi::HostFastType::Int32Array:
        case abi::HostFastType::Uint32Array:
        case abi::HostFastType::TypedArrayAny:
        case abi::HostFastType::Float64Array:
        case abi::HostFastType::Uint8Array:
        case abi::HostFastType::OptF64:
        case abi::HostFastType::OptBool:
            return b.constUndefined();
    }
    return b.constUndefined();
}

}  // namespace bronze::opt::speculate

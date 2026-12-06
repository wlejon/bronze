#include "codegen-brass/host_fast_thunks.h"

#include <cstdint>
#include <string>

#include <brass/mir/builder.hpp>
#include <brass/mir/runtime_symbols.hpp>

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_handle.h"
#include "abi/bronze_host_fast.h"
#include "codegen-brass/brass_backend_sections.h"
#include "runtime/host_fast_registry.h"

namespace bronze::codegen {

namespace {

brass::Value* moduleDataAddr(brass::Builder& b, const std::string& entrySymbol,
                             const std::string& sym, bool perThread) {
    brass::Value* base = b.build_func_addr(sym);
    if (!perThread) return base;
    brass::Module* mod = b.current_block()->parent()->parent();
    brass::Value* tls = (mod && mod->pinned_tls_register())
                            ? b.build_pinned_tls_read()
                            : b.build_call("bronze_tls_block_addr", brass::Type::i64(), {});
    brass::Value* slotCell = b.build_func_addr(moduleSymbolName(entrySymbol, "__bronze_module_slot"));
    brass::Value* slot = b.build_load(brass::Type::i64(), slotCell, 0);
    brass::Value* deltas = b.build_load(brass::Type::ptr(), tls, BRONZE_TLS_MODULE_DELTAS_OFF);
    brass::Value* off = b.build_shl(slot, b.build_iconst_i64(3));
    brass::Value* delta = b.build_load(brass::Type::i64(), b.build_add(deltas, off), 0);
    return b.build_add(base, delta);
}

}  // namespace

void ensureHostBrandUnwrapHelper(brass::Module& mod) {
    constexpr const char* kName = "__bronze_unwrap_host_brand_fast";
    brass::Function* fn = mod.get_function(kName);
    if (fn && !fn->blocks().empty()) return;
    if (!fn) {
        bool needed = mod.has_external_symbol(kName);
        if (!needed) {
            for (const brass::Function* f : mod.functions()) {
                if (!f) continue;
                for (const brass::BasicBlock* bb : f->blocks()) {
                    if (!bb) continue;
                    for (const brass::Instruction* inst : *bb) {
                        if (inst && inst->symbol() == kName) {
                            needed = true;
                            break;
                        }
                    }
                    if (needed) break;
                }
                if (needed) break;
            }
        }
        if (!needed) return;
        fn = mod.create_function(kName, brass::Type::i64(), {brass::Type::i64(), brass::Type::i64()});
    }

    mod.add_external_symbol("bronze_unwrap_host_brand_slow");
    mod.add_external_symbol("bronze_tls_block_addr");

    brass::Builder b(mod);
    b.set_function(fn);
    brass::BasicBlock* entry = b.append_block("entry");
    brass::BasicBlock* chkHandle = b.append_block("chk_handle");
    brass::BasicBlock* chkRealm = b.append_block("chk_realm");
    brass::BasicBlock* fastOk = b.append_block("fast_ok");
    brass::BasicBlock* slow = b.append_block("slow");
    slow->set_cold();

    brass::Value* objBits = b.add_block_param(entry, brass::Type::i64());
    brass::Value* brandTag = b.add_block_param(entry, brass::Type::i64());

    b.position_at_end(entry);
    constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << 48;
    brass::Value* ptrBits = b.build_xor(objBits, b.build_iconst_i64(static_cast<int64_t>(kObjectTagBits)));
    brass::Value* isObj = b.build_ult(ptrBits, b.build_iconst_i64(int64_t{1} << 48));
    b.build_br_if(isObj, chkHandle, slow);

    b.position_at_end(chkHandle);
    brass::Value* sz = b.build_load(brass::Type::i32(), ptrBits, 4);
    brass::Value* szOk = b.build_eq(sz, b.build_iconst_i32(static_cast<int32_t>(BRONZE_ABI_HANDLE_SIZE_BYTES)));
    brass::Value* magic = b.build_load(brass::Type::i64(), ptrBits, BRONZE_ABI_HANDLE_BRAND_MAGIC_OFF);
    brass::Value* magicOk =
        b.build_eq(magic, b.build_iconst_i64(static_cast<int64_t>(BRONZE_ABI_HANDLE_BRAND_BITS)));
    brass::Value* tag = b.build_load(brass::Type::i64(), ptrBits, BRONZE_ABI_HANDLE_CLASS_TAG_OFF);
    brass::Value* tagOk = b.build_eq(tag, brandTag);
    brass::Value* hdrOk = b.build_and(szOk, b.build_and(magicOk, tagOk));
    b.build_br_if(hdrOk, chkRealm, slow);

    b.position_at_end(chkRealm);
    brass::Value* realm = b.build_load(brass::Type::i32(), ptrBits, BRONZE_ABI_HANDLE_REALM_SLOT_OFF);
    brass::Value* realmZero = b.build_eq(realm, b.build_iconst_i32(0));
    brass::Value* tls = mod.pinned_tls_register()
                            ? b.build_pinned_tls_read()
                            : b.build_call("bronze_tls_block_addr", brass::Type::i64(), {});
    brass::Value* curRealm = b.build_load(brass::Type::i32(), tls, BRONZE_TLS_REALM_SLOT_OFF);
    brass::Value* realmMatch = b.build_or(realmZero, b.build_eq(realm, curRealm));
    brass::Value* data = b.build_load(brass::Type::i64(), ptrBits, BRONZE_ABI_HANDLE_DATA_OFF);
    brass::Value* nonNull = b.build_ne(data, b.build_iconst_i64(0));
    b.build_br_if(b.build_and(realmMatch, nonNull), fastOk, slow);

    b.position_at_end(fastOk);
    b.build_ret(data);

    b.position_at_end(slow);
    brass::Value* slowPtr = b.build_call("bronze_unwrap_host_brand_slow", brass::Type::i64(), {objBits, brandTag});
    b.build_ret(slowPtr);

    fn->rebuild_cfg_predecessors();
}

bool tryEmitHostFastImportThunk(brass::Module& mod, const il::Module::NativeImport& imp,
                                const il::Function& decl, brass::Function* thunk,
                                const std::vector<brass::Type>& paramTypes, brass::Type retType,
                                const std::string& entrySymbol, const std::string& importsSymbol,
                                int32_t slotOffset, bool perThread, bool inProcess, size_t importIndex,
                                std::vector<std::pair<std::string, void*>>* extraSymbols) {
    const bool isHostGeneric = imp.name.rfind("hostgeneric ", 0) == 0;
    const bool isHostBrand = imp.name.rfind("hostbrand ", 0) == 0;
    const bool isHostFast = imp.name.rfind("hostfast ", 0) == 0;
    if (!isHostGeneric && !isHostBrand && !isHostFast) return false;

    brass::Builder b(mod);
    b.set_function(thunk);
    brass::BasicBlock* entry = b.append_block("entry");
    std::vector<brass::Value*> args;
    args.reserve(paramTypes.size());
    for (const auto& t : paramTypes) {
        args.push_back(b.add_block_param(entry, t));
    }
    b.position_at_end(entry);

    if (isHostGeneric) {
        const std::string key = imp.name.substr(12);
        abi::HostFastDesc desc;
        if (inProcess && runtime::rtLookupHostFastDesc(key, desc) && desc.genericCodePtr) {
            b.build_ret(b.build_iconst_i64(static_cast<int64_t>(reinterpret_cast<uintptr_t>(desc.genericCodePtr))));
        } else {
            brass::Value* table = moduleDataAddr(b, entrySymbol, importsSymbol, perThread);
            b.build_ret(b.build_load(brass::Type::i64(), table, slotOffset));
        }
        thunk->rebuild_cfg_predecessors();
        return true;
    }

    if (isHostBrand) {
        const std::string cls = imp.name.substr(10);
        const uint64_t tag = inProcess ? runtime::rtLookupHostBrandByName(cls) : 0;
        if (inProcess && tag != 0) {
            b.build_ret(b.build_iconst_i64(static_cast<int64_t>(tag)));
        } else {
            brass::Value* table = moduleDataAddr(b, entrySymbol, importsSymbol, perThread);
            b.build_ret(b.build_load(brass::Type::i64(), table, slotOffset));
        }
        thunk->rebuild_cfg_predecessors();
        return true;
    }

    // isHostFast: direct typed C-ABI call to the registered C++ fast thunk.
    const std::string key = imp.name.substr(9);
    abi::HostFastDesc desc;
    brass::Value* result = nullptr;
    if (inProcess && extraSymbols && runtime::rtLookupHostFastDesc(key, desc) && desc.fastFnPtr) {
        const std::string sym = "__bronze_hostfast_direct_" + std::to_string(importIndex);
        if (desc.isNoexceptLeaf) {
            mod.add_symbol_role(sym, brass::SymbolRole::NoCollect);
        } else {
            mod.add_external_symbol(sym);
        }
        extraSymbols->emplace_back(sym, desc.fastFnPtr);
        result = b.build_call(sym, retType, brass::Span<brass::Value* const>(args.data(), args.size()));
    } else {
        brass::Value* table = moduleDataAddr(b, entrySymbol, importsSymbol, perThread);
        brass::Value* callee = b.build_load(brass::Type::ptr(), table, slotOffset);
        result = b.build_call_indirect(callee, retType,
                                       brass::Span<brass::Value* const>(args.data(), args.size()));
    }

    if (retType.is_void()) {
        b.build_ret_void();
    } else if (decl.returnType == il::Type::Bool) {
        b.build_ret(b.build_and(result, b.build_iconst_i32(1)));
    } else {
        b.build_ret(result);
    }
    thunk->rebuild_cfg_predecessors();
    return true;
}

}  // namespace bronze::codegen

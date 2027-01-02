#include "codegen-brass/brass_backend.h"
#include "codegen-brass/brass_backend_debug.h"
#include "codegen-brass/brass_backend_sections.h"
#include "codegen-brass/brass_fn_cache.h"
#include "codegen-brass/cold_companion.h"
#include "codegen-brass/deopt_sites.h"
#include "codegen-brass/elem_cells.h"
#include "codegen-brass/host_fast_thunks.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "codegen-brass/mir_extract.h"
#include "codegen-brass/module_tables.h"
#include "codegen-brass/native_mir_fusion.h"
#include "codegen-brass/size_report.h"

#include "abi/bronze_abi.h"
#include "il/feedback_site.h"
#include "il/serialize.h"
#include "support/deflate.h"
#include "support/timings.h"

#include <brass/brass.hpp>
#include <brass/core/leave_behind.hpp>
#include <brass/codegen/jit_exec.hpp>
#include "codegen-brass/il2mir/il_pipeline.h"
#include "codegen-brass/il2mir/il_translator.h"
#include <brass/object/coff_writer.hpp>
#include <brass/object/elf_writer.hpp>
#include <brass/object/macho_writer.hpp>
#include <brass/object/object_writer.hpp>
#include <brass/target/host_cpu.hpp>
#include <brass/target/target.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace bronze {

namespace {

std::string sanitizeFunctionName(std::string_view name) {
    std::string s;
    s.reserve(name.size());
    for (char c : name) {
        s.push_back(c == ' ' ? '_' : c);
    }
    return s;
}

}  // namespace

std::vector<std::string> computeUniqueFunctionNames(const il::Module& module) {
    const size_t numFns = module.functions.size();
    std::vector<std::string> uniqueNames(numFns);
    std::unordered_map<std::string, size_t> nameCounts;
    nameCounts.reserve(numFns);

    for (const auto& fn : module.functions) {
        nameCounts[sanitizeFunctionName(fn.name)]++;
    }

    std::unordered_set<std::string> usedNames;
    usedNames.reserve(numFns);

    for (size_t i = 0; i < numFns; ++i) {
        const auto& fn = module.functions[i];
        if (fn.isEntryPoint || (fn.name == "main" && nameCounts["main"] == 1)) {
            uniqueNames[i] = "main";
            usedNames.insert("main");
        }
    }

    for (size_t i = 0; i < numFns; ++i) {
        if (!uniqueNames[i].empty()) continue;
        const auto& fn = module.functions[i];
        std::string sName = sanitizeFunctionName(fn.name);
        if (nameCounts[sName] == 1 && !usedNames.contains(sName)) {
            usedNames.insert(sName);
            uniqueNames[i] = std::move(sName);
        } else {
            std::string uname = sName + "$" + std::to_string(i);
            usedNames.insert(uname);
            uniqueNames[i] = std::move(uname);
        }
    }

    return uniqueNames;
}

namespace {


// The calling thread's address of one of the module's writable tables
// (bronze_abi.h, bronze_module_instance): the image symbol plus the thread's
// delta, read from `module_deltas[*__bronze_module_slot]` through the pinned
// TLS register, exactly as brass's lowering reads it for the functions it
// lowers. The thunks here are only ever called from compiled code of this
// module on a thread that already ran its entry, so the slot is registered.
brass::Value* moduleDataAddr(brass::Builder& b, const std::string& entrySymbol,
                             const std::string& tableSym, bool perThread) {
    brass::Value* addr = b.build_func_addr(tableSym);
    if (!perThread) return addr;
    brass::Value* tls = b.build_pinned_tls_read();
    brass::Value* deltas = b.build_load(brass::Type::i64(), tls, BRONZE_TLS_MODULE_DELTAS_OFF);
    brass::Value* slotCell = b.build_func_addr(codegen::moduleSymbolName(entrySymbol, "__bronze_module_slot"));
    brass::Value* slot = b.build_load(brass::Type::i64(), slotCell, 0);
    brass::Value* entry = b.build_add(deltas, b.build_shl(slot, b.build_iconst_i64(3)));
    brass::Value* delta = b.build_load(brass::Type::i64(), entry, 0);
    return b.build_add(addr, delta);
}

void emitGlobalReadThunks(brass::Module& mod, const std::string& entrySymbol,
                          const std::vector<uint32_t>& globalReadKeys, bool perThread) {
    if (globalReadKeys.empty()) return;

    const std::string globalCacheSym = codegen::moduleSymbolName(entrySymbol, "__bronze_global_cache");
    const std::string keyMapSym = codegen::moduleSymbolName(entrySymbol, "__bronze_key_map");
    const auto globalCacheCount = static_cast<int64_t>(globalReadKeys.size());

    mod.add_external_symbol(globalCacheSym);
    mod.add_external_symbol("bronze_global_get_cached");

    for (size_t slot = 0; slot < globalReadKeys.size(); ++slot) {
        const uint32_t key = globalReadKeys[slot];
        brass::Function* thunk = mod.create_function(codegen::globalReadThunkName(key), brass::Type::i64());
        brass::Builder b(mod);
        b.set_function(thunk);

        brass::BasicBlock* entry = b.append_block("entry");
        brass::BasicBlock* hit = b.append_block("hit");
        brass::BasicBlock* miss = b.append_block("miss");

        b.position_at_end(entry);
        brass::Value* cells = moduleDataAddr(b, entrySymbol, globalCacheSym, perThread);
        brass::Value* cached = b.build_load(brass::Type::i64(), cells, static_cast<int32_t>(slot * sizeof(uint64_t)));
        brass::Value* hole = b.build_iconst_i64(static_cast<int64_t>(BRONZE_ABI_HOLE_BITS));
        brass::Value* isHole = b.build_eq(cached, hole);
        b.build_br_if(isHole, miss, hit);

        b.position_at_end(hit);
        b.build_ret(cached);

        b.position_at_end(miss);
        brass::Value* keyMap = b.build_func_addr(keyMapSym);
        brass::Value* keyId = b.build_load(brass::Type::i32(), keyMap, static_cast<int32_t>(key * sizeof(uint32_t)));
        brass::Value* count = b.build_iconst_i64(globalCacheCount);
        brass::Value* slotVal = b.build_iconst_i32(static_cast<int32_t>(slot));
        brass::Value* resolved = b.build_call("bronze_global_get_cached", brass::Type::i64(), {keyId, cells, count, slotVal});
        b.build_ret(resolved);

        thunk->rebuild_cfg_predecessors();
    }
}

void emitNativeImportThunks(brass::Module& mod, const il::Module& module,
                            const std::string& entrySymbol, bool perThread, bool inProcess) {
    const auto& imports = module.nativeImports;
    if (imports.empty()) return;

    const std::string importsSymbol = entrySymbol + "_native_imports";
    mod.add_external_symbol(importsSymbol);
    mod.add_external_symbol("bronze_native_bind");
    mod.add_external_symbol("bronze_native_unbound");
    mod.add_external_symbol("bronze_native_buffer_slot");
    mod.add_external_symbol("bronze_native_buffer_wrap");
    mod.add_external_symbol("bronze_native_buffer_abandon");

    codegen::ensureHostBrandUnwrapHelper(mod);
    for (size_t i = 0; i < imports.size(); ++i) {
        const il::Function& decl = module.functions[imports[i].functionIndex];
        const bool isClassSlot = imports[i].name.rfind("class ", 0) == 0;

        std::vector<brass::Type> paramTypes;
        paramTypes.reserve(decl.params.size());
        for (const auto& p : decl.params) {
            paramTypes.push_back(brassTypeOf(p.type));
        }

        const brass::Type retType = (decl.returnType == il::Type::Bool)
                                        ? brass::Type::i32()
                                        : brassTypeOf(decl.returnType);

        brass::Function* thunk = mod.get_function(decl.name);
        if (!thunk) {
            thunk = mod.create_function(
                decl.name, retType, brass::Span<const brass::Type>(paramTypes.data(), paramTypes.size()));
        }

        if (codegen::tryEmitHostFastImportThunk(mod, imports[i], decl, thunk, paramTypes, retType,
                                                entrySymbol, importsSymbol,
                                                static_cast<int32_t>(8 + i * sizeof(uint64_t)),
                                                perThread, inProcess, i)) {
            continue;
        }

        if (inProcess && !isClassSlot && imports[i].bufferReturnKind == UINT32_MAX &&
            codegen::tryEmitMirNativeThunk(mod, thunk, imports[i].name, imports[i].signature,
                                           decl.returnType == il::Type::Bool, paramTypes, retType,
                                           entrySymbol, importsSymbol,
                                           static_cast<int32_t>(8 + i * sizeof(uint64_t)), perThread)) {
            continue;
        }

        brass::Builder b(mod);
        b.set_function(thunk);
        brass::BasicBlock* entry = b.append_block("entry");

        std::vector<brass::Value*> args;
        args.reserve(paramTypes.size());
        for (const auto& t : paramTypes) {
            args.push_back(b.add_block_param(entry, t));
        }

        b.position_at_end(entry);
        brass::Value* table = moduleDataAddr(b, entrySymbol, importsSymbol, perThread);
        const auto slotOffset = static_cast<int32_t>(8 + i * sizeof(uint64_t));

        if (isClassSlot) {
            b.build_ret(b.build_load(brass::Type::i64(), table, slotOffset));
        } else if (imports[i].bufferReturnKind != UINT32_MAX) {
            // The native is called from a helper function the thunk invokes, so
            // a throw out of it lands at the thunk's pad, which pops the slot
            // (releasing a block the native had already given away) and raises
            // the value again. MIR has no indirect invoke; the helper is never
            // inlined at an invoke, since its indirect call could raise past
            // the pad.
            std::vector<brass::Type> innerTypes = paramTypes;
            innerTypes.push_back(brass::Type::ptr());
            const std::string innerName = decl.name + "__native_call";
            brass::Function* inner = mod.create_function(
                innerName, brass::Type::void_type(),
                brass::Span<const brass::Type>(innerTypes.data(), innerTypes.size()));
            {
                brass::Builder ib(mod);
                ib.set_function(inner);
                brass::BasicBlock* innerEntry = ib.append_block("entry");
                std::vector<brass::Value*> innerArgs;
                innerArgs.reserve(innerTypes.size());
                for (const auto& t : innerTypes) innerArgs.push_back(ib.add_block_param(innerEntry, t));
                ib.position_at_end(innerEntry);
                brass::Value* innerTable = moduleDataAddr(ib, entrySymbol, importsSymbol, perThread);
                brass::Value* callee = ib.build_load(brass::Type::ptr(), innerTable, slotOffset);
                ib.build_call_indirect(callee, brass::Type::void_type(),
                                       brass::Span<brass::Value* const>(innerArgs.data(), innerArgs.size()));
                ib.build_ret_void();
                inner->rebuild_cfg_predecessors();
            }

            brass::Value* slot = b.build_call("bronze_native_buffer_slot", brass::Type::ptr());
            std::vector<brass::Value*> withSlot = args;
            withSlot.push_back(slot);
            brass::BasicBlock* done = b.append_block("done");
            brass::BasicBlock* pad = b.append_block("pad");
            b.position_at_end(entry);
            b.build_invoke(innerName, brass::Type::void_type(),
                           brass::Span<brass::Value* const>(withSlot.data(), withSlot.size()), done, pad);

            b.position_at_end(done);
            brass::Value* kind = b.build_iconst_i32(static_cast<int32_t>(imports[i].bufferReturnKind));
            b.build_ret(b.build_call("bronze_native_buffer_wrap", brass::Type::i64(), {kind}));

            b.position_at_end(pad);
            brass::Value* thrown = b.build_landing_pad(brass::Type::i64());
            b.build_call("bronze_native_buffer_abandon", brass::Type::void_type());
            b.build_throw(thrown);
        } else {
            brass::Value* callee = b.build_load(brass::Type::ptr(), table, slotOffset);
            brass::Value* result = b.build_call_indirect(
                callee, retType, brass::Span<brass::Value* const>(args.data(), args.size()));

            if (retType.is_void()) {
                b.build_ret_void();
            } else if (decl.returnType == il::Type::Bool) {
                b.build_ret(b.build_and(result, b.build_iconst_i32(1)));
            } else {
                b.build_ret(result);
            }
        }
        thunk->rebuild_cfg_predecessors();
    }

    brass::Function* bind = mod.create_function("__bronze_native_bind", brass::Type::void_type());
    brass::Builder b(mod);
    b.set_function(bind);
    b.append_block("entry");
    // This thread's table: the entry binds the instance its registration
    // just made, from this thread's registry.
    brass::Value* table = moduleDataAddr(b, entrySymbol, importsSymbol, perThread);
    b.build_call("bronze_native_bind", brass::Type::void_type(), {table});
    b.build_ret_void();
    bind->rebuild_cfg_predecessors();
}

void renameEntrySymbol(brass::object::ObjectFile& obj, const std::string& entrySymbol) {
    if (entrySymbol.empty() || entrySymbol == "main") return;

    auto rename = [&](const std::string& from, const std::string& to) {
        if (auto* sym = obj.find_symbol(from)) {
            sym->name = to;
        }
        for (auto& cfi : obj.functions) {
            if (cfi.name == from) cfi.name = to;
            if (cfi.cold_parent == from) cfi.cold_parent = to;
        }
        for (auto& dt : obj.debug_tables) {
            if (dt.function_name() == from) dt.set_function_name(to);
        }
        for (auto& fn : obj.stack_maps.functions()) {
            if (fn.function_name == from) fn.function_name = to;
        }
        for (auto& sec : obj.sections) {
            for (auto& reloc : sec.relocations) {
                if (reloc.symbol_name == from) reloc.symbol_name = to;
            }
        }
    };
    rename("main", entrySymbol);
    rename("main.cold", entrySymbol + ".cold");
    rename("main.hot", entrySymbol + ".hot");
}

brass::object::FunctionPlacement buildFunctionPlacement(
    const il::Module& module,
    const std::vector<std::string>& uniqueNames,
    const brass::Module& mirMod,
    const std::string& entrySymbol) {
    brass::object::FunctionPlacement placement;
    struct HotEntry {
        uint64_t entries = 0;
        bool spec = false;
        std::string name;
    };
    std::vector<HotEntry> hotEntries;
    std::unordered_set<std::string_view> coldMirNames;

    const size_t n = std::min(module.functions.size(), uniqueNames.size());
    std::vector<uint8_t> superseded(n, 0);
    for (size_t i = 0; i < n; ++i) {
        const il::Function& fn = module.functions[i];
        const std::string& mirName = (uniqueNames[i] == "main" && !entrySymbol.empty() && entrySymbol != "main")
                                         ? entrySymbol
                                         : uniqueNames[i];
        if (!mirMod.get_function(mirName)) continue;
        if (fn.isSpeculated() && fn.speculatedFrom < n) superseded[fn.speculatedFrom] = 1;
        if (fn.isOptimistic() && fn.fallback < n) superseded[fn.fallback] = 1;
    }

    for (size_t i = 0; i < n; ++i) {
        const il::Function& fn = module.functions[i];
        const std::string& mirName = (uniqueNames[i] == "main" && !entrySymbol.empty() && entrySymbol != "main")
                                         ? entrySymbol
                                         : uniqueNames[i];
        const brass::Function* mirFn = mirMod.get_function(mirName);
        if (!mirFn) continue;
        if (superseded[i] || fn.heat == il::Function::Heat::Never || fn.heat == il::Function::Heat::Entered ||
            (mirFn->is_cold() && fn.harvestEntries == 0)) {
            coldMirNames.insert(mirFn->name());
            continue;
        }
        const bool isSpec = fn.isOptimistic() || fn.isSpeculated();
        if (isSpec || fn.heat == il::Function::Heat::Hot || fn.harvestEntries > 0) {
            hotEntries.push_back(HotEntry{fn.harvestEntries, isSpec, mirName});
        }
    }

    std::stable_sort(hotEntries.begin(), hotEntries.end(), [](const HotEntry& a, const HotEntry& b) {
        if (a.entries != b.entries) return a.entries > b.entries;
        return a.spec && !b.spec;
    });
    placement.hot.reserve(hotEntries.size());
    for (HotEntry& e : hotEntries) placement.hot.push_back(std::move(e.name));

    constexpr std::string_view kTwinSuffix = "__twin";
    constexpr std::string_view kWrapperPrefix = "__wrapper_";
    for (const brass::Function* mirFn : mirMod.functions()) {
        if (!mirFn) continue;
        const std::string_view name = mirFn->name();
        if (name.size() > kWrapperPrefix.size() && name.starts_with(kWrapperPrefix)) {
            const std::string_view targetName = name.substr(kWrapperPrefix.size());
            if (coldMirNames.count(targetName)) placement.cold.emplace_back(name);
            continue;
        }
        const bool isTwin = name.size() > kTwinSuffix.size() && name.ends_with(kTwinSuffix);
        if (mirFn->is_cold() || isTwin || coldMirNames.count(name)) {
            placement.cold.emplace_back(name);
        }
    }
    return placement;
}

} // namespace

BrassBackend::BrassBackend() {
    auto envOn = [](const char* name) {
        const char* env = std::getenv(name);
        return env != nullptr && env[0] != '\0' && std::string_view(env) != "0";
    };
    if (envOn("BRONZE_VERIFY_MIR") || envOn("BRONZE_VERIFY")) {
        verifyLowered_ = true;
    }
}

void BrassBackend::setOptimizationOptions(il2mir::TranslatorOptions& options, bool optimize) const {
    options.enable_optimizations = optimize;
    options.enable_inlining = optimize;
    options.inline_leaf_only = true;
    const char* par_env = std::getenv("BRONZE_PARALLEL_LOOPS");
    const bool par_disabled = (par_env != nullptr && par_env[0] == '0' && par_env[1] == '\0');
    options.enable_parallel_loops = optimize && !par_disabled;
    options.parallel_threshold = 262144;
    options.enable_sroa = true;
    options.enable_gvn = true;
    options.enable_sccp = true;
    options.enable_guard_elim = true;
    options.enable_smt_guard_elim = optimize;
    options.enable_superopt = optimize;
    options.enable_cfg_simplify = true;
    options.enable_loop_unswitch = true;
    options.enable_jump_threading = true;
    options.enable_trace_layout = true;
    options.enable_f64_demote = true;
    options.enable_bce = true;
    options.enable_wbe = true;
    options.enable_gvn_pre = true;
    options.enable_loop_fusion = true;
    options.enable_loop_distribution = true;
    options.enable_array_contraction = true;
    options.enable_allocation_sinking = true;
    // No FMA contraction, on any target: ECMA-262 Number arithmetic rounds
    // after every operation, and a fused a*b+c rounds once — a different
    // double (tests/oracle/cases/tiers_20_mat4_mul differs in the 13th digit).
    // brass's own default is right for its kernel users and wrong for JS.
    options.enable_fma = false;
    if (target_.is_aarch64()) {
        options.vector_width = 128;
        options.enable_neon = true;
    } else if (target_.is_x64()) {
        options.vector_width = 128;
        if (target_ == brass::Target::host() && brass::host_has_avx2()) {
            options.enable_avx2 = true;
            options.vector_width = 256;
        }
    }
}

brass::PassPipelineOptions BrassBackend::tierUpPasses() const {
    il2mir::TranslatorOptions options;
    setOptimizationOptions(options, /*optimize=*/true);
    // Interactive JIT tier-ups skip heavy SMT-backed passes (AOT keeps them in
    // setOptimizationOptions); A/B showed ~3-5% faster bronze run wall time with parity in frame time.
    options.enable_superopt = false;
    options.enable_smt_guard_elim = false;
    return il2mir::pass_pipeline_options(options);
}

std::unique_ptr<brass::Module> BrassBackend::buildMirModule(
    const il::Module& module, DiagnosticSink& diags,
    std::vector<uint32_t>* globalReadKeysOut) {
    // One level inside buildObjectFile's "mir" phase: "translate" is brass's
    // IL lowering plus its whole MIR optimization pipeline.
    support::PhaseTimer mtimer(support::timingsEnabled(), 6);
    // A deferred companion's names were computed when it was decoded.
    const bool namesGiven = companion_ && !companion_->uniqueNames.empty();
    std::vector<std::string> ownNames;
    if (!namesGiven) ownNames = computeUniqueFunctionNames(module);
    const std::vector<std::string>& uniqueNames = namesGiven ? companion_->uniqueNames : ownNames;

    const bool optimize = this->optimize();
    il2mir::TranslatorOptions options;
    setOptimizationOptions(options, optimize);
    options.defer_post_inline_mir_opts = optimize && deferPostInlineMirOpts_;
    options.run_alias_analysis = optimize;
    options.enable_tlab = !profileRuntime_;
    options.profile_runtime = profileRuntime_;
    // The TLS block rides in a callee-saved register (bronze_abi_tls.h): the
    // entry loads it, the runtime's rtEnterJs trampoline loads it for every
    // other way in, and generated code reads the allocation window and the
    // stack limit through it without a call.
    options.pin_tls_register = true;
    codegen::setModuleRecords(options, module);
    options.entry_symbol = entrySymbol_;
    // One image, any number of threads: every writable table is addressed
    // through the calling thread's delta (bronze_abi.h,
    // bronze_module_instance), laid out by brass_backend_sections.cpp.
    options.per_thread_module_data = perThreadModuleData_;
    options.verify_lowered_module = verifyLowered_;
    options.build_threads = buildThreads_;
    options.cancel = cancelFlag_;
    options.lazy_bodies = lazyBodies_ && !optimize;
    options.in_process = inProcess_;
    options.elem_cell_sites = companion_ ? companion_->elemCellSites : codegen::elemCellSites(module);
    // A companion's bodies hold no resume point or leave: what it needs of
    // the deopt sites is which callees can retire.
    if (companion_) {
        for (const auto& [s, g] : companion_->speculated) options.deopt_speculated[uniqueNames[s]] = uniqueNames[g];
        for (const auto& [s, f] : companion_->fallbacks) options.deopt_fallback[uniqueNames[s]] = uniqueNames[f];
    }
    // The deopt counters (deopt_sites.h): the twins' exit counts and the
    // speculated functions that can retire (their entry cells).
    if (!companion_ && !inProcess_) {
        const codegen::DeoptSites deopt = codegen::collectDeoptSites(module, uniqueNames);
        options.deopt_generic_count = static_cast<uint32_t>(deopt.generics.size());
        options.deopt_site_count = static_cast<uint32_t>(deopt.sites.size());
        for (uint32_t slot = 0; slot < deopt.sites.size(); ++slot) {
            const codegen::DeoptSite& site = deopt.sites[slot];
            auto& meta = options.deopt_generic[uniqueNames[site.function]];
            meta.rank = site.generic;
            meta.slots[site.resumeId] = slot;
            if (site.optimistic) meta.optimistic.insert(site.resumeId);
        }
        for (const uint32_t s : deopt.retirable) {
            options.deopt_speculated[uniqueNames[s]] = uniqueNames[module.functions[s].speculatedFrom];
            if (module.functions[s].isOptimistic()) {
                options.deopt_fallback[uniqueNames[s]] = uniqueNames[module.functions[s].fallback];
            }
        }
    }
    options.slow_site_count = module.slowSiteCount;
    options.cold_entry_count = codegen::coldEntryCount(module);
    // An image whose caches a harvest may read counts its slow arms too: one
    // built on no harvest, in an object, or in process when it is compiled to
    // be harvested (setHarvestEvidence). Which sites it counts goes into the
    // image beside the counters (buildObjectFile, buildDataImage).
    options.count_slow_sites =
        !codegen::spentHarvest(module) &&
        (((optimize || !module.harvestOutPath.empty()) && !inProcess_) ||
         (inProcess_ && (harvestEvidence_ || liveTier2Evidence_)));
    options.cache_evidence = options.count_slow_sites &&
                             (harvestEvidence_ || liveTier2Evidence_ || !module.harvestOutPath.empty());
    slowArmed_.reset();
    if (options.count_slow_sites && module.slowSiteCount != 0) {
        slowArmed_ = std::make_shared<il2mir::SlowArmedBits>((module.slowSiteCount + 63) / 64);
        options.slow_armed = slowArmed_;
        if (options.lazy_bodies) {
            // A body built on first need arms its sites then, and one never
            // needed never does; but every body counts its entries and loop
            // headers (il_lowering.cpp), so a function the run never entered
            // reads as one it never entered, not one the build did not count
            // (opt/speculate Evidence::counted), as in an object.
            for (const il::Function& fn : module.functions) {
                if (fn.isExternal || fn.blocks.empty() || fn.entrySlowSite == il::Instruction::kNoSlowSite) continue;
                slowArmed_->mark(fn.entrySlowSite);
                slowArmed_->mark(fn.entrySlowSite + il::kLoopCountOffset);
            }
        }
    }
    // The inline-cache table: lowering numbered every property and method
    // site, the verifier bounded each number, and `__bronze_ic_table`
    // (brass_backend_sections.cpp) is laid out to exactly this count, so brass
    // may address a site as `table + index * BRONZE_ABI_IC_SITE_SIZE` without
    // a check.
    options.ic_site_count = companion_ ? module.icSiteCount : (module.icSiteCount + extraIcSites_);
    options.method_ic_sites = companion_ ? companion_->methodIcSites : module.methodIcSites();
    if (companion_) {
        options.interpreted = companion_->interpreted;
        options.companion = true;
    } else {
        options.interpreted = interpreted_;
    }

    for (size_t i = 0; i < module.functions.size(); ++i) {
        const auto& fn = module.functions[i];
        il2mir::FunctionMeta meta;
        meta.needs_env = fn.needsEnv;
        meta.needs_this = fn.needsThis;
        meta.needs_arguments = fn.needsArguments;
        meta.arguments_is_list = fn.argumentsIsList;
        meta.arguments_is_count = fn.argumentsIsCount;
        meta.has_rest_param = fn.hasRestParam;
        meta.is_strict = fn.isStrict;
        meta.first_source_param = static_cast<uint32_t>(fn.firstSourceParam());
        meta.fn_flags = companion_ ? companion_->fnFlags[i]
                                   : fn.fnFlags | (fn.needsEnv ? 0x40u : 0u) |
                                         (directCallees_ && il::functionEntersDirectly(module, fn)
                                              ? BRONZE_ABI_FN_FLAG_DIRECT_CALL
                                              : 0u);
        meta.name_key = fn.nameKeyIndex;
        meta.required_args = fn.requiredArgs;
        meta.adapt_arity = fn.adaptArity();
        options.function_meta[uniqueNames[i]] = std::move(meta);
        if (!companion_) {
            options.fn_slot_indices[uniqueNames[i]] = static_cast<uint32_t>(i);
        }
    }
    if (!companion_) {
        options.fn_slot_count = static_cast<uint32_t>(uniqueNames.size());
    }

    const size_t sourceFileCount = registerFnSources_ && !companion_ ? module.sourceTexts.size() : 0;
    compressedSources_.assign(sourceFileCount, {});
    options.source_files.reserve(sourceFileCount);
    for (uint16_t file = 0; file < sourceFileCount; ++file) {
        il2mir::TranslatorOptions::SourceFileMeta sf;
        for (size_t i = 0; i < module.functions.size(); ++i) {
            const auto& fn = module.functions[i];
            if (fn.blocks.empty()) continue;
            if (fn.sourceFile == file && fn.sourceEnd > fn.sourceBegin &&
                uniqueNames[i] != "main" && !fn.isCoroutineBody()) {
                sf.entry_count++;
            }
        }
        const std::string& raw = module.sourceTexts[file];
        sf.text_len = static_cast<uint32_t>(raw.size());
        if (sf.entry_count > 0 && raw.size() >= 64 && raw.size() < support::deflate::kCompressedSourceFlag) {
            auto comp = support::deflate::deflateRaw(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
            const size_t total = 4 + comp.size();
            if (total < raw.size() && total < support::deflate::kCompressedSourceFlag) {
                const uint32_t rawLen = static_cast<uint32_t>(raw.size());
                auto& blob = compressedSources_[file];
                blob.resize(total);
                blob[0] = static_cast<uint8_t>(rawLen & 0xFFu);
                blob[1] = static_cast<uint8_t>((rawLen >> 8) & 0xFFu);
                blob[2] = static_cast<uint8_t>((rawLen >> 16) & 0xFFu);
                blob[3] = static_cast<uint8_t>((rawLen >> 24) & 0xFFu);
                std::memcpy(blob.data() + 4, comp.data(), comp.size());
                sf.text_len = static_cast<uint32_t>(total) | support::deflate::kCompressedSourceFlag;
            }
        }
        options.source_files.push_back(sf);
    }

    // A companion decoded with its bodies deferred reads each when it is
    // first lowered: the IL body from the blob, then its brass AST.
    // An in-process lazy tiered module with a retained shared IL module does
    // the same directly from the IL blocks, skipping upfront Bronze AST
    // construction for functions that never run.
    codegen::DeferredBodies liveDeferred;
    const codegen::DeferredBodies* deferred =
        companion_ && !companion_->bodies.empty() ? &companion_->deferred : nullptr;
    if (deferred) {
        const il::Module* mod = &module;
        const codegen::ColdCompanionInputs* in = companion_;
        options.deferred_body = [mod, in](size_t i, il2mir::BronzeFunction& out) {
            if (i >= in->bodies.size() || in->bodies[i].empty()) return false;
            il::Function fn = mod->functions[i];
            std::string err;
            if (!il::deserializeBlocks(in->bodies[i], fn.blocks, err)) return false;
            out = codegen::lowerFunctionToBrassAst(*mod, fn, i, in->uniqueNames);
            return true;
        };
    } else if (!companion_ && options.lazy_bodies && deferredIlModule_) {
        const size_t n = module.functions.size();
        liveDeferred.deferred.assign(n, 0);
        liveDeferred.createFuncs.resize(n);
        for (size_t i = 0; i < n; ++i) {
            const il::Function& fn = module.functions[i];
            if (fn.isExternal || fn.blocks.empty() || uniqueNames[i] == "main" || fn.isCoroutineBody()) continue;
            bool eager = false;
            std::vector<std::pair<uint32_t, uint32_t>> cf;
            for (const il::Block& blk : fn.blocks) {
                for (const il::Instruction& inst : blk.instructions) {
                    if (inst.op == il::Op::CoroStart || inst.op == il::Op::CoroSuspend ||
                        inst.op == il::Op::ResumePoint) {
                        eager = true;
                        break;
                    }
                    if (inst.op == il::Op::CreateFunction) {
                        cf.emplace_back(inst.calleeIndex, static_cast<uint32_t>(inst.immI32));
                    }
                }
                if (eager) break;
            }
            if (!eager) {
                liveDeferred.deferred[i] = 1;
                liveDeferred.createFuncs[i] = std::move(cf);
            }
        }
        deferred = &liveDeferred;
        auto ilKeep = deferredIlModule_;
        auto namesKeep = std::make_shared<std::vector<std::string>>(uniqueNames);
        options.deferred_body = [ilKeep, namesKeep](size_t i, il2mir::BronzeFunction& out) {
            if (i >= ilKeep->functions.size()) return false;
            out = codegen::lowerFunctionToBrassAst(*ilKeep, ilKeep->functions[i], i, *namesKeep);
            return true;
        };
    }

    brass::DiagnosticReporter reporter;
    std::vector<uint32_t> globalReadKeys;
    mtimer.mark("options");
    auto ast = codegen::lowerToBrassAst(module, uniqueNames, &globalReadKeys, deferred, buildThreads_);
    if (companion_) globalReadKeys = companion_->globalReadKeys;
    ast.global_read_keys = globalReadKeys;
    mtimer.mark("brass ast");
    il2mir::TranslationResult res = il2mir::translate_bronze_ast_lazy(std::move(ast), std::move(options), &reporter);
    mtimer.mark("translate");

    if (!res.success || !res.module || reporter.has_errors()) {
        if (reporter.has_errors() || reporter.has_warnings()) {
            for (const auto& diag : reporter.diagnostics()) {
                if (diag.severity == brass::DiagnosticSeverity::Error) {
                    diags.error(Span{}, diag.to_string());
                } else if (diag.severity == brass::DiagnosticSeverity::Warning) {
                    diags.warning(Span{}, diag.to_string());
                }
            }
        }
        if (!diags.hasErrors()) {
            std::string msg = !res.error_message.empty() ? res.error_message : "Failed to translate Bronze IL to Brass MIR";
            diags.error(Span{}, std::move(msg));
        }
        return nullptr;
    }

    if (entrySymbol_ != "main") {
        if (auto* fn = res.module->get_function("main")) {
            res.module->rename_function(fn, entrySymbol_);
        }
    }

    // A companion calls its image's thunks.
    if (!companion_) {
        emitGlobalReadThunks(*res.module, entrySymbol_, globalReadKeys, perThreadModuleData_);
        emitNativeImportThunks(*res.module, module, entrySymbol_, perThreadModuleData_, inProcess_);
    }
    mtimer.mark("thunks");

    if (globalReadKeysOut) {
        *globalReadKeysOut = std::move(globalReadKeys);
    }

    return std::move(res.module);
}

std::optional<brass::object::ObjectFile> BrassBackend::buildObjectFile(
    const il::Module& module, DiagnosticSink& diags) {
    if (cancelFlag_ && cancelFlag_->load(std::memory_order_acquire)) return std::nullopt;
    // The inside of the CLI's "codegen" phase, one level deeper.
    support::PhaseTimer timer(support::timingsEnabled(), 4);
    const std::vector<std::string> uniqueNames = computeUniqueFunctionNames(module);
    std::vector<uint32_t> globalReadKeys;

    // The functions the harvest saw run seldom or never are not compiled but
    // interpreted (cold_companion.h), where this process can run the
    // companion: an image for this machine, which can make code at run time.
    interpreted_.clear();
    codegen::ColdSelection cold;
    if (!companion_ && !inProcess_ && target_ == brass::Target::host()) {
        cold = codegen::selectInterpreted(module, uniqueNames);
        if (cold.cells != 0) interpreted_ = cold.interpreted;
    }
    const bool optimize = this->optimize();
    const bool deferPostInline = [&] {
        if (!optimize || !inspect_.extractMirPattern.empty()) return false;
        const char* v = std::getenv("BRONZE_VERIFY_EACH_PASS");
        if (v && v[0] == '1') return false;
        const char* d = std::getenv("BRONZE_MIR_DUMP");
        if (d && d[0] != '\0') return false;
        return true;
    }();
    deferPostInlineMirOpts_ = deferPostInline;
    auto mirMod = buildMirModule(module, diags, &globalReadKeys);
    deferPostInlineMirOpts_ = false;
    if (!mirMod || (cancelFlag_ && cancelFlag_->load(std::memory_order_acquire))) {
        if (mirMod) brass::leave_behind(std::move(mirMod));
        return std::nullopt;
    }
    if (!inspect_.extractMirPattern.empty()) {
        std::string extractedMir;
        std::vector<std::string> matchedNames;
        std::string extErr;
        if (!codegen::extractMirFunctions(*mirMod, inspect_.extractMirPattern, extractedMir, matchedNames,
                                          &extErr)) {
            diags.error(Span{}, std::move(extErr));
            return std::nullopt;
        }
        if (inspect_.extractMirOutPath.empty() || inspect_.extractMirOutPath == "-") {
            std::fputs(extractedMir.c_str(), stderr);
        } else {
            std::FILE* f = std::fopen(inspect_.extractMirOutPath.c_str(), "wb");
            if (!f) {
                diags.error(Span{}, "cannot write extracted MIR to '" + inspect_.extractMirOutPath + "'");
                return std::nullopt;
            }
            std::fwrite(extractedMir.data(), 1, extractedMir.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "extracted %zu MIR function(s) to %s\n", matchedNames.size(),
                         inspect_.extractMirOutPath.c_str());
        }
    }
    timer.mark("mir");

    const size_t globalCacheCount = globalReadKeys.size();
    const std::vector<uint32_t> methodIcSites = module.methodIcSites();

    // The cold companion's lowering reads only the IL and these inputs, so it
    // runs on a thread of its own while brass compiles the image, whose
    // largest functions leave most threads idle at the end.
    codegen::ColdCompanionInputs coldInputs;
    std::future<codegen::ColdCompanionPlan> coldPlan;
    if (!interpreted_.empty()) {
        coldInputs.interpreted = interpreted_;
        coldInputs.globalReadKeys = globalReadKeys;
        coldInputs.elemCellSites = codegen::elemCellSites(module);
        coldInputs.methodIcSites = methodIcSites;
        coldInputs.fnFlags.reserve(module.functions.size());
        for (const il::Function& fn : module.functions) {
            coldInputs.fnFlags.push_back(fn.fnFlags | (fn.needsEnv ? 0x40u : 0u) |
                                         (directCallees_ && il::functionEntersDirectly(module, fn)
                                              ? BRONZE_ABI_FN_FLAG_DIRECT_CALL
                                              : 0u));
        }
        for (const uint32_t sIdx : codegen::collectDeoptSites(module, uniqueNames).retirable) {
            const il::Function& sFn = module.functions[sIdx];
            coldInputs.speculated.emplace_back(sIdx, sFn.speculatedFrom);
            if (sFn.isOptimistic()) coldInputs.fallbacks.emplace_back(sIdx, sFn.fallback);
        }
        coldInputs.perThreadData = perThreadModuleData_;
        coldPlan = std::async(std::launch::async, [this, &module, &coldInputs] {
            const support::TimingsMuted muted;
            return codegen::planColdCompanion(*this, module, coldInputs);
        });
    }

    const brass::Target target = target_;
    brass::object::ModuleCompiler compiler(target);
    brass::codegen::SchedOptions schedOpts;
    schedOpts.enable_post_ra = optimize;
    schedOpts.enable_software_pipelining = optimize;
    schedOpts.enable_lir_superopt = optimize;
    compiler.set_sched_options(schedOpts);
    compiler.set_enable_trace_layout(optimize);
    compiler.set_enable_mir_opts(optimize);
    // Not on Windows: a JS exception thrown through split code there is not
    // caught (the process ends with the C++ exception unhandled, 0xE06D7363),
    // so the code's .pdata/.xdata do not unwind a split function right yet.
    compiler.set_enable_cold_splitting(optimize && target.is_x64() && !target.is_windows());
    if (optimize) {
        brass::object::FunctionPlacement placement =
            buildFunctionPlacement(module, uniqueNames, *mirMod, entrySymbol_);
        if (!placement.empty()) compiler.set_placement(std::move(placement));
    }
    // A program built for this machine may use what its CPU has, as the
    // vector width above does: three-operand AVX scalar arithmetic. Built
    // for another target it keeps the SSE2 baseline.
    compiler.set_x64_avx(target.is_x64() && target == brass::Target::host() && brass::Target::host_has_avx());
    // Each function's map travels in its code range (brass_backend_sections.cpp);
    // the module-wide `__brass_stack_maps` blob would be a second copy.
    compiler.set_emit_stack_map_symbol(false);
    compiler.set_threads(buildThreads_);
    std::optional<brass::Pipeline> postInlinePipe;
    if (deferPostInline) {
        il2mir::TranslatorOptions pipeOpts;
        setOptimizationOptions(pipeOpts, /*optimize=*/true);
        pipeOpts.build_threads = buildThreads_;
        std::string pipeTag;
        postInlinePipe = il2mir::bronze_post_inline_function_pipeline(pipeOpts, &pipeTag);
        compiler.set_mir_pipeline(&*postInlinePipe, std::move(pipeTag));
    }
    compiler.set_function_cache(codegen::sharedBronzeFunctionCache());
    compiler.set_cancel_flag(cancelFlag_);
    if (!inspect_.fnFilter.empty() && (inspect_.dumpMir || inspect_.dumpLir)) {
        brass::codegen::FunctionDumpOptions dopts;
        dopts.fn_filter = inspect_.fnFilter;
        dopts.dump_mir = inspect_.dumpMir;
        dopts.dump_lir_isel = inspect_.dumpLir;
        dopts.dump_lir_ra = inspect_.dumpLir;
        dopts.dump_lir_final = inspect_.dumpLir;
        compiler.set_dump_options(std::move(dopts));
    }
    brass::object::ObjectFile obj = compiler.compile_consuming(*mirMod);
    if (compiler.was_cancelled() || (cancelFlag_ && cancelFlag_->load(std::memory_order_acquire))) {
        brass::leave_behind(std::move(mirMod));
        if (coldPlan.valid()) (void)coldPlan.get();
        return std::nullopt;
    }
    mirMod.reset();
    if (!obj.dump_output.empty()) {
        std::fputs(obj.dump_output.c_str(), stderr);
        std::fflush(stderr);
    }
    if (inspect_.codegenStats) {
        codegen::printBronzeCodegenStats(obj, module, uniqueNames, stderr);
    }
    timer.mark("brass compile");

    renameEntrySymbol(obj, entrySymbol_);

    // Everything the runtime reads by name beside brass's code: the rodata
    // tables, the descriptors and pc tables, the data cells and the import
    // table (brass_backend_sections.cpp).
    codegen::SectionInputs sectionInputs{module, uniqueNames, entrySymbol_, hostGlobals_,
                                         globalCacheCount, methodIcSites,
                                         slowArmed_ ? &slowArmed_->words : nullptr,
                                         interpreted_.empty() ? nullptr : &interpreted_};
    sectionInputs.compressedSources = &compressedSources_;
    codegen::translateDebugLocations(obj, module, uniqueNames, entrySymbol_);
    codegen::emitBronzeSections(obj, target, sectionInputs, timer);
    if (coldPlan.valid()) {
        std::string why;
        if (!codegen::emitColdCompanion(obj, *this, module, uniqueNames, coldInputs, coldPlan.get(), why)) {
            diags.error(Span{}, "the module's cold functions cannot be interpreted: " + why);
            return std::nullopt;
        }
        timer.mark("cold companion");
        if (codegen::sizeReportEnabled()) {
            std::fprintf(stderr,
                         "cold: %u functions interpreted; compiled cold: %u coroutine (%llu insts), "
                         "%u speculation (%llu insts), %u over the bridge's parameters (%llu insts), "
                         "%u top-level (%llu insts)\n",
                         cold.cells, cold.coroutine.functions,
                         static_cast<unsigned long long>(cold.coroutine.instructions), cold.speculation.functions,
                         static_cast<unsigned long long>(cold.speculation.instructions), cold.params.functions,
                         static_cast<unsigned long long>(cold.params.instructions), cold.toplevel.functions,
                         static_cast<unsigned long long>(cold.toplevel.instructions));
        }
    }
    codegen::emitNativeDebugSections(obj, module, uniqueNames, entrySymbol_, emitDebugInfo_);
    timer.mark("native debug");

    return obj;
}

brass::object::ObjectFile BrassBackend::buildDataImage(const il::Module& module, size_t globalCacheCount) {
    support::PhaseTimer timer(support::timingsEnabled(), 4);
    const std::vector<std::string> uniqueNames = computeUniqueFunctionNames(module);
    const std::vector<uint32_t> methodIcSites = module.methodIcSites();
    brass::object::ObjectFile obj;
    obj.target = target_;
    obj.module_name = module.name;
    // The armed bitmap as lowering has left it so far (lazy bodies arm the
    // rest into the loaded image: SlowArmedBits::attach).
    codegen::SectionInputs sectionInputs{module, uniqueNames, entrySymbol_, hostGlobals_,
                                         globalCacheCount, methodIcSites,
                                         slowArmed_ ? &slowArmed_->words : nullptr, nullptr, extraIcSites_,
                                         specCellWords_, /*emitDescriptors=*/false,
                                         /*emitSourceEntries=*/false};
    codegen::emitBronzeSections(obj, target_, sectionInputs, timer);
    return obj;
}

bool BrassBackend::emitObject(const il::Module& module, const std::string& outputPath,
                              DiagnosticSink& diags) {
    auto obj = buildObjectFile(module, diags);
    if (!obj) {
        return false;
    }

    const brass::Target target = target_;
    std::error_code ec;
    std::filesystem::path outPath(outputPath);
    if (outPath.has_parent_path()) {
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }

    bool writeSuccess = false;
    if (target.is_windows()) {
        brass::object::CoffWriter writer(*obj);
        writeSuccess = writer.write_to_file(outputPath);
    } else if (target.is_macos()) {
        brass::object::MachOWriter writer(*obj, machoVersion_);
        writeSuccess = writer.write_to_file(outputPath);
    } else {
        brass::object::ElfWriter writer(*obj);
        writeSuccess = writer.write_to_file(outputPath);
    }

    if (!writeSuccess) {
        diags.error(Span{}, "Failed to write object file to: " + outputPath);
        return false;
    }

    if (emittedPathsOut_) {
        emittedPathsOut_->push_back(outputPath);
    }

    return true;
}

}  // namespace bronze

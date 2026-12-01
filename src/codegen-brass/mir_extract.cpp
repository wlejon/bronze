#include "codegen-brass/mir_extract.h"

#include <brass/mir/block.hpp>
#include <brass/mir/function.hpp>
#include <brass/mir/loop_opt.hpp>
#include <brass/mir/printer.hpp>
#include <brass/mir/verifier.hpp>
#include <unordered_set>

namespace bronze::codegen {

namespace {

void copyModuleAttributes(const brass::Module& src, brass::Module& dst) {
    dst.set_allow_fp_reassociation(src.allow_fp_reassociation());
    dst.set_pinned_tls_register(src.pinned_tls_register());
    dst.set_precise_stack_roots(src.precise_stack_roots());
    dst.set_has_loop_optimizations(src.has_loop_optimizations());
    if (const auto& ip = src.interrupt_poll()) {
        dst.set_interrupt_poll(ip.tls_offset, ip.handler);
    }
    if (const auto& yr = src.young_range()) {
        dst.set_young_range(yr.base_offset, yr.span_offset);
    }
    if (!src.write_barrier_symbol().empty()) {
        dst.set_write_barrier_symbol(src.write_barrier_symbol());
    }
    if (const auto& ta = src.tagged_allocator()) {
        dst.set_tagged_allocator(ta.symbol, ta.top_offset, ta.end_offset, ta.tag);
    }
    for (const auto& pc : src.pinned_constants()) {
        dst.add_pinned_constant(pc.value, pc.tls_offset);
    }
}

void addMissingInternalExterns(const brass::Module& src, brass::Module& dst, const brass::Function& fn,
                               const std::unordered_set<std::string>& definedNames) {
    for (const brass::BasicBlock* bb : fn.blocks()) {
        if (!bb) continue;
        for (const brass::Instruction* inst : *const_cast<brass::BasicBlock*>(bb)) {
            if (!inst) continue;
            for (std::string_view sv : {inst->symbol(), inst->extra_symbol()}) {
                if (sv.empty()) continue;
                const std::string sym(sv);
                if (!definedNames.count(sym) && src.get_function(sym) && !dst.has_external_symbol(sym)) {
                    dst.add_external_symbol(sym);
                }
            }
        }
    }
}

}  // namespace

bool extractMirFunctions(const brass::Module& mod, std::string_view fnPattern, std::string& outMir,
                         std::vector<std::string>& matchedNames, std::string* errOut) {
    outMir.clear();
    matchedNames.clear();
    if (fnPattern.empty()) {
        if (errOut) *errOut = "extractMirFunctions requires a non-empty function pattern";
        return false;
    }

    std::vector<const brass::Function*> matched;
    std::unordered_set<std::string> matchedSet;
    for (const brass::Function* fn : mod.functions()) {
        if (!fn || fn->blocks().empty()) continue;
        if (fn->name().find(fnPattern) != std::string_view::npos) {
            matched.push_back(fn);
            matchedSet.emplace(fn->name());
            matchedNames.emplace_back(fn->name());
        }
    }
    if (matched.empty()) {
        if (errOut) *errOut = "no MIR function matching '" + std::string(fnPattern) + "'";
        return false;
    }

    auto declareOnly = [&matchedSet](const brass::Function& f) {
        return matchedSet.find(std::string(f.name())) == matchedSet.end();
    };
    std::vector<std::string> also;
    for (size_t i = 1; i < matched.size(); ++i) also.emplace_back(matched[i]->name());

    std::unique_ptr<brass::Module> ext =
        brass::clone_function_module(mod, matched[0]->name(), also, declareOnly);
    if (!ext) {
        if (errOut) *errOut = "failed to clone extracted MIR module";
        return false;
    }
    copyModuleAttributes(mod, *ext);

    for (const brass::Function* fn : matched) {
        if (!ext->get_function(fn->name())) {
            brass::clone_function(*fn, *ext);
        }
    }
    for (const brass::Function* fn : ext->functions()) {
        if (fn) addMissingInternalExterns(mod, *ext, *fn, matchedSet);
    }

    brass::DiagnosticReporter diag;
    if (!brass::verify_module(*ext, &diag)) {
        if (errOut) *errOut = "extracted MIR verification failed:\n" + diag.format_all();
        return false;
    }

    outMir = brass::to_string(*ext);
    return true;
}

}  // namespace bronze::codegen

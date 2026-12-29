#pragma once

// What the tests of the proofs share: running proofs side by side, and
// compiling a source to the machine IR they are of.

#include "check/prove_cases.h"
#include "check/prove_equiv.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "codegen-brass/module_tables.h"
#include "il/il.h"
#include "opt/pipeline/pipeline.h"
#include "support/diagnostics.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace bronze::proof_tests {

// Each proof has its own terms and solver, so they run side by side.
inline void sideBySide(size_t count, const std::function<void(size_t)>& run) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> workers;
    for (int w = 0; w < 10; ++w) {
        workers.emplace_back([&] {
            for (size_t i; (i = next++) < count;) run(i);
        });
    }
    for (std::thread& w : workers) w.join();
}

struct Compiled {
    il::Module il;
    std::unique_ptr<brass::Module> mir;
    std::string error;
};

// Checks nothing itself: also run off the test's own thread. `edit`: a change
// to the IL before it is optimized and compiled, for an instruction no source
// has on its own.
using EditIl = std::function<void(il::Module&)>;
inline Compiled tryCompile(const char* source, bool optimized, const EditIl& edit = {}) {
    Compiled out;
    if (!check::lowerSingleSourceForEquiv(source, "operators.js", out.il, &out.error)) {
        if (out.error.empty()) out.error = "does not lower";
        return out;
    }
    if (edit) edit(out.il);
    if (optimized) {
        DiagnosticSink diags;
        opt::OptimizeOptions opts;
        opts.verify = true;
        opts.diags = &diags;
        if (!opt::optimizeModule(out.il, nullptr, opts).ok) {
            out.error = "does not optimize";
            return out;
        }
    }
    std::vector<std::string> names;
    for (size_t i = 0; i < out.il.functions.size(); ++i) {
        const std::string& name = out.il.functions[i].name;
        names.push_back(name.empty() ? "fn_" + std::to_string(i) : name);
    }
    il2mir::TranslatorOptions topts;
    topts.enable_optimizations = optimized;
    topts.pin_tls_register = true;
    topts.per_thread_module_data = false;
    codegen::setModuleTables(topts, out.il);
    topts.key_constants = out.il.keyConstants;
    brass::DiagnosticReporter diag;
    il2mir::TranslationResult tr = il2mir::translate_bronze_ast(codegen::lowerToBrassAst(out.il, names), topts, &diag);
    if (!tr.success) out.error = "does not translate: " + tr.error_message;
    out.mir = std::move(tr.module);
    return out;
}

inline const il::Function* findIl(const il::Module& il, const std::string& name) {
    for (const auto& f : il.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) return &f;
    }
    return nullptr;
}

inline const brass::Function* findMir(const brass::Module& mir, const il::Function& f) {
    const brass::Function* found = mir.get_function(f.name);
    return found || f.displayName.empty() ? found : mir.get_function(f.displayName);
}

inline const brass::Function* findStub(const brass::Module& mir, const std::string& part) {
    for (const auto& f : mir.functions()) {
        if (std::string(f->name()).find(part) != std::string::npos) return f;
    }
    return nullptr;
}

// Every integer constant (or one in `every`) of `function` and of the stubs
// whose names have one of `stubs` in them, with its
// low bit flipped, one at a time. A change `proven` accepts is one nothing can
// tell: a test that no longer matches, say, so that the runtime is asked
// instead.
struct Mutations {
    size_t made = 0;
    size_t refuted = 0;
    std::string accepted;  // the constants of the others
};
inline Mutations mutateConstants(const std::string& source, const std::string& function, const std::vector<std::string>& stubs,
                                 const std::function<bool(const brass::Function&, size_t firstSourceParam)>& proven,
                                 size_t every = 1, bool onlyStubs = false, const EditIl& edit = {}) {
    const auto constants = [&](const brass::Module& mir, const std::string& own) {
        std::vector<brass::Instruction*> found;
        for (const auto& fn : mir.functions()) {
            const std::string name(fn->name());
            const auto named = [&](const std::string& part) { return name.find(part) != std::string::npos; };
            if ((onlyStubs || name != own) && std::none_of(stubs.begin(), stubs.end(), named)) continue;
            for (const auto& block : fn->blocks()) {
                for (brass::Instruction* i = block->head(); i; i = i->next()) {
                    if (i->opcode() == brass::Opcode::iconst_i64 || i->opcode() == brass::Opcode::iconst_i32) {
                        found.push_back(i);
                    }
                }
            }
        }
        return found;
    };
    Mutations all;
    const Compiled first = tryCompile(source.c_str(), false, edit);
    const il::Function* f = first.error.empty() ? findIl(first.il, function) : nullptr;
    if (!f) return all;
    all.made = (constants(*first.mir, f->name).size() + every - 1) / every;
    // The code as it is, for which cases run which block of it.
    check::CaseTrace asIs;
    check::caseTrace = &asIs;
    const bool holds = proven(*findMir(*first.mir, *f), f->firstSourceParam());
    check::caseTrace = nullptr;
    if (!holds) return all;
    std::vector<std::string> outcome(all.made);
    std::atomic<size_t> refuted{0};
    sideBySide(all.made, [&](size_t k) {
        const Compiled own = tryCompile(source.c_str(), false, edit);
        brass::Instruction* changed = own.mir ? constants(*own.mir, f->name).at(k * every) : nullptr;
        if (!changed) return;
        outcome[k] = " " + std::string(changed->parent()->name()) + ":" + std::to_string(static_cast<uint64_t>(changed->imm_i64()));
        changed->set_imm_i64(changed->imm_i64() ^ 1);
        const il::Function* il = findIl(own.il, function);
        check::CaseTrace trace = asIs;
        trace.changed = check::blockLabel(changed->parent()->parent()->name(), changed->parent()->name());
        check::caseTrace = trace.ran.empty() ? nullptr : &trace;
        const bool accepted = proven(*findMir(*own.mir, *il), il->firstSourceParam());
        check::caseTrace = nullptr;
        if (accepted) return;
        ++refuted;
        outcome[k].clear();
    });
    all.refuted = refuted;
    for (const std::string& o : outcome) all.accepted += o;
    return all;
}

}  // namespace bronze::proof_tests

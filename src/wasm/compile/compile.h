#pragma once

#include "wasm/module.h"
#include "wasm/rt/abi.h"
#include "wasm/rt/signature.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

// Compiles a validated module's functions in process, through brass.
//
// The functions are cut into runs of about equal size, each run lowered,
// optimized and loaded on its own, on as many threads as are asked for. A call
// within a run is a direct call; one between runs goes through the module's
// code table. The code names no instance, thread or heap, so a CompiledModule
// is immutable and one serves every instance on every thread.

namespace brass::codegen {
class JitExecutionEngine;
}

namespace bronze::wasm {

class CodeFrames;  // frames.h

struct CompileOptions {
    // 0 is one per hardware thread. A small module uses fewer.
    uint32_t threads = 0;
    // Checks the generated IR before it is compiled: for tests.
    bool verify = false;
};

class CompiledModule {
public:
    const Module& module() const { return *module_; }
    const InstanceLayout& layout() const { return layout_; }
    // Per type index of the module; null for a struct or array.
    const Signature* signature(uint32_t type) const { return signatures_[type]; }
    const Signature* functionSignature(uint32_t function) const {
        return signatures_[module_->functions[function].type];
    }
    // Func::code and Func::tailCode of a defined function.
    const void* code(uint32_t function) const { return code_[function]; }
    const void* tailCode(uint32_t function) const { return tailCode_[function]; }

    ~CompiledModule();
    CompiledModule(const CompiledModule&) = delete;
    CompiledModule& operator=(const CompiledModule&) = delete;

private:
    friend class ModuleCompiler;
    CompiledModule() = default;

    std::unique_ptr<const Module> module_;
    InstanceLayout layout_;
    std::vector<const Signature*> signatures_;
    // By function index, null for an import. Compiled code reads these through
    // their addresses, so they are sized before anything is compiled.
    std::vector<const void*> code_;
    std::vector<const void*> tailCode_;
    std::vector<std::unique_ptr<brass::codegen::JitExecutionEngine>> engines_;
    std::unique_ptr<const CodeFrames> frames_;  // gone before the code is
};

// Null with `error` set when brass cannot compile it. Any thread, no JS heap.
std::shared_ptr<const CompiledModule> compileModule(std::unique_ptr<const Module> module, std::string& error,
                                                    const CompileOptions& options = {});

}  // namespace bronze::wasm

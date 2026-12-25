#include "wasm/compile/compile.h"

#include "abi/bronze_abi.h"
#include "wasm/compile/frames.h"
#include "wasm/compile/jit.h"
#include "wasm/compile/lower.h"
#include "wasm/compile/thunks.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace bronze::wasm {

namespace {

// A run of functions ends once its bodies have this many bytes: enough for most
// calls to stay inside one, few enough that brass holds little at a time. The
// cut depends on the module alone, so the code does not depend on the threads.
constexpr uint32_t kBatchBytes = 48 * 1024;
constexpr uint32_t kBatchFunctions = 2048;

struct Range {
    uint32_t first = 0;
    uint32_t last = 0;
};

std::vector<Range> cut(const Module& module) {
    std::vector<Range> out;
    const auto count = static_cast<uint32_t>(module.functions.size());
    uint32_t first = module.importedFunctions;
    uint64_t bytes = 0;
    for (uint32_t i = first; i < count; ++i) {
        bytes += module.functions[i].body.size;
        if (bytes < kBatchBytes && i + 1 - first < kBatchFunctions && i + 1 < count) continue;
        out.push_back({first, i + 1});
        first = i + 1;
        bytes = 0;
    }
    return out;
}

}  // namespace

CompiledModule::~CompiledModule() = default;

class ModuleCompiler {
public:
    static std::shared_ptr<const CompiledModule> compile(std::unique_ptr<const Module> module,
                                                         const CompileOptions& options) {
        const std::shared_ptr<CompiledModule> out(new CompiledModule());
        const Module& m = *module;
        out->module_ = std::move(module);
        out->layout_ = InstanceLayout::of(m);
        for (uint32_t i = 0; i < m.types.size(); ++i) {
            out->signatures_.push_back(
                m.types[i].kind == TypeKind::Func ? internSignature(m.params(i), m.results(i)) : nullptr);
        }
        compileSignatureThunks(out->signatures_);
        out->code_.assign(m.functions.size(), nullptr);
        out->tailCode_.assign(m.functions.size(), nullptr);
        ModuleCompiler(*out, options).run();
        out->frames_ = std::make_unique<const CodeFrames>(*out, out->engines_);
        return out;
    }

private:
    ModuleCompiler(CompiledModule& out, const CompileOptions& options)
        : out_(out), options_(options), batches_(cut(*out.module_)), errors_(batches_.size()) {
        out_.engines_.resize(batches_.size());
    }

    void run() {
        size_t threads = options_.threads != 0 ? options_.threads : std::max(1u, std::thread::hardware_concurrency());
        threads = std::min(threads, batches_.size());
        std::vector<std::thread> workers;
        for (size_t i = 1; i < threads; ++i) {
            try {
                workers.emplace_back([this] { work(); });
            } catch (const std::system_error&) {
                break;  // The threads there are do it all.
            }
        }
        work();
        for (std::thread& worker : workers) worker.join();
        for (const std::exception_ptr& error : errors_) {
            if (error) std::rethrow_exception(error);
        }
    }

    // Compiles batches until there are none, or one has failed. The batches are
    // taken in order, so the first error is the same one at any thread count.
    void work() {
        FunctionBody body;
        while (!failed_.load(std::memory_order_relaxed)) {
            const size_t index = next_.fetch_add(1, std::memory_order_relaxed);
            if (index >= batches_.size()) return;
            try {
                compileBatch(index, body);
            } catch (...) {
                errors_[index] = std::current_exception();
                failed_.store(true, std::memory_order_relaxed);
            }
        }
    }

    void compileBatch(size_t index, FunctionBody& body) {
        const Range range = batches_[index];
        brass::Module ir("wasm");
        prepareIrModule(ir);
        ir.set_interrupt_poll(BRONZE_TLS_STACK_LIMIT_OFF, "interruptPoll");
        Batch batch(out_, range.first, range.last, ir, out_.code_.data(), out_.tailCode_.data());
        FunctionLowering lowering(batch);
        std::vector<bool> leavesTailCalls(range.last - range.first);
        for (uint32_t i = range.first; i < range.last; ++i) {
            CompileError error;
            if (!decodeFunction(*out_.module_, i, body, error)) throw std::runtime_error(error.message);
            leavesTailCalls[i - range.first] = makesTailCalls(body);
            lowering.lower(body);
        }
        out_.engines_[index] = loadIr(ir, options_.verify);
        const auto find = [&](const std::string& name) {
            const void* code = out_.engines_[index]->get_symbol_address(name);
            if (!code) throw std::runtime_error("code generation lost " + name);
            return code;
        };
        for (uint32_t i = range.first; i < range.last; ++i) {
            out_.code_[i] = find(codeSymbol(i));
            out_.tailCode_[i] = leavesTailCalls[i - range.first] ? find(tailCodeSymbol(i)) : out_.code_[i];
        }
    }

    CompiledModule& out_;
    const CompileOptions& options_;
    const std::vector<Range> batches_;
    std::vector<std::exception_ptr> errors_;
    std::atomic<size_t> next_{0};
    std::atomic<bool> failed_{false};
};

std::shared_ptr<const CompiledModule> compileModule(std::unique_ptr<const Module> module, std::string& error,
                                                    const CompileOptions& options) {
    try {
        return ModuleCompiler::compile(std::move(module), options);
    } catch (const std::exception& e) {
        error = e.what();
        return nullptr;
    }
}

}  // namespace bronze::wasm

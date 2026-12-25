#include "wasm/api/internal.h"

#include "embed/embed_wasm.h"
#include "runtime/builtin_web_internal.h"
#include "runtime/shared_store.h"

// Structured clone of Modules and shared Memories, within a thread and, for a
// host's messages (embed/embed_wasm.h), between threads.

namespace bronze::embed {

struct SharedWasm {
    wasm::api::ModuleData module;  // without `compiled` for a memory
    runtime::SharedBufferBlock* block = nullptr;
    wasm::Limits limits;

    SharedWasm() = default;
    SharedWasm(const SharedWasm&) = delete;
    SharedWasm& operator=(const SharedWasm&) = delete;
    ~SharedWasm() {
        if (block) runtime::rtReleaseSharedStore(block);
    }
};

bool isWasmObject(Value v) noexcept { return wasm::api::isApiObject(v); }

std::shared_ptr<const SharedWasm> shareWasm(Value v) {
    if (const wasm::api::ModuleData* module = wasm::api::moduleOf(v)) {
        auto shared = std::make_shared<SharedWasm>();
        shared->module = *module;
        return shared;
    }
    const auto* memory = wasm::api::objectOf<wasm::MemoryObject>(v, wasm::api::ClassId::Memory);
    if (!memory || !memory->sharedBlock()) return nullptr;
    auto shared = std::make_shared<SharedWasm>();
    runtime::rtRetainSharedStore(memory->sharedBlock());
    shared->block = memory->sharedBlock();
    shared->limits = memory->limits();
    return shared;
}

Value adoptWasm(const SharedWasm& shared) {
    using namespace wasm;
    ShadowStackFrame frame;
    if (shared.module.compiled) {
        Rooted<Value> prototype{api::classPrototype(api::ClassId::Module)};
        return api::makeModule(shared.module, prototype);
    }
    const Pinned<MemoryObject> memory = MemoryObject::createOverShared(shared.block, shared.limits);
    if (!memory) runtime::rtThrowRangeError("WebAssembly.Memory: could not allocate memory");
    return api::wrapperOf(memory.get());
}

bool isWasmMemoryBuffer(Value v) noexcept { return wasm::isMemoryBuffer(v); }

}  // namespace bronze::embed

namespace bronze::wasm::api {

bool cloneValue(Rooted<Value>& in, Rooted<Value>& out) {
    if (!isApiObject(in.get())) return false;
    const std::shared_ptr<const embed::SharedWasm> shared = embed::shareWasm(in.get());
    if (!shared) {
        const Value error = runtime::web_detail::makeDomException("WebAssembly object cannot be cloned", "DataCloneError");
        runtime::rtThrow(error);
    }
    out.set(embed::adoptWasm(*shared));
    return true;
}

}  // namespace bronze::wasm::api

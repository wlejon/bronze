#include "runtime/wasm_hooks.h"

#include <atomic>

namespace bronze::runtime {

namespace {
constinit std::atomic<const WasmHooks*> g_wasmHooks{nullptr};
}  // namespace

void rtSetWasmHooks(const WasmHooks* hooks) noexcept { g_wasmHooks.store(hooks, std::memory_order_release); }

const WasmHooks* rtWasmHooks() noexcept { return g_wasmHooks.load(std::memory_order_acquire); }

bool rtIsWasmMemoryBuffer(Value buffer) {
    const WasmHooks* hooks = rtWasmHooks();
    return hooks && hooks->isMemoryBuffer(buffer);
}

}  // namespace bronze::runtime

#include "runtime/host_fast_registry.h"

#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>

#include "abi/bronze_abi_handle.h"
#include "runtime/exception.h"
#include "runtime/native_handle.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

struct RegistryState {
    std::shared_mutex mu;
    // Entries are heap-allocated so returned `const char*` key pointers stay valid forever.
    std::unordered_map<std::string, std::unique_ptr<abi::HostFastDesc>> byKey;
    std::unordered_map<const void*, const abi::HostFastDesc*> byGenericCode;
    std::unordered_map<std::string, const void*> brandByName;
    std::unordered_map<const void*, const void*> brandParent;
};

RegistryState& state() {
    static auto* s = new RegistryState();
    return *s;
}

}  // namespace

void rtRegisterHostBrand(std::string_view className, const void* hostClassPtr) {
    if (className.empty() || !hostClassPtr) return;
    RegistryState& s = state();
    std::unique_lock<std::shared_mutex> lock(s.mu);
    s.brandByName[std::string(className)] = hostClassPtr;
}

void rtRegisterHostBrandParent(const void* derivedBrand, const void* baseBrand) {
    if (!derivedBrand || !baseBrand) return;
    RegistryState& s = state();
    std::unique_lock<std::shared_mutex> lock(s.mu);
    s.brandParent[derivedBrand] = baseBrand;
}

uint64_t rtLookupHostBrandByName(std::string_view className) {
    RegistryState& s = state();
    std::shared_lock<std::shared_mutex> lock(s.mu);
    auto it = s.brandByName.find(std::string(className));
    if (it == s.brandByName.end() || !it->second) return 0;
    return reinterpret_cast<uint64_t>(it->second) | BRONZE_ABI_HOST_BRAND_BIT;
}

void rtRegisterHostFastCallee(const abi::HostFastDesc& desc) {
    if (desc.key.empty() || !desc.fastFnPtr || !desc.genericCodePtr) return;
    RegistryState& s = state();
    std::unique_lock<std::shared_mutex> lock(s.mu);
    auto& slot = s.byKey[desc.key];
    if (!slot) {
        slot = std::make_unique<abi::HostFastDesc>(desc);
        if (slot->signature.empty()) slot->signature = abi::formatHostFastSignature(*slot);
    } else {
        // Keep key string address stable for any concurrent readers of `byGenericCode`.
        slot->fastFnPtr = desc.fastFnPtr;
        slot->genericCodePtr = desc.genericCodePtr;
        slot->receiverBrand = desc.receiverBrand;
        slot->isNoexceptLeaf = desc.isNoexceptLeaf;
    }
    s.byGenericCode[desc.genericCodePtr] = slot.get();
    if (!desc.receiverClass.empty() && desc.receiverBrand) {
        s.brandByName[desc.receiverClass] = desc.receiverBrand;
    }
}

const char* rtLookupHostFastKey(const void* genericCodePtr) {
    if (!genericCodePtr) return nullptr;
    RegistryState& s = state();
    std::shared_lock<std::shared_mutex> lock(s.mu);
    auto it = s.byGenericCode.find(genericCodePtr);
    if (it == s.byGenericCode.end() || !it->second) return nullptr;
    return it->second->key.c_str();
}

bool rtLookupHostFastDesc(std::string_view key, abi::HostFastDesc& out) {
    if (key.empty()) return false;
    RegistryState& s = state();
    std::shared_lock<std::shared_mutex> lock(s.mu);
    auto it = s.byKey.find(std::string(key));
    if (it == s.byKey.end() || !it->second) return false;
    out = *it->second;
    return true;
}

}  // namespace bronze::runtime

extern "C" {

uint64_t bronze_unwrap_host_brand_slow(uint64_t objBits, uint64_t brandTag) {
    const void* expected = reinterpret_cast<const void*>(brandTag & ~BRONZE_ABI_HOST_BRAND_BIT);
    if (!expected) {
        bronze::runtime::rtThrowTypeError("Illegal invocation");
        return 0;
    }
    const void* brand = nullptr;
    void* data = bronze::runtime::rtHandleDataAndBrand(bronze::Value(objBits), &brand);
    if (data && brand) {
        if (brand == expected) return reinterpret_cast<uint64_t>(data);
        auto& s = bronze::runtime::state();
        std::shared_lock<std::shared_mutex> lock(s.mu);
        const void* cur = brand;
        for (int depth = 0; cur && depth < 32; ++depth) {
            if (cur == expected) return reinterpret_cast<uint64_t>(data);
            auto it = s.brandParent.find(cur);
            cur = (it == s.brandParent.end()) ? nullptr : it->second;
        }
    }
    bronze::runtime::rtThrowTypeError("Illegal invocation");
    return 0;
}

}  // extern "C"

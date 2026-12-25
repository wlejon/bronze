#include "wasm/rt/signature.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace bronze::wasm {

namespace {

struct SignatureTable {
    std::mutex mu;
    std::unordered_map<std::string, std::unique_ptr<Signature>> byKey;
};

SignatureTable& signatureTable() {
    // Never destroyed: compiled code and other threads may outlive static teardown.
    static auto* table = new SignatureTable();
    return *table;
}

}  // namespace

const Signature* internSignature(std::span<const ValType> params, std::span<const ValType> results) {
    std::string key;
    key.reserve((params.size() + results.size() + 1) * sizeof(ValType));
    const auto append = [&key](ValType t) {
        char bytes[sizeof(ValType)];
        std::memcpy(bytes, &t, sizeof(bytes));
        key.append(bytes, sizeof(bytes));
    };
    for (ValType t : params) append(t);
    append(ValType::Bottom);  // which no signature holds
    for (ValType t : results) append(t);

    SignatureTable& table = signatureTable();
    std::lock_guard<std::mutex> lock(table.mu);
    std::unique_ptr<Signature>& entry = table.byKey[key];
    if (!entry) {
        entry = std::make_unique<Signature>();
        entry->id = static_cast<uint32_t>(table.byKey.size());
        entry->params.assign(params.begin(), params.end());
        entry->results.assign(results.begin(), results.end());
    }
    return entry.get();
}

std::string signatureText(const Signature& signature) {
    auto list = [](const std::vector<ValType>& types) {
        std::string out = "[";
        for (size_t i = 0; i < types.size(); ++i) {
            if (i) out += ' ';
            out += valTypeName(types[i]);
        }
        return out + "]";
    };
    return list(signature.params) + " -> " + list(signature.results);
}

}  // namespace bronze::wasm

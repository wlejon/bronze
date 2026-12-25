#include "wasm/module.h"

#include "wasm/function_decoder.h"
#include "wasm/module_decoder.h"
#include "wasm/reader.h"

#include <algorithm>
#include <utility>

namespace bronze::wasm {

std::string CompileError::format(std::string_view api) const {
    std::string out(api);
    out += ": ";
    out += message;
    out += " @+";
    out += std::to_string(offset);
    return out;
}

const char* externKindName(ExternKind kind) {
    switch (kind) {
        case ExternKind::Function: return "function";
        case ExternKind::Table: return "table";
        case ExternKind::Memory: return "memory";
        case ExternKind::Global: return "global";
        case ExternKind::Tag: break;
    }
    return "tag";
}

void FunctionBody::clear() {
    function = kNoIndex;
    type = kNoIndex;
    paramCount = 0;
    locals.clear();
    code.clear();
    controls.clear();
    branchTargets.clear();
    catches.clear();
    localWrites.clear();
    v128s.clear();
    blockTypes.clear();
    blockLists.clear();
    maxHeight = 0;
    hasCalls = false;
    usesMemory = false;
    hasTry = false;
}

std::unique_ptr<Module> decodeModuleSections(std::vector<uint8_t> bytes, CompileError& error) {
    error = CompileError{};
    if (bytes.size() > kMaxModuleSize) {
        error.message = formatMessage("size of %llu bytes exceeds the maximum module size of %u",
                                      static_cast<unsigned long long>(bytes.size()),
                                      kMaxModuleSize);
        return nullptr;
    }
    auto out = std::make_unique<Module>();
    out->bytes = std::move(bytes);
    ModuleDecoder decoder(*out, error);
    if (!decoder.run()) return nullptr;
    return out;
}

bool validateFunctions(const Module& source, uint32_t first, uint32_t last, CompileError& error) {
    FunctionBody body;
    FunctionDecoder decoder(source, body, error);
    const uint32_t stop = std::min(last, static_cast<uint32_t>(source.functions.size()));
    for (uint32_t i = std::max(first, source.importedFunctions); i < stop; ++i) {
        if (!decoder.decode(i)) return false;
    }
    return true;
}

std::unique_ptr<Module> decodeModule(std::vector<uint8_t> bytes, CompileError& error) {
    std::unique_ptr<Module> out = decodeModuleSections(std::move(bytes), error);
    if (out && !validateFunctions(*out, 0, kNoIndex, error)) return nullptr;
    return out;
}

bool validateModule(std::span<const uint8_t> bytes) {
    CompileError error;
    if (bytes.size() > kMaxModuleSize) return false;
    return decodeModule(std::vector<uint8_t>(bytes.begin(), bytes.end()), error) != nullptr;
}

bool decodeFunction(const Module& source, uint32_t function, FunctionBody& out,
                    CompileError& error) {
    error = CompileError{};
    if (function >= source.functions.size() || source.functions[function].imported) {
        error.function = function;
        error.message = formatMessage("function #%u has no body in this module", function);
        return false;
    }
    FunctionDecoder decoder(source, out, error);
    return decoder.decode(function);
}

}  // namespace bronze::wasm

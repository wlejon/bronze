#include "wasm/compile/frames.h"

#include "runtime/pc_table.h"
#include "runtime/stack_trace.h"
#include "wasm/reader.h"

#include <brass/codegen/jit_exec.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <functional>
#include <string_view>
#include <utility>

namespace bronze::wasm {

namespace {

uint32_t hashOf(const std::vector<uint8_t>& bytes) {
    uint64_t hash = 0xCBF29CE484222325u;
    const auto mix = [&](uint64_t word) {
        hash = (hash ^ word) * 0x9E3779B97F4A7C15u;
        hash ^= hash >> 32;
    };
    size_t at = 0;
    for (; bytes.size() - at >= sizeof(uint64_t); at += sizeof(uint64_t)) {
        uint64_t word = 0;
        std::memcpy(&word, bytes.data() + at, sizeof word);
        mix(word);
    }
    for (; at < bytes.size(); ++at) mix(bytes[at]);
    return static_cast<uint32_t>(hash);
}

std::string moduleUrl(const Module& module) {
    std::string url = "wasm://wasm/";
    if (const std::string_view name = module.text(module.names.module); !name.empty()) url.append(name).append("-");
    return url + formatMessage("%08x", hashOf(module.bytes));
}

// The function whose own code a symbol names, or kNoIndex: "f12" or "t12",
// with or without more after it. A function that has a "t12" has its code
// there, and "f12" only calls it.
uint32_t functionOfSymbol(const CompiledModule& compiled, std::string_view symbol) {
    if (symbol.size() < 2 || (symbol[0] != 'f' && symbol[0] != 't')) return kNoIndex;
    uint32_t function = 0;
    const auto [rest, error] = std::from_chars(symbol.data() + 1, symbol.data() + symbol.size(), function);
    if (error != std::errc() || function >= compiled.module().functions.size()) return kNoIndex;
    const bool tails = compiled.tailCode(function) != compiled.code(function);
    return tails == (symbol[0] == 't') ? function : kNoIndex;
}

}  // namespace

CodeFrames::CodeFrames(const CompiledModule& compiled,
                       const std::vector<std::unique_ptr<brass::codegen::JitExecutionEngine>>& engines) {
    const Module& module = compiled.module();
    struct Found {
        const brass::codegen::JitExecutionEngine::LoadedFunction* code = nullptr;
        uint32_t function = 0;
        size_t name = 0;  // offsets into text_ and positions_
        size_t file = 0;
        size_t positions = 0;
    };
    std::vector<Found> found;
    for (const auto& engine : engines) {
        if (!engine) continue;
        for (const auto& code : engine->loaded_functions()) {
            const uint32_t function = functionOfSymbol(compiled, code.name);
            if (function != kNoIndex) found.push_back({&code, function});
        }
    }
    // The registry inserts each in order of address: cheap in that order.
    std::sort(found.begin(), found.end(),
              [](const Found& a, const Found& b) { return std::less<>()(a.code->code, b.code->code); });

    const std::string url = moduleUrl(module);
    const std::string_view moduleName = module.text(module.names.module);
    const auto put = [&](std::string_view text) { text_.append(text); };
    for (Found& f : found) {
        f.name = text_.size();
        const std::string_view name = module.name(NameKind::Function, f.function);
        put(moduleName);
        if (!moduleName.empty() && !name.empty()) put(".");
        put(name);
        text_.push_back('\0');
        f.file = text_.size();
        put(url);
        put(":wasm-function[");
        put(std::to_string(f.function));
        put("]");
        text_.push_back('\0');

        std::vector<bronze_pc_entry> entries;
        entries.reserve(f.code->lines.size());
        for (const brass::DebugLineEntry& line : f.code->lines) {
            entries.push_back({line.code_offset, line.loc.line, 1, BRONZE_PC_FILE_DESC, 0});
        }
        const std::vector<uint8_t> encoded = pctable::encode(std::move(entries));
        f.positions = positions_.size();
        positions_.insert(positions_.end(), encoded.begin(), encoded.end());
    }

    descs_.resize(found.size());
    ranges_.resize(found.size());
    for (size_t i = 0; i < found.size(); ++i) {
        const Found& f = found[i];
        bronze_fn_desc& desc = descs_[i];
        desc.name = text_.data() + f.name;
        desc.file = text_.data() + f.file;
        desc.def_line = module.functions[f.function].body.offset;
        desc.def_col = 1;
        desc.code = compiled.code(f.function);
        bronze_code_range& range = ranges_[i];
        range.code_start = f.code->code;
        range.code_size = static_cast<uint32_t>(f.code->size);
        range.pc_count = static_cast<uint32_t>(f.code->lines.size());
        range.pc_table = range.pc_count != 0 ? positions_.data() + f.positions : nullptr;
        range.desc = &desc;
    }
    runtime::bronze_register_code_ranges_internal(ranges_.data(), static_cast<uint32_t>(ranges_.size()));
}

CodeFrames::~CodeFrames() {
    runtime::bronze_unregister_code_ranges_internal(ranges_.data(), static_cast<uint32_t>(ranges_.size()));
}

}  // namespace bronze::wasm

#include "modules/wasm_file.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "wasm/module.h"

namespace bronze::modules {

namespace {

constexpr std::string_view kStringBuiltins = "wasm:js-string";
constexpr std::string_view kStringConstants = "wasm:js/string-constants";
constexpr std::string_view kLivePrefix = "liveExport";
constexpr std::string_view kHolderPrefix = "holderOfExport";

std::string quoted(std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte < 0x20) {
            out += "\\x";
            out += kHex[byte >> 4];
            out += kHex[byte & 15];
        } else {
            out += c;
        }
    }
    return out + "\"";
}

std::string base64(std::string_view bytes) {
    static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const size_t left = bytes.size() - i;
        uint32_t group = uint32_t{static_cast<unsigned char>(bytes[i])} << 16;
        if (left > 1) group |= uint32_t{static_cast<unsigned char>(bytes[i + 1])} << 8;
        if (left > 2) group |= uint32_t{static_cast<unsigned char>(bytes[i + 2])};
        out += kDigits[group >> 18];
        out += kDigits[(group >> 12) & 63];
        out += left > 1 ? kDigits[(group >> 6) & 63] : '=';
        out += left > 2 ? kDigits[group & 63] : '=';
    }
    return out;
}

bool isIdentifier(std::string_view name) {
    if (name.empty() || (name[0] >= '0' && name[0] <= '9')) return false;
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '$';
        if (!ok) return false;
    }
    return true;
}

}  // namespace

bool isWasmFile(const std::filesystem::path& path) { return path.extension() == ".wasm"; }

std::string wasmGlobalHolder(const std::string& local) {
    if (!local.starts_with(kLivePrefix)) return {};
    return std::string(kHolderPrefix) + local.substr(kLivePrefix.size());
}

bool wasmFileSource(const std::string& bytes, const std::string& displayName, Span importSpan,
                    DiagnosticSink& diags, std::string& source) {
    wasm::CompileError error;
    const std::unique_ptr<wasm::Module> module =
        wasm::decodeModule(std::vector<uint8_t>(bytes.begin(), bytes.end()), error);
    if (!module) {
        diags.error(importSpan, error.format(displayName));
        return false;
    }

    std::vector<std::string_view> from;  // each module imported from, once
    for (const wasm::Import& import : module->imports) {
        const std::string_view name = module->text(import.module);
        if (name == kStringBuiltins || name == kStringConstants) continue;
        bool known = false;
        for (const std::string_view other : from) known = known || other == name;
        if (!known) from.push_back(name);
    }

    source.clear();
    std::string imports;
    for (size_t i = 0; i < from.size(); ++i) {
        const std::string local = "import" + std::to_string(i);
        source += "import * as " + local + " from " + quoted(from[i]) + ";\n";
        // Computed, so that no name is the prototype's.
        imports += (i ? ", [" : "[") + quoted(from[i]) + "]: " + local;
    }
    source += "const text = atob(\"" + base64(bytes) +
              "\");\n"
              "const bytes = new Uint8Array(text.length);\n"
              "for (let i = 0; i < text.length; i++) bytes[i] = text.charCodeAt(i);\n"
              "const instance = new WebAssembly.Instance(new WebAssembly.Module(bytes, { builtins: [\"js-string\"], "
              "importedStringConstants: " +
              quoted(kStringConstants) + " }), { " + imports + " });\n";

    std::string exports;
    for (size_t i = 0; i < module->exports.size(); ++i) {
        const wasm::Export& entry = module->exports[i];
        const std::string_view name = module->text(entry.name);
        if (!isIdentifier(name)) {
            diags.warning(importSpan, displayName + ": the export " + quoted(name) +
                                          " is not an identifier, so no import can name it; it is left out");
            continue;
        }
        const bool isGlobal = entry.kind == wasm::ExternKind::Global;
        if (isGlobal) {
            // These have no JavaScript value.
            const wasm::ValType type = module->globals[entry.index].type;
            if (type == wasm::ValType::V128 || wasm::familyOf(type) == wasm::RefFamily::Exn) continue;
        }
        const bool live = isGlobal && module->globals[entry.index].isMutable;
        const std::string local = (live ? std::string(kLivePrefix) : std::string("export")) + std::to_string(i);
        const std::string item = "instance.exports[" + quoted(name) + "]";
        if (live) {
            const std::string holder = wasmGlobalHolder(local);
            source += "const " + holder + " = " + item + ";\nconst " + local + " = " + holder + ".value;\n";
        } else {
            source += "const " + local + " = " + item + (isGlobal ? ".value" : "") + ";\n";
        }
        exports += (exports.empty() ? "" : ", ") + local + " as " + std::string(name);
    }
    // An export declaration even when empty: the file is a module.
    source += "export { " + exports + " };\n";
    return true;
}

}  // namespace bronze::modules

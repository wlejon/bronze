#include "cli/wasm_cmd.h"

#include "embed/embed.h"
#include "runtime/gc.h"
#include "wasm/compile/compile.h"
#include "wasm/module.h"
#include "wasm/text/wast.h"
#include "wasm/text/wat.h"
#include "wasm/wasi/wasi.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bronze::cli {

namespace {

int refuse(const std::string& message) {
    std::fflush(stdout);
    std::fprintf(stderr, "error: %s\n", message.c_str());
    return 1;
}

bool readBytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

// `<file> [-o <output>]`; without an output, text goes to stdout and a binary
// beside its source.
int convert(int argc, char** argv, bool toText) {
    std::string input;
    std::string output;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-o" && i + 1 < argc) {
            output = argv[++i];
        } else if (input.empty()) {
            input = arg;
        } else {
            return refuse("unexpected argument " + std::string(arg));
        }
    }
    if (input.empty()) return refuse("missing <file>");
    std::vector<uint8_t> bytes;
    if (!readBytes(input, bytes)) return refuse("cannot read " + input);
    std::vector<uint8_t> made;
    try {
        if (toText) {
            const std::string text = wasm::wat::disassemble(std::move(bytes));
            made.assign(text.begin(), text.end());
        } else {
            made = wasm::wat::assemble({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        }
    } catch (const wasm::wat::TextError& e) {
        return refuse(input + ":" + std::to_string(e.line) + ":" + std::to_string(e.column) + ": " + e.what());
    } catch (const std::exception& e) {
        return refuse(input + ": " + e.what());
    }
    if (output.empty() && toText) {
        std::fwrite(made.data(), 1, made.size(), stdout);
        return 0;
    }
    if (output.empty()) {
        const size_t dot = input.find_last_of("./\\");
        const bool hasExtension = dot != std::string::npos && input[dot] == '.';
        output = (hasExtension ? input.substr(0, dot) : input) + ".wasm";
    }
    std::ofstream out(output, std::ios::binary);
    out.write(reinterpret_cast<const char*>(made.data()), static_cast<std::streamsize>(made.size()));
    out.close();
    return out ? 0 : refuse("cannot write " + output);
}

bool isWasiProgram(const wasm::Module& module) {
    const bool imports = std::any_of(module.imports.begin(), module.imports.end(), [&](const wasm::Import& import) {
        return wasm::wasi::isWasiModule(module.text(import.module));
    });
    const bool starts = std::any_of(module.exports.begin(), module.exports.end(), [&](const wasm::Export& item) {
        return item.kind == wasm::ExternKind::Function && module.text(item.name) == "_start";
    });
    return imports || starts;
}

// `run [--dir <folder>[::<name>]] [--env <NAME=value>] <file.wasm> [--] [args]`
std::optional<int> runProgram(int argc, char** argv) {
    wasm::wasi::Options options;
    int at = 2;
    bool hasOptions = false;
    for (; at + 1 < argc; at += 2) {
        const std::string_view arg = argv[at];
        const std::string value = argv[at + 1];
        if (arg == "--dir") {
            const size_t split = value.find("::");
            const std::string folder = value.substr(0, split);
            options.preopens.emplace_back(split == std::string::npos ? folder : value.substr(split + 2), folder);
        } else if (arg == "--env") {
            const size_t equals = value.find('=');
            if (equals == std::string::npos) return refuse("--env takes NAME=value");
            options.env.emplace_back(value.substr(0, equals), value.substr(equals + 1));
        } else {
            break;
        }
        hasOptions = true;
    }
    const std::string file = at < argc ? argv[at] : "";
    const bool isWasm = file.size() > 5 && file.compare(file.size() - 5, 5, ".wasm") == 0;
    if (!isWasm) {
        if (hasOptions) return refuse("--dir and --env are for a .wasm program");
        return std::nullopt;
    }
    std::vector<uint8_t> bytes;
    if (!readBytes(file, bytes)) return refuse("cannot read " + file);
    wasm::CompileError invalid;
    std::unique_ptr<wasm::Module> module = wasm::decodeModule(std::move(bytes), invalid);
    if (!module) return refuse(file + ": " + invalid.format("bronze run"));
    // Any other module runs as an ES module does.
    if (!isWasiProgram(*module)) return std::nullopt;

    options.args.push_back(file);
    int rest = at + 1;
    if (rest < argc && std::string_view(argv[rest]) == "--") ++rest;
    for (; rest < argc; ++rest) options.args.emplace_back(argv[rest]);

    embed::setupIo();
    ShadowStackFrame frame;
    std::string error;
    const std::shared_ptr<const wasm::CompiledModule> compiled = wasm::compileModule(std::move(module), error);
    if (!compiled) return refuse(file + ": " + error);
    int code = 1;
    try {
        code = wasm::wasi::runProgram(compiled, options, error);
    } catch (const std::runtime_error& e) {
        error = e.what();
    }
    return error.empty() ? code : refuse(error);
}

}  // namespace

std::optional<int> runWasmCommand(int argc, char** argv) {
    if (argc < 3) return std::nullopt;
    const std::string_view command = argv[1];
    const std::string_view second = argv[2];
    if (second == "--help" || second == "-h") return std::nullopt;
    if (command == "wat2wasm") return convert(argc, argv, false);
    if (command == "wasm2wat") return convert(argc, argv, true);
    if (command == "wast") {
        embed::setupIo();
        ShadowStackFrame frame;
        return wasm::wat::runWastPaths({argv + 2, argv + argc});
    }
    if (command == "run") return runProgram(argc, argv);
    return std::nullopt;
}

}  // namespace bronze::cli

#pragma once

#include "wasm/rt/runtime.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// WASI preview 1: the functions of `wasi_snapshot_preview1` that a program
// built for wasm32-wasi imports.
//
// A program reaches the standard streams, the clocks, random bytes and the
// folders it was given, by the names it was given them under, and nothing else
// of the machine. There are no sockets.

namespace bronze::wasm::wasi {

struct Options {
    std::vector<std::string> args;  // the program's name first
    std::vector<std::pair<std::string, std::string>> env;
    // The name in the program, and the folder.
    std::vector<std::pair<std::string, std::filesystem::path>> preopens;
    // Asked about each path below the folders, and each folder itself, before
    // it is reached: an absolute path with no link, `.` or `..` in it, and
    // whether it is changed or only read. Without it all of them are allowed.
    std::function<bool(const std::string& path, bool write)> allows;
};

class Process {
public:
    // Throws a std::runtime_error for a folder that is not one.
    explicit Process(const Options& options);
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    // The import of that name, null when there is none. It may be called for as
    // long as the Process lives.
    const Func* function(std::string_view name);
    // The names of them all.
    static std::vector<std::string_view> functionNames();
    // The import of that name as a function that keeps `owner` alive, and that
    // the Process does not keep: for one that `owner` itself owns. Null when
    // there is none.
    Pinned<HostFunction> makeFunction(std::string_view name, Value owner);
    // The memory the functions read and write: the program's export "memory".
    // The caller keeps it alive.
    void setMemory(MemoryObject* memory);
    // What the program gave proc_exit, which leaves it by a throw that no code
    // of its own catches.
    std::optional<uint32_t> exitCode() const;

    struct State;

private:
    std::unique_ptr<State> state_;
};

bool isWasiModule(std::string_view importModule);

// Links the module to a Process and runs it: `_start` of a command,
// `_initialize` of a library. The exit code; `error` says what went wrong when
// it is not the program's own doing.
int runProgram(std::shared_ptr<const CompiledModule> program, const Options& options, std::string& error);

}  // namespace bronze::wasm::wasi

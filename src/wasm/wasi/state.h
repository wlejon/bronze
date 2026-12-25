#pragma once

#include "wasm/wasi/host_files.h"
#include "wasm/wasi/wasi.h"

#include <cstring>
#include <deque>
#include <map>

// A Process's inside, shared by the files that define its functions.

namespace bronze::wasm::wasi {

// Rights, the ones that decide something here.
inline constexpr uint64_t kRightRead = 1u << 1;
inline constexpr uint64_t kRightSeek = 1u << 2;
inline constexpr uint64_t kRightTell = 1u << 5;
inline constexpr uint64_t kRightWrite = 1u << 6;
inline constexpr uint64_t kRightAllocate = 1u << 8;
inline constexpr uint64_t kRightReadDirectory = 1u << 14;
inline constexpr uint64_t kRightSetSize = 1u << 22;
inline constexpr uint64_t kAllRights = (1u << 30) - 1;

inline constexpr uint32_t kFlagAppend = 1;

// What a descriptor is of: a file or stream, or a folder.
struct Descriptor {
    HostFile file;
    std::filesystem::path folder;  // of a directory
    std::string preopenName;
    bool isPreopen = false;
    FileType type = FileType::Unknown;
    uint32_t flags = 0;
    uint64_t rights = kAllRights;
    uint64_t inheriting = kAllRights;
    std::vector<DirectoryEntry> entries;  // as fd_readdir read them from the start
};

// One function: its name, its parameters ('i' for i32, 'I' for i64), and what
// it does, answering by a throw of an Errno unless it succeeds.
struct Entry {
    const char* name;
    const char* params;
    void (*run)(Process::State& state, const Slot* args);
};
inline constexpr uint32_t kMaxArguments = 9;

struct Process::State {
    // A function the program was given.
    struct Bound {
        State* state = nullptr;
        Entry entry{};
        Pinned<HostFunction> function;
    };

    std::vector<std::string> args;
    std::vector<std::string> environment;  // "NAME=value"
    std::map<uint32_t, Descriptor> descriptors;
    MemoryObject* memory = nullptr;
    std::optional<uint32_t> exitCode;
    std::map<std::string, Bound, std::less<>> functions;
    // What makeFunction's calls belong to; their `function` is empty.
    std::deque<Bound> made;

    // ------------------------------------------------------------ Memory

    uint8_t* at(uint64_t address, uint64_t count) const {
        const uint64_t size = memory ? memory->byteLength() : 0;
        if (address > size || count > size - address) throw Errno::Fault;
        return memory->base() + address;
    }
    template <typename T>
    T load(uint64_t address) const {
        T value;
        std::memcpy(&value, at(address, sizeof value), sizeof value);
        return value;
    }
    template <typename T>
    void store(uint64_t address, T value) const {
        std::memcpy(at(address, sizeof value), &value, sizeof value);
    }
    std::string text(uint32_t address, uint32_t size) const {
        return {reinterpret_cast<const char*>(at(address, size)), size};
    }

    // ------------------------------------------------------------ Descriptors

    Descriptor& descriptor(uint32_t fd) {
        const auto found = descriptors.find(fd);
        if (found == descriptors.end()) throw Errno::BadFd;
        return found->second;
    }
    Descriptor& folder(uint32_t fd) {
        Descriptor& d = descriptor(fd);
        if (d.type != FileType::Directory) throw Errno::NotDirectory;
        return d;
    }
    Descriptor& file(uint32_t fd, uint64_t rights = 0) {
        Descriptor& d = descriptor(fd);
        if (d.type == FileType::Directory) throw rights == 0 ? Errno::Invalid : Errno::IsDirectory;
        if ((d.rights & rights) != rights) throw Errno::BadFd;
        return d;
    }
    std::filesystem::path path(uint32_t fd, uint32_t address, uint32_t size, bool followLast) {
        return resolveBelow(folder(fd).folder, text(address, size), followLast);
    }
    // The lowest number not in use.
    uint32_t add(Descriptor made);
};

std::vector<Entry> fileEntries();    // files.cpp
std::vector<Entry> pathEntries();    // paths.cpp
std::vector<Entry> systemEntries();  // wasi.cpp

inline uint32_t u32(const Slot& slot) { return static_cast<uint32_t>(slot.lo); }

void storeInfo(const Process::State& state, uint32_t address, const FileInfo& info);
// The times fd_ and path_filestat_set_times ask for.
void setTimes(HostFile& file, uint64_t accessed, uint64_t modified, uint32_t flags);

}  // namespace bronze::wasm::wasi

#include "wasm/wasi/state.h"

#include <algorithm>

// The path_ functions.

namespace bronze::wasm::wasi {

namespace {

using State = Process::State;

constexpr uint32_t kFollow = 1;

void pathCreateDirectory(State& s, const Slot* a) {
    makeDirectory(s.path(u32(a[0]), u32(a[1]), u32(a[2]), false));
}

void pathFilestatGet(State& s, const Slot* a) {
    const auto path = s.path(u32(a[0]), u32(a[2]), u32(a[3]), (u32(a[1]) & kFollow) != 0);
    storeInfo(s, u32(a[4]), HostFile::openForInfo(path, false).info());
}

void pathFilestatSetTimes(State& s, const Slot* a) {
    const auto path = s.path(u32(a[0]), u32(a[2]), u32(a[3]), (u32(a[1]) & kFollow) != 0);
    HostFile file = HostFile::openForInfo(path, true);
    setTimes(file, a[4].lo, a[5].lo, u32(a[6]));
}

void pathLink(State& s, const Slot* a) {
    const auto existing = s.path(u32(a[0]), u32(a[2]), u32(a[3]), (u32(a[1]) & kFollow) != 0);
    makeHardLink(existing, s.path(u32(a[4]), u32(a[5]), u32(a[6]), false));
}

void pathOpen(State& s, const Slot* a) {
    enum : uint32_t { kCreate = 1, kDirectory = 2, kExclusive = 4, kTruncate = 8 };
    const uint32_t how = u32(a[4]);
    Descriptor& from = s.folder(u32(a[0]));
    const uint64_t rights = a[5].lo & from.inheriting;
    const uint64_t inheriting = a[6].lo & from.inheriting;
    const uint32_t flags = u32(a[7]);
    const uint32_t result = u32(a[8]);
    s.at(result, 4);
    const bool follow = (u32(a[1]) & kFollow) != 0 && (how & kExclusive) == 0;
    const auto path = s.path(u32(a[0]), u32(a[2]), u32(a[3]), follow);

    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    Descriptor made;
    made.flags = flags & 31;
    made.rights = rights;
    made.inheriting = inheriting;
    if (std::filesystem::is_symlink(status)) throw (how & kExclusive) != 0 ? Errno::Exists : Errno::Loop;
    if (std::filesystem::is_directory(status)) {
        if ((how & kExclusive) != 0 && (how & kCreate) != 0) throw Errno::Exists;
        // Asking for a folder by name, a program may ask for every right.
        const bool writes = (rights & kRightWrite) != 0 && (how & kDirectory) == 0;
        if ((how & (kCreate | kTruncate)) != 0 || writes) throw Errno::IsDirectory;
        made.type = FileType::Directory;
        made.folder = path;
        return s.store(result, s.add(std::move(made)));
    }
    if ((how & kDirectory) != 0) throw std::filesystem::exists(status) ? Errno::NotDirectory : Errno::NoEntry;
    OpenOptions options;
    options.write = (rights & (kRightWrite | kRightAllocate | kRightSetSize)) != 0;
    options.read = (rights & (kRightRead | kRightReadDirectory)) != 0 || !options.write;
    options.create = (how & kCreate) != 0;
    options.exclusive = options.create && (how & kExclusive) != 0;
    options.truncate = (how & kTruncate) != 0;
    // Making or emptying a file is writing, whatever the descriptor may do.
    if (options.truncate) options.write = true;
    made.file = HostFile::open(path, options);
    made.type = made.file.info().type;
    s.store(result, s.add(std::move(made)));
}

void pathReadlink(State& s, const Slot* a) {
    const std::string target = readSymbolicLink(s.path(u32(a[0]), u32(a[1]), u32(a[2]), false));
    const auto size = static_cast<uint32_t>(std::min<size_t>(target.size(), u32(a[4])));
    uint8_t* to = s.at(u32(a[3]), size);
    if (size != 0) std::memcpy(to, target.data(), size);
    s.store(u32(a[5]), size);
}

void pathRemoveDirectory(State& s, const Slot* a) {
    removeDirectory(s.path(u32(a[0]), u32(a[1]), u32(a[2]), false));
}

void pathRename(State& s, const Slot* a) {
    const auto from = s.path(u32(a[0]), u32(a[1]), u32(a[2]), false);
    renamePath(from, s.path(u32(a[3]), u32(a[4]), u32(a[5]), false));
}

void pathSymlink(State& s, const Slot* a) {
    makeSymbolicLink(s.text(u32(a[0]), u32(a[1])), s.path(u32(a[2]), u32(a[3]), u32(a[4]), false));
}

void pathUnlinkFile(State& s, const Slot* a) { removeFile(s.path(u32(a[0]), u32(a[1]), u32(a[2]), false)); }

}  // namespace

std::vector<Entry> pathEntries() {
    return {
        {"path_create_directory", "iii", &pathCreateDirectory},
        {"path_filestat_get", "iiiii", &pathFilestatGet},
        {"path_filestat_set_times", "iiiiIIi", &pathFilestatSetTimes},
        {"path_link", "iiiiiii", &pathLink},
        {"path_open", "iiiiiIIii", &pathOpen},
        {"path_readlink", "iiiiii", &pathReadlink},
        {"path_remove_directory", "iii", &pathRemoveDirectory},
        {"path_rename", "iiiiii", &pathRename},
        {"path_symlink", "iiiii", &pathSymlink},
        {"path_unlink_file", "iii", &pathUnlinkFile},
    };
}

}  // namespace bronze::wasm::wasi

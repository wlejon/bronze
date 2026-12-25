#include "wasm/wasi/state.h"

#include <algorithm>

// The path_ functions.

namespace bronze::wasm::wasi {

namespace {

using State = Process::State;
using Reach = State::Reach;

constexpr uint32_t kFollow = 1;

void pathCreateDirectory(State& s, const Slot* a) {
    makeDirectory(s.path(u32(a[0]), u32(a[1]), u32(a[2]), false, Reach::Write));
}

void pathFilestatGet(State& s, const Slot* a) {
    const auto path = s.path(u32(a[0]), u32(a[2]), u32(a[3]), (u32(a[1]) & kFollow) != 0);
    storeInfo(s, u32(a[4]), HostFile::openForInfo(path, false).info());
}

void pathFilestatSetTimes(State& s, const Slot* a) {
    const auto path = s.path(u32(a[0]), u32(a[2]), u32(a[3]), (u32(a[1]) & kFollow) != 0, Reach::Write);
    HostFile file = HostFile::openForInfo(path, true);
    setTimes(file, a[4].lo, a[5].lo, u32(a[6]));
}

// A symbolic link's target is counted from where the link is, so one given
// another place may there lead out of the folder.
void requireStaysBelow(State& s, const std::filesystem::path& existing, uint32_t fd,
                       const std::filesystem::path& to) {
    std::error_code error;
    if (!std::filesystem::is_symlink(std::filesystem::symlink_status(existing, error))) return;
    requireTargetBelow(s.folder(fd).root, to, readSymbolicLink(existing));
}

// The file is then another name's too, by which it may be written.
void pathLink(State& s, const Slot* a) {
    const auto existing = s.path(u32(a[0]), u32(a[2]), u32(a[3]), (u32(a[1]) & kFollow) != 0, Reach::Both);
    const auto made = s.name(u32(a[4]), u32(a[5]), u32(a[6]));
    requireStaysBelow(s, existing, u32(a[4]), made);
    makeHardLink(existing, made);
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
    // Asked about reading it first, since what it is tells whether it is
    // written: a folder may be asked for with every right.
    const auto path = s.path(u32(a[0]), u32(a[2]), u32(a[3]), follow);

    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    Descriptor made;
    made.root = from.root;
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
    if (options.write || options.create) s.ask(path, Reach::Write);
    made.file = HostFile::open(path, options);
    made.type = made.file.info().type;
    made.opened = path;
    s.store(result, s.add(std::move(made)));
}

void pathReadlink(State& s, const Slot* a) {
    const std::string target = readSymbolicLink(s.path(u32(a[0]), u32(a[1]), u32(a[2]), false));
    const auto size = static_cast<uint32_t>(std::min<size_t>(target.size(), u32(a[4])));
    uint8_t* to = s.at(u32(a[3]), size);
    if (size != 0) std::memcpy(to, target.data(), size);
    s.store(u32(a[5]), size);
}

void pathRemoveDirectory(State& s, const Slot* a) { removeDirectory(s.name(u32(a[0]), u32(a[1]), u32(a[2]))); }

void pathRename(State& s, const Slot* a) {
    const auto from = s.name(u32(a[0]), u32(a[1]), u32(a[2]));
    const auto to = s.name(u32(a[3]), u32(a[4]), u32(a[5]));
    requireStaysBelow(s, from, u32(a[3]), to);
    renamePath(from, to);
}

void pathSymlink(State& s, const Slot* a) {
    const std::string target = s.text(u32(a[0]), u32(a[1]));
    const auto made = s.name(u32(a[2]), u32(a[3]), u32(a[4]));
    requireTargetBelow(s.folder(u32(a[2])).root, made, target);
    makeSymbolicLink(target, made);
}

void pathUnlinkFile(State& s, const Slot* a) { removeFile(s.name(u32(a[0]), u32(a[1]), u32(a[2]))); }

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

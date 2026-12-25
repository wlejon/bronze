#include "wasm/wasi/state.h"

#include <algorithm>
#include <chrono>

// The fd_ functions.

namespace bronze::wasm::wasi {

using State = Process::State;

uint32_t State::add(Descriptor opened) {
    uint32_t fd = 0;
    for (const auto& [used, ignored] : descriptors) {
        if (used != fd) break;
        ++fd;
    }
    descriptors.emplace(fd, std::move(opened));
    return fd;
}

void storeInfo(const State& state, uint32_t address, const FileInfo& info) {
    std::memset(state.at(address, 64), 0, 64);
    state.store(address, info.device);
    state.store(uint64_t{address} + 8, info.inode);
    state.store(uint64_t{address} + 16, static_cast<uint8_t>(info.type));
    state.store(uint64_t{address} + 24, info.links);
    state.store(uint64_t{address} + 32, info.size);
    state.store(uint64_t{address} + 40, info.accessed);
    state.store(uint64_t{address} + 48, info.modified);
    state.store(uint64_t{address} + 56, info.changed);
}

void setTimes(HostFile& file, uint64_t accessed, uint64_t modified, uint32_t flags) {
    enum : uint32_t { kAccessed = 1, kAccessedNow = 2, kModified = 4, kModifiedNow = 8 };
    if ((flags & 3) == 3 || (flags & 12) == 12) throw Errno::Invalid;
    const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::system_clock::now().time_since_epoch())
                                               .count());
    if ((flags & kAccessedNow) != 0) accessed = now;
    if ((flags & kModifiedNow) != 0) modified = now;
    file.setTimes((flags & (kAccessed | kAccessedNow)) != 0 ? &accessed : nullptr,
                  (flags & (kModified | kModifiedNow)) != 0 ? &modified : nullptr);
}

namespace {

FileInfo infoOf(State& s, uint32_t fd) {
    const Descriptor& d = s.descriptor(fd);
    if (d.type != FileType::Directory) return d.file.info();
    return HostFile::openForInfo(s.place(fd, State::Reach::Read), false).info();
}

// Each buffer of an iovec array in turn, until one is not used whole.
template <typename Transfer>
uint32_t forBuffers(const State& s, uint32_t vectors, uint32_t count, Transfer transfer) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t at = vectors + uint64_t{i} * 8;
        const auto address = s.load<uint32_t>(at);
        // The count answered is an u32.
        const auto size = static_cast<uint32_t>(
            std::min<uint64_t>(s.load<uint32_t>(at + 4), 0xFFFFFFFFull - total));
        uint8_t* buffer = s.at(address, size);
        if (size == 0) continue;
        const uint32_t done = transfer(buffer, size, total);
        total += done;
        if (done < size) break;
    }
    return static_cast<uint32_t>(total);
}

void fdRead(State& s, const Slot* a) {
    Descriptor& d = s.file(u32(a[0]), kRightRead);
    s.store(u32(a[3]), forBuffers(s, u32(a[1]), u32(a[2]),
                                  [&](uint8_t* to, uint32_t n, uint64_t) { return d.file.read(to, n); }));
}

void fdPread(State& s, const Slot* a) {
    Descriptor& d = s.file(u32(a[0]), kRightRead);
    const uint64_t offset = a[3].lo;
    s.store(u32(a[4]), forBuffers(s, u32(a[1]), u32(a[2]), [&](uint8_t* to, uint32_t n, uint64_t before) {
                return d.file.readAt(to, n, offset + before);
            }));
}

void fdWrite(State& s, const Slot* a) {
    Descriptor& d = s.file(u32(a[0]), kRightWrite);
    if ((d.flags & kFlagAppend) != 0 && d.type == FileType::Regular) d.file.seek(0, 2);
    s.store(u32(a[3]), forBuffers(s, u32(a[1]), u32(a[2]),
                                  [&](const uint8_t* from, uint32_t n, uint64_t) { return d.file.write(from, n); }));
}

void fdPwrite(State& s, const Slot* a) {
    Descriptor& d = s.file(u32(a[0]), kRightWrite);
    const uint64_t offset = a[3].lo;
    s.store(u32(a[4]), forBuffers(s, u32(a[1]), u32(a[2]), [&](const uint8_t* from, uint32_t n, uint64_t before) {
                return d.file.writeAt(from, n, offset + before);
            }));
}

void fdSeek(State& s, const Slot* a) {
    const uint32_t whence = u32(a[2]);
    if (whence > 2) throw Errno::Invalid;
    s.store(u32(a[3]), s.file(u32(a[0])).file.seek(a[1].i64(), static_cast<int>(whence)));
}

void fdTell(State& s, const Slot* a) { s.store(u32(a[1]), s.file(u32(a[0])).file.seek(0, 1)); }

void fdClose(State& s, const Slot* a) {
    s.descriptor(u32(a[0]));
    s.descriptors.erase(u32(a[0]));
}

void fdSync(State& s, const Slot* a) {
    Descriptor& d = s.descriptor(u32(a[0]));
    if (d.type != FileType::Directory) d.file.sync();
}

void fdAdvise(State& s, const Slot* a) {
    s.file(u32(a[0]));
    if (u32(a[3]) > 5) throw Errno::Invalid;
}

// Makes the file at least so long, which is all that can be seen of it.
void fdAllocate(State& s, const Slot* a) {
    Descriptor& d = s.file(u32(a[0]), kRightWrite);
    const uint64_t end = a[1].lo + a[2].lo;
    if (end < a[1].lo || end > INT64_MAX) throw Errno::Invalid;
    if (d.file.info().size < end) d.file.truncate(end);
}

void fdFdstatGet(State& s, const Slot* a) {
    const Descriptor& d = s.descriptor(u32(a[0]));
    const uint64_t to = u32(a[1]);
    std::memset(s.at(to, 24), 0, 24);
    s.store(to, static_cast<uint8_t>(d.type));
    s.store(to + 2, static_cast<uint16_t>(d.flags));
    s.store(to + 8, d.rights);
    s.store(to + 16, d.inheriting);
}

void fdFdstatSetFlags(State& s, const Slot* a) { s.descriptor(u32(a[0])).flags = u32(a[1]) & 31; }

// Rights may only be given up.
void fdFdstatSetRights(State& s, const Slot* a) {
    Descriptor& d = s.descriptor(u32(a[0]));
    if ((a[1].lo & ~d.rights) != 0 || (a[2].lo & ~d.inheriting) != 0) throw Errno::NotCapable;
    d.rights = a[1].lo;
    d.inheriting = a[2].lo;
}

void fdFilestatGet(State& s, const Slot* a) { storeInfo(s, u32(a[1]), infoOf(s, u32(a[0]))); }

void fdFilestatSetSize(State& s, const Slot* a) {
    if (a[1].lo > INT64_MAX) throw Errno::Invalid;
    s.file(u32(a[0]), kRightWrite).file.truncate(a[1].lo);
}

void fdFilestatSetTimes(State& s, const Slot* a) {
    Descriptor& d = s.descriptor(u32(a[0]));
    if (d.type != FileType::Directory) {
        // Some systems let a file open for reading alone have its times set.
        if (!d.opened.empty()) s.ask(d.opened, State::Reach::Write);
        return setTimes(d.file, a[1].lo, a[2].lo, u32(a[3]));
    }
    HostFile folder = HostFile::openForInfo(s.place(u32(a[0]), State::Reach::Write), true);
    setTimes(folder, a[1].lo, a[2].lo, u32(a[3]));
}

void fdPrestatGet(State& s, const Slot* a) {
    const Descriptor& d = s.descriptor(u32(a[0]));
    if (!d.isPreopen) throw Errno::BadFd;
    s.store(u32(a[1]), uint32_t{0});
    s.store(uint64_t{u32(a[1])} + 4, static_cast<uint32_t>(d.preopenName.size()));
}

void fdPrestatDirName(State& s, const Slot* a) {
    const Descriptor& d = s.descriptor(u32(a[0]));
    if (!d.isPreopen) throw Errno::BadFd;
    if (u32(a[2]) < d.preopenName.size()) throw Errno::NameTooLong;
    std::memcpy(s.at(u32(a[1]), d.preopenName.size()), d.preopenName.data(), d.preopenName.size());
}

// The entries from `cookie` on, the last cut where the buffer ends: a buffer
// not filled says there are no more.
void fdReaddir(State& s, const Slot* a) {
    Descriptor& d = s.folder(u32(a[0]));
    const uint32_t size = u32(a[2]);
    uint8_t* to = s.at(u32(a[1]), size);
    const uint64_t cookie = a[3].lo;
    if (cookie == 0) d.entries = listDirectory(s.place(u32(a[0]), State::Reach::Read));
    uint32_t used = 0;
    const auto put = [&](const void* from, size_t count) {
        const auto n = static_cast<uint32_t>(std::min<size_t>(count, size - used));
        if (n != 0) std::memcpy(to + used, from, n);
        used += n;
    };
    for (uint64_t i = cookie; i < d.entries.size() && used < size; ++i) {
        const DirectoryEntry& entry = d.entries[static_cast<size_t>(i)];
        uint8_t head[24] = {};
        const uint64_t next = i + 1;
        const auto length = static_cast<uint32_t>(entry.name.size());
        std::memcpy(head, &next, 8);
        std::memcpy(head + 8, &entry.inode, 8);
        std::memcpy(head + 16, &length, 4);
        head[20] = static_cast<uint8_t>(entry.type);
        put(head, sizeof head);
        put(entry.name.data(), entry.name.size());
    }
    s.store(u32(a[4]), used);
}

void fdRenumber(State& s, const Slot* a) {
    const uint32_t from = u32(a[0]);
    const uint32_t to = u32(a[1]);
    s.descriptor(from);
    s.descriptor(to);
    if (from == to) return;
    s.descriptors.erase(to);
    auto node = s.descriptors.extract(from);
    node.key() = to;
    s.descriptors.insert(std::move(node));
}

}  // namespace

std::vector<Entry> fileEntries() {
    return {
        {"fd_advise", "iIIi", &fdAdvise},
        {"fd_allocate", "iII", &fdAllocate},
        {"fd_close", "i", &fdClose},
        {"fd_datasync", "i", &fdSync},
        {"fd_fdstat_get", "ii", &fdFdstatGet},
        {"fd_fdstat_set_flags", "ii", &fdFdstatSetFlags},
        {"fd_fdstat_set_rights", "iII", &fdFdstatSetRights},
        {"fd_filestat_get", "ii", &fdFilestatGet},
        {"fd_filestat_set_size", "iI", &fdFilestatSetSize},
        {"fd_filestat_set_times", "iIIi", &fdFilestatSetTimes},
        {"fd_pread", "iiiIi", &fdPread},
        {"fd_prestat_get", "ii", &fdPrestatGet},
        {"fd_prestat_dir_name", "iii", &fdPrestatDirName},
        {"fd_pwrite", "iiiIi", &fdPwrite},
        {"fd_read", "iiii", &fdRead},
        {"fd_readdir", "iiiIi", &fdReaddir},
        {"fd_renumber", "ii", &fdRenumber},
        {"fd_seek", "iIii", &fdSeek},
        {"fd_sync", "i", &fdSync},
        {"fd_tell", "ii", &fdTell},
        {"fd_write", "iiii", &fdWrite},
    };
}

}  // namespace bronze::wasm::wasi

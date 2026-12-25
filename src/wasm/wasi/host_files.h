#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// The machine's files as WASI preview 1 sees them: its error numbers, its file
// types, and paths that stay below a folder. Everything here throws an Errno.

namespace bronze::wasm::wasi {

enum class Errno : uint16_t {
    Success = 0,
    TooBig = 1,
    Access = 2,
    Again = 6,
    BadFd = 8,
    Busy = 10,
    Exists = 20,
    Fault = 21,
    FileTooBig = 22,
    IllegalBytes = 25,
    Invalid = 28,
    Io = 29,
    IsDirectory = 31,
    Loop = 32,
    TooManyOpen = 33,
    NameTooLong = 37,
    NoEntry = 44,
    NoMemory = 48,
    NoSpace = 51,
    NoSys = 52,
    NotDirectory = 54,
    NotEmpty = 55,
    NotSocket = 57,
    NotSupported = 58,
    Permission = 63,
    Pipe = 64,
    ReadOnly = 69,
    NotSeekable = 70,
    CrossDevice = 75,
    NotCapable = 76,
};

enum class FileType : uint8_t {
    Unknown = 0,
    BlockDevice = 1,
    CharacterDevice = 2,
    Directory = 3,
    Regular = 4,
    Socket = 6,
    SymbolicLink = 7,
};

struct FileInfo {
    uint64_t device = 0;
    uint64_t inode = 0;
    uint64_t links = 1;
    uint64_t size = 0;
    // Nanoseconds since 1970.
    uint64_t accessed = 0;
    uint64_t modified = 0;
    uint64_t changed = 0;
    FileType type = FileType::Unknown;
};

struct OpenOptions {
    bool read = false;
    bool write = false;
    bool create = false;
    bool exclusive = false;
    bool truncate = false;
};

// An open file, folder or standard stream.
class HostFile {
public:
    HostFile() = default;
    ~HostFile() { close(); }
    HostFile(HostFile&& other) noexcept;
    HostFile& operator=(HostFile&& other) noexcept;

    // A symbolic link at the path itself is not followed.
    static HostFile open(const std::filesystem::path& path, const OpenOptions& options);
    // For its info and times alone: a file, a folder or a link itself.
    static HostFile openForInfo(const std::filesystem::path& path, bool setsTimes);
    // 0, 1 or 2 of this process, which it does not close.
    static HostFile standard(int stream);

    void close();
    uint32_t read(void* to, uint32_t count);
    uint32_t write(const void* from, uint32_t count);
    uint32_t readAt(void* to, uint32_t count, uint64_t offset);
    uint32_t writeAt(const void* from, uint32_t count, uint64_t offset);
    // `whence`: 0 from the start, 1 from here, 2 from the end.
    uint64_t seek(int64_t offset, int whence);
    void sync();
    void truncate(uint64_t size);
    FileInfo info() const;
    // Null leaves a time as it is.
    void setTimes(const uint64_t* accessed, const uint64_t* modified);
    // Where the open file is, by the system's own account. Empty where the
    // system has none to give.
    std::filesystem::path place() const;

private:
    // NotCapable unless the file is where its path said: a folder on the way
    // may have been replaced by a link since the path was resolved.
    void requirePlace(const std::filesystem::path& expected) const;

    static constexpr intptr_t kNone = -1;
    intptr_t handle_ = kNone;
    bool owned_ = false;
};

struct DirectoryEntry {
    std::string name;  // UTF-8
    uint64_t inode = 0;
    FileType type = FileType::Unknown;
};
// With "." and "..", the others in order of name.
std::vector<DirectoryEntry> listDirectory(const std::filesystem::path& folder);

// The place `guest` names below `root`, which need not exist. `..` and symbolic
// links are followed here, one component at a time, and may not leave the root:
// NotCapable. The last component is followed only with `followLast`. What exists
// is named as the system names it, not by a short name or in another case.
std::filesystem::path resolveBelow(const std::filesystem::path& root, std::string_view guest, bool followLast);
// The last component of a path that exists, as its folder lists it.
std::filesystem::path trueName(const std::filesystem::path& path);
// Whether two canonical paths are one.
bool samePlace(const std::filesystem::path& a, const std::filesystem::path& b);
// NotCapable when a canonical path of a folder now leads elsewhere, a link
// having taken the place of a folder on it.
void requireUnmoved(const std::filesystem::path& folder);
// NotCapable when a link of this target at `made` would lead out of `root`.
void requireTargetBelow(const std::filesystem::path& root, const std::filesystem::path& made, std::string_view target);

void makeDirectory(const std::filesystem::path& path);
void removeDirectory(const std::filesystem::path& path);
void removeFile(const std::filesystem::path& path);
void renamePath(const std::filesystem::path& from, const std::filesystem::path& to);
void makeHardLink(const std::filesystem::path& existing, const std::filesystem::path& made);
void makeSymbolicLink(std::string_view target, const std::filesystem::path& made);
std::string readSymbolicLink(const std::filesystem::path& path);

[[noreturn]] void throwErrno(const std::error_code& error);

}  // namespace bronze::wasm::wasi

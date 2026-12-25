#include "wasm/wasi/host_files.h"

#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// Open files, on Windows handles and elsewhere descriptors.

namespace bronze::wasm::wasi {

HostFile::HostFile(HostFile&& other) noexcept
    : handle_(std::exchange(other.handle_, kNone)), owned_(std::exchange(other.owned_, false)) {}

HostFile& HostFile::operator=(HostFile&& other) noexcept {
    std::swap(handle_, other.handle_);
    std::swap(owned_, other.owned_);
    return *this;
}

#ifdef _WIN32

namespace {

HANDLE native(intptr_t handle) { return reinterpret_cast<HANDLE>(handle); }

[[noreturn]] void throwLast() {
    throwErrno(std::error_code(static_cast<int>(GetLastError()), std::system_category()));
}

// FILETIME counts 100 ns from 1601.
constexpr uint64_t kEpoch = 116444736000000000ull;

uint64_t nanoseconds(const FILETIME& t) {
    const uint64_t ticks = static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime;
    return ticks < kEpoch ? 0 : (ticks - kEpoch) * 100;
}

FILETIME fileTime(uint64_t ns) {
    const uint64_t ticks = ns / 100 + kEpoch;
    FILETIME t;
    t.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFu);
    t.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    return t;
}

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

}  // namespace

HostFile HostFile::open(const std::filesystem::path& path, const OpenOptions& options) {
    DWORD access = 0;
    if (options.read) access |= GENERIC_READ;
    if (options.write || options.truncate) access |= GENERIC_WRITE;
    if (access == 0) access = FILE_READ_ATTRIBUTES;
    const DWORD how = options.create ? (options.exclusive ? CREATE_NEW : OPEN_ALWAYS) : OPEN_EXISTING;
    const HANDLE made = CreateFileW(path.c_str(), access, kShareAll, nullptr, how,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (made == INVALID_HANDLE_VALUE) throwLast();
    HostFile file;
    file.handle_ = reinterpret_cast<intptr_t>(made);
    file.owned_ = true;
    if (file.info().type == FileType::SymbolicLink) throw Errno::Loop;
    if (options.truncate) file.truncate(0);
    return file;
}

HostFile HostFile::openForInfo(const std::filesystem::path& path, bool setsTimes) {
    const DWORD access = FILE_READ_ATTRIBUTES | (setsTimes ? FILE_WRITE_ATTRIBUTES : 0);
    const HANDLE made = CreateFileW(path.c_str(), access, kShareAll, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (made == INVALID_HANDLE_VALUE) throwLast();
    HostFile file;
    file.handle_ = reinterpret_cast<intptr_t>(made);
    file.owned_ = true;
    return file;
}

HostFile HostFile::standard(int stream) {
    HostFile file;
    const HANDLE handle = GetStdHandle(stream == 0   ? STD_INPUT_HANDLE
                                       : stream == 1 ? STD_OUTPUT_HANDLE
                                                     : STD_ERROR_HANDLE);
    file.handle_ = handle ? reinterpret_cast<intptr_t>(handle) : kNone;
    return file;
}

void HostFile::close() {
    if (owned_ && handle_ != kNone) CloseHandle(native(handle_));
    handle_ = kNone;
    owned_ = false;
}

uint32_t HostFile::read(void* to, uint32_t count) {
    DWORD done = 0;
    if (ReadFile(native(handle_), to, count, &done, nullptr)) return done;
    // The writer of a pipe has gone: the end.
    if (GetLastError() == ERROR_BROKEN_PIPE) return 0;
    throwLast();
}

uint32_t HostFile::write(const void* from, uint32_t count) {
    DWORD done = 0;
    if (!WriteFile(native(handle_), from, count, &done, nullptr)) throwLast();
    return done;
}

uint32_t HostFile::readAt(void* to, uint32_t count, uint64_t offset) {
    const uint64_t before = seek(0, 1);
    seek(static_cast<int64_t>(offset), 0);
    const uint32_t done = read(to, count);
    seek(static_cast<int64_t>(before), 0);
    return done;
}

uint32_t HostFile::writeAt(const void* from, uint32_t count, uint64_t offset) {
    const uint64_t before = seek(0, 1);
    seek(static_cast<int64_t>(offset), 0);
    const uint32_t done = write(from, count);
    seek(static_cast<int64_t>(before), 0);
    return done;
}

uint64_t HostFile::seek(int64_t offset, int whence) {
    if (GetFileType(native(handle_)) != FILE_TYPE_DISK) throw Errno::NotSeekable;
    LARGE_INTEGER by;
    by.QuadPart = offset;
    LARGE_INTEGER now;
    const DWORD method = whence == 0 ? FILE_BEGIN : whence == 1 ? FILE_CURRENT : FILE_END;
    if (!SetFilePointerEx(native(handle_), by, &now, method)) throw Errno::Invalid;
    return static_cast<uint64_t>(now.QuadPart);
}

void HostFile::sync() {
    if (GetFileType(native(handle_)) != FILE_TYPE_DISK) return;
    // A file open for reading has nothing to write.
    if (!FlushFileBuffers(native(handle_)) && GetLastError() != ERROR_ACCESS_DENIED) throwLast();
}

void HostFile::truncate(uint64_t size) {
    FILE_END_OF_FILE_INFO end;
    end.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFileInformationByHandle(native(handle_), FileEndOfFileInfo, &end, sizeof end)) throwLast();
}

FileInfo HostFile::info() const {
    FileInfo out;
    const DWORD kind = GetFileType(native(handle_));
    if (kind != FILE_TYPE_DISK) {
        out.type = kind == FILE_TYPE_CHAR ? FileType::CharacterDevice : FileType::Unknown;
        return out;
    }
    BY_HANDLE_FILE_INFORMATION raw;
    if (!GetFileInformationByHandle(native(handle_), &raw)) throwLast();
    out.device = raw.dwVolumeSerialNumber;
    out.inode = static_cast<uint64_t>(raw.nFileIndexHigh) << 32 | raw.nFileIndexLow;
    out.links = raw.nNumberOfLinks;
    out.size = static_cast<uint64_t>(raw.nFileSizeHigh) << 32 | raw.nFileSizeLow;
    out.accessed = nanoseconds(raw.ftLastAccessTime);
    out.modified = nanoseconds(raw.ftLastWriteTime);
    out.changed = out.modified;
    out.type = (raw.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? FileType::Directory : FileType::Regular;
    if ((raw.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        FILE_ATTRIBUTE_TAG_INFO tag;
        if (GetFileInformationByHandleEx(native(handle_), FileAttributeTagInfo, &tag, sizeof tag) &&
            (tag.ReparseTag == IO_REPARSE_TAG_SYMLINK || tag.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT)) {
            out.type = FileType::SymbolicLink;
        }
    }
    return out;
}

void HostFile::setTimes(const uint64_t* accessed, const uint64_t* modified) {
    const FILETIME a = fileTime(accessed ? *accessed : 0);
    const FILETIME m = fileTime(modified ? *modified : 0);
    if (!SetFileTime(native(handle_), nullptr, accessed ? &a : nullptr, modified ? &m : nullptr)) throwLast();
}

#else

namespace {

int native(intptr_t handle) { return static_cast<int>(handle); }

[[noreturn]] void throwLast() { throwErrno(std::error_code(errno, std::generic_category())); }

// The call again for as long as a signal interrupts it.
template <typename Call>
auto checked(Call call) {
    while (true) {
        const auto result = call();
        if (result >= 0) return result;
        if (errno != EINTR) throwLast();
    }
}

uint64_t nanoseconds(const timespec& t) {
    return static_cast<uint64_t>(t.tv_sec) * 1'000'000'000u + static_cast<uint64_t>(t.tv_nsec);
}

}  // namespace

HostFile HostFile::open(const std::filesystem::path& path, const OpenOptions& options) {
    int flags = O_CLOEXEC | O_NOFOLLOW | O_NOCTTY;
    flags |= options.write ? (options.read ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (options.create) flags |= O_CREAT;
    if (options.exclusive) flags |= O_EXCL;
    if (options.truncate) flags |= O_TRUNC;
    HostFile file;
    file.handle_ = checked([&] { return ::open(path.c_str(), flags, 0666); });
    file.owned_ = true;
    return file;
}

HostFile HostFile::openForInfo(const std::filesystem::path& path, bool) {
    HostFile file;
#ifdef O_PATH
    file.handle_ = checked([&] { return ::open(path.c_str(), O_CLOEXEC | O_NOFOLLOW | O_PATH); });
#else
    // O_SYMLINK opens a link itself, where O_NOFOLLOW would refuse one.
    file.handle_ = checked([&] { return ::open(path.c_str(), O_CLOEXEC | O_SYMLINK | O_NONBLOCK | O_RDONLY); });
#endif
    file.owned_ = true;
    return file;
}

HostFile HostFile::standard(int stream) {
    HostFile file;
    file.handle_ = stream;
    return file;
}

void HostFile::close() {
    if (owned_ && handle_ != kNone) ::close(native(handle_));
    handle_ = kNone;
    owned_ = false;
}

uint32_t HostFile::read(void* to, uint32_t count) {
    return static_cast<uint32_t>(checked([&] { return ::read(native(handle_), to, count); }));
}

uint32_t HostFile::write(const void* from, uint32_t count) {
    return static_cast<uint32_t>(checked([&] { return ::write(native(handle_), from, count); }));
}

uint32_t HostFile::readAt(void* to, uint32_t count, uint64_t offset) {
    return static_cast<uint32_t>(
        checked([&] { return ::pread(native(handle_), to, count, static_cast<off_t>(offset)); }));
}

uint32_t HostFile::writeAt(const void* from, uint32_t count, uint64_t offset) {
    return static_cast<uint32_t>(
        checked([&] { return ::pwrite(native(handle_), from, count, static_cast<off_t>(offset)); }));
}

uint64_t HostFile::seek(int64_t offset, int whence) {
    const int how = whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END;
    return static_cast<uint64_t>(checked([&] { return ::lseek(native(handle_), static_cast<off_t>(offset), how); }));
}

void HostFile::sync() {
    // Streams have nothing to sync.
    if (::fsync(native(handle_)) != 0 && errno != EINVAL && errno != ENOTSUP) throwLast();
}

void HostFile::truncate(uint64_t size) {
    checked([&] { return ::ftruncate(native(handle_), static_cast<off_t>(size)); });
}

FileInfo HostFile::info() const {
    struct stat raw;
    if (::fstat(native(handle_), &raw) != 0) throwLast();
    FileInfo out;
    out.device = static_cast<uint64_t>(raw.st_dev);
    out.inode = static_cast<uint64_t>(raw.st_ino);
    out.links = static_cast<uint64_t>(raw.st_nlink);
    out.size = static_cast<uint64_t>(raw.st_size);
#ifdef __APPLE__
    out.accessed = nanoseconds(raw.st_atimespec);
    out.modified = nanoseconds(raw.st_mtimespec);
    out.changed = nanoseconds(raw.st_ctimespec);
#else
    out.accessed = nanoseconds(raw.st_atim);
    out.modified = nanoseconds(raw.st_mtim);
    out.changed = nanoseconds(raw.st_ctim);
#endif
    out.type = S_ISREG(raw.st_mode)   ? FileType::Regular
               : S_ISDIR(raw.st_mode) ? FileType::Directory
               : S_ISLNK(raw.st_mode) ? FileType::SymbolicLink
               : S_ISCHR(raw.st_mode) ? FileType::CharacterDevice
               : S_ISBLK(raw.st_mode) ? FileType::BlockDevice
               : S_ISSOCK(raw.st_mode) ? FileType::Socket
                                       : FileType::Unknown;
    return out;
}

void HostFile::setTimes(const uint64_t* accessed, const uint64_t* modified) {
    const auto spec = [](const uint64_t* ns) {
        timespec t{};
        if (ns) {
            t.tv_sec = static_cast<time_t>(*ns / 1'000'000'000u);
            t.tv_nsec = static_cast<long>(*ns % 1'000'000'000u);
        } else {
            t.tv_nsec = UTIME_OMIT;
        }
        return t;
    };
    const timespec times[2] = {spec(accessed), spec(modified)};
#ifdef O_PATH
    // A descriptor opened for its info alone takes no futimens.
    const std::string self = "/proc/self/fd/" + std::to_string(handle_);
    if (::futimens(native(handle_), times) != 0 && ::utimensat(AT_FDCWD, self.c_str(), times, 0) != 0) throwLast();
#else
    if (::futimens(native(handle_), times) != 0) throwLast();
#endif
}

#endif

}  // namespace bronze::wasm::wasi

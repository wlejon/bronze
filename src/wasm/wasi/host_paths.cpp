#include "wasm/wasi/host_files.h"

#include <algorithm>
#include <iterator>
#include <system_error>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

// Paths: the walk that keeps a program below its folders, and what is done to
// names rather than to open files.

namespace bronze::wasm::wasi {

namespace fs = std::filesystem;

namespace {

fs::path fromUtf8(std::string_view text) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

std::string toUtf8(const fs::path& path) {
    const std::u8string text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

// Whether Windows would take the name for anything but a file of that name in
// the folder: a drive, a stream, a device.
bool isSafeName(std::string_view name) {
#ifdef _WIN32
    if (name.find_first_of("\\:*?\"<>|") != std::string_view::npos) return false;
    if (name.back() == '.' || name.back() == ' ') return false;
    std::string stem(name.substr(0, name.find('.')));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    std::transform(stem.begin(), stem.end(), stem.begin(),
                   [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" || stem == "CONIN$" || stem == "CONOUT$") {
        return false;
    }
    // COM1 to LPT9, whose digit may be a superscript.
    if (stem.compare(0, 3, "COM") != 0 && stem.compare(0, 3, "LPT") != 0) return true;
    const bool isPort = (stem.size() == 4 && stem[3] >= '0' && stem[3] <= '9') ||
                        (stem.size() == 5 && stem[3] == '\xC2');
    return !isPort;
#else
    static_cast<void>(name);
    return true;
#endif
}

// The components of a path, the last to be taken at the back.
void pushComponents(std::vector<std::string>& pending, std::string_view text) {
    std::vector<std::string> parts;
    size_t at = 0;
    while (at < text.size()) {
        const size_t slash = std::min(text.find('/', at), text.size());
        if (slash != at) parts.emplace_back(text.substr(at, slash - at));
        at = slash + 1;
    }
    pending.insert(pending.end(), parts.rbegin(), parts.rend());
}

}  // namespace

void throwErrno(const std::error_code& error) {
    const std::error_condition c = error.default_error_condition();
    const auto is = [&](std::errc what) { return c == what; };
    if (is(std::errc::no_such_file_or_directory)) throw Errno::NoEntry;
    if (is(std::errc::file_exists)) throw Errno::Exists;
    if (is(std::errc::permission_denied)) throw Errno::Access;
    if (is(std::errc::operation_not_permitted)) throw Errno::Permission;
    if (is(std::errc::not_a_directory)) throw Errno::NotDirectory;
    if (is(std::errc::is_a_directory)) throw Errno::IsDirectory;
    if (is(std::errc::directory_not_empty)) throw Errno::NotEmpty;
    if (is(std::errc::too_many_files_open)) throw Errno::TooManyOpen;
    if (is(std::errc::no_space_on_device)) throw Errno::NoSpace;
    if (is(std::errc::cross_device_link)) throw Errno::CrossDevice;
    if (is(std::errc::filename_too_long)) throw Errno::NameTooLong;
    if (is(std::errc::too_many_symbolic_link_levels)) throw Errno::Loop;
    if (is(std::errc::invalid_argument)) throw Errno::Invalid;
    if (is(std::errc::device_or_resource_busy)) throw Errno::Busy;
    if (is(std::errc::read_only_file_system)) throw Errno::ReadOnly;
    if (is(std::errc::broken_pipe)) throw Errno::Pipe;
    if (is(std::errc::invalid_seek)) throw Errno::NotSeekable;
    if (is(std::errc::file_too_large)) throw Errno::FileTooBig;
    if (is(std::errc::function_not_supported) || is(std::errc::not_supported)) throw Errno::NotSupported;
    if (is(std::errc::resource_unavailable_try_again)) throw Errno::Again;
    throw Errno::Io;
}

fs::path resolveBelow(const fs::path& root, std::string_view guest, bool followLast) {
    if (guest.empty()) throw Errno::NoEntry;
    if (guest.find('\0') != std::string_view::npos) throw Errno::IllegalBytes;
    if (guest.front() == '/') throw Errno::NotCapable;
    const bool namesFolder = guest.back() == '/';
    std::vector<std::string> pending;
    pushComponents(pending, guest);
    std::vector<fs::path> taken;
    const auto place = [&] {
        fs::path at = root;
        for (const fs::path& part : taken) at /= part;
        return at;
    };
    uint32_t links = 0;
    while (!pending.empty()) {
        const std::string name = std::move(pending.back());
        pending.pop_back();
        if (name == ".") continue;
        if (name == "..") {
            if (taken.empty()) throw Errno::NotCapable;
            taken.pop_back();
            continue;
        }
        if (!isSafeName(name)) throw Errno::NoEntry;
        taken.push_back(fromUtf8(name));
        const bool last = pending.empty();
        std::error_code error;
        const fs::path here = place();
        const fs::file_status status = fs::symlink_status(here, error);
        // What cannot be looked at is not taken for missing.
        if (status.type() == fs::file_type::none) throwErrno(error);
        if (!fs::exists(status)) {
            // Only what is to be made may be missing.
            if (last) break;
            throw Errno::NoEntry;
        }
        taken.back() = trueName(here);
        if (last && !followLast && !namesFolder) break;
        if (fs::is_symlink(status)) {
            if (++links > 40) throw Errno::Loop;
            const fs::path target = fs::read_symlink(here, error);
            if (error) throwErrno(error);
            if (target.is_absolute() || target.has_root_path()) throw Errno::NotCapable;
            taken.pop_back();
            pushComponents(pending, toUtf8(target));
            continue;
        }
#ifdef _WIN32
        // A junction and every other reparse point leads out of the folder.
        if (status.type() != fs::file_type::directory && status.type() != fs::file_type::regular) {
            throw Errno::NotCapable;
        }
#endif
        if (!last && !fs::is_directory(status)) throw Errno::NotDirectory;
    }
    return place();
}

void requireUnmoved(const fs::path& folder) {
    std::error_code error;
    const fs::path now = fs::canonical(folder, error);
    if (error) throwErrno(error);
    if (!samePlace(now, folder)) throw Errno::NotCapable;
}

void requireTargetBelow(const fs::path& root, const fs::path& made, std::string_view target) {
    const fs::path to = fromUtf8(target);
    if (to.is_absolute() || to.has_root_path()) throw Errno::NotCapable;
    const auto count = [](const fs::path& path) { return std::distance(path.begin(), path.end()); };
    auto depth = count(made.parent_path()) - count(root);
    bool named = false;
    for (const fs::path& part : to) {
        if (part.empty() || part == ".") continue;
        if (part != "..") {
            named = true;
            continue;
        }
        // After a name, `..` is of wherever that name may come to lead.
        if (named || --depth < 0) throw Errno::NotCapable;
    }
}

std::vector<DirectoryEntry> listDirectory(const fs::path& folder) {
    std::vector<DirectoryEntry> out;
    std::error_code error;
    for (fs::directory_iterator at(folder, error), end; !error && at != end; at.increment(error)) {
        DirectoryEntry entry;
        entry.name = toUtf8(at->path().filename());
        std::error_code ignored;
        const fs::file_status status = at->symlink_status(ignored);
        entry.type = fs::is_symlink(status)          ? FileType::SymbolicLink
                     : fs::is_directory(status)      ? FileType::Directory
                     : fs::is_regular_file(status)   ? FileType::Regular
                     : fs::is_character_file(status) ? FileType::CharacterDevice
                     : fs::is_block_file(status)     ? FileType::BlockDevice
                     : fs::is_socket(status)         ? FileType::Socket
                                                     : FileType::Unknown;
        out.push_back(std::move(entry));
    }
    if (error) throwErrno(error);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    // Inodes are left 0, which tells the reader to ask for them.
    DirectoryEntry self;
    self.type = FileType::Directory;
    self.name = "..";
    out.insert(out.begin(), self);
    self.name = ".";
    out.insert(out.begin(), self);
    return out;
}

void makeDirectory(const fs::path& path) {
    std::error_code error;
    if (fs::create_directory(path, error)) return;
    if (error) throwErrno(error);
    throw Errno::Exists;
}

void removeDirectory(const fs::path& path) {
    std::error_code error;
    const fs::file_status status = fs::symlink_status(path, error);
    if (!fs::exists(status)) throw Errno::NoEntry;
    if (!fs::is_directory(status)) throw Errno::NotDirectory;
    if (!fs::remove(path, error)) throwErrno(error);
}

void removeFile(const fs::path& path) {
    std::error_code error;
    const fs::file_status status = fs::symlink_status(path, error);
    if (!fs::exists(status)) throw Errno::NoEntry;
    if (fs::is_directory(status)) throw Errno::IsDirectory;
    if (!fs::remove(path, error)) throwErrno(error);
}

void renamePath(const fs::path& from, const fs::path& to) {
    std::error_code error;
    fs::rename(from, to, error);
    if (error) throwErrno(error);
}

void makeHardLink(const fs::path& existing, const fs::path& made) {
#ifdef _WIN32
    std::error_code error;
    fs::create_hard_link(existing, made, error);
    if (error) throwErrno(error);
#else
    // Of a symbolic link itself, where link() may follow it.
    if (::linkat(AT_FDCWD, existing.c_str(), AT_FDCWD, made.c_str(), 0) != 0) {
        throwErrno(std::error_code(errno, std::generic_category()));
    }
#endif
}

void makeSymbolicLink(std::string_view target, const fs::path& made) {
    const fs::path to = fromUtf8(target);
    if (to.is_absolute() || to.has_root_path()) throw Errno::NotCapable;
    std::error_code error;
    if (fs::is_directory(made.parent_path() / to, error)) {
        error.clear();
        fs::create_directory_symlink(to, made, error);
    } else {
        error.clear();
        fs::create_symlink(to, made, error);
    }
    if (error) throwErrno(error);
}

std::string readSymbolicLink(const fs::path& path) {
    std::error_code error;
    const fs::file_status status = fs::symlink_status(path, error);
    if (!fs::exists(status)) throw Errno::NoEntry;
    if (!fs::is_symlink(status)) throw Errno::Invalid;
    const fs::path target = fs::read_symlink(path, error);
    if (error) throwErrno(error);
    return toUtf8(target);
}

}  // namespace bronze::wasm::wasi

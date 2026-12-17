// The path resolver behind every Read/Write question (embed_access.h,
// "Paths"). One walk for every library, so a subject means the same file
// whichever library asks: absolute, symlinks followed component by component
// (dangling ones too), `..` taken physically from the folder reached.

#include "embed/embed_access.h"

#include <filesystem>

namespace bronze::embed {

namespace {

namespace fs = std::filesystem;

constexpr int kMaxSymlinkHops = 40;

fs::path u8path(std::string_view s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string u8str(const fs::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

// Make `given` absolute without normalizing `..`: MSVC's fs::absolute calls
// GetFullPathNameW, which lexically collapses `lnk\..` before the symlink walk
// sees `lnk`.
fs::path makeAbsoluteRaw(const fs::path& given) {
    if (given.is_absolute()) return given;
    std::error_code ec;
    if (given.empty()) {
        fs::path cwd = fs::current_path(ec);
        return ec ? given : cwd;
    }
    if (given.has_root_name()) {
        // Drive-relative on Windows (e.g. `C:foo\lnk\..\bar`): resolve only
        // the drive prefix, then append the uncollapsed relative tail.
        fs::path base = fs::absolute(given.root_name(), ec);
        return ec ? given : (base / given.relative_path());
    }
    fs::path cwd = fs::current_path(ec);
    if (ec) return given;
    if (given.has_root_directory()) {
        // Root-relative on Windows (e.g. `\foo\lnk\..\bar`): attach cwd's drive.
        return cwd.root_name() / given;
    }
    return cwd / given;
}

}  // namespace

ResolvedAccessPath resolveAccessPath(std::string_view path, bool followLeaf) {
    std::error_code ec;
    fs::path cur = makeAbsoluteRaw(u8path(path));

    int hops = 0;
    for (;;) {
        // Walk `cur` from its root. `resolved` never holds a link (each one met
        // is replaced by its target and the walk restarts), so its parent is
        // the folder the kernel would reach on `..`.
        fs::path resolved;
        bool restarted = false;
        for (auto it = cur.begin(); it != cur.end(); ++it) {
            const fs::path& comp = *it;
            if (comp.empty() || comp == ".") continue;
            if (comp == "..") {
                if (resolved.has_relative_path()) resolved = resolved.parent_path();
                continue;
            }
            resolved /= comp;
            if (!resolved.has_relative_path()) continue;  // root name / root directory
            if (!followLeaf && std::next(it) == cur.end()) break;
            ec.clear();
            const fs::file_status st = fs::symlink_status(resolved, ec);
            if (ec || !fs::is_symlink(st)) continue;
            const fs::path target = fs::read_symlink(resolved, ec);
            if (ec) continue;
            if (++hops > kMaxSymlinkHops) return {u8str(resolved.lexically_normal()), true};
            fs::path next;
            if (target.is_absolute()) {
                next = target;
            } else if (target.has_root_directory() && !target.has_root_name()) {
                next = resolved.root_name() / target;
            } else if (target.has_root_name() && !target.has_root_directory()) {
                ec.clear();
                fs::path base = fs::absolute(target.root_name(), ec);
                next = ec ? target : (base / target.relative_path());
            } else {
                next = resolved.parent_path() / target;
            }
            for (++it; it != cur.end(); ++it) next /= *it;
            cur = std::move(next);
            restarted = true;
            break;
        }
        if (!restarted) return {u8str((resolved.empty() ? cur : resolved).lexically_normal()), false};
    }
}

PathAccessAnswer checkPathAccess(AccessKind kind, std::string_view path, bool followLeaf) {
    PathAccessAnswer answer;
    if (path.find('\0') != std::string_view::npos) {
        answer.refusal = "path contains a NUL byte";
        return answer;
    }
    ResolvedAccessPath r = resolveAccessPath(path, followLeaf);
    answer.resolved = std::move(r.path);
    if (r.loop) {
        answer.refusal = "Too many levels of symbolic links";
        return answer;
    }
    answer.refusal = checkAccess(kind, answer.resolved);
    return answer;
}

}  // namespace bronze::embed

// The path resolver behind every Read/Write question (embed_access.h,
// "Paths"). One walk for every library, so a subject means the same file
// whichever library asks: absolute, symlinks followed component by component
// (dangling ones too), `..` taken physically from the folder reached.

#include "embed/embed_access.h"

#include <filesystem>
#include <vector>

namespace bronze::embed {

namespace {

namespace fs = std::filesystem;

constexpr int kMaxSymlinkHops = 40;

#if !defined(_WIN32)
bool isDigits(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    return true;
}

// Linux /proc/<pid>/{fd,map_files,root,cwd,exe} (and task/<tid>/...) are kernel
// magic symlinks whose readlink target (e.g. "/dev/null", "/tmp/x (deleted)",
// "/") hides the /proc origin from policy checks. Keep them unexpanded so the
// access gate always sees the /proc path.
bool isProcMagicLink(const fs::path& p) {
    std::vector<std::string> parts;
    for (const fs::path& c : p.relative_path()) {
        if (!c.empty() && c != ".") {
            const std::u8string u = c.u8string();
            parts.emplace_back(u.begin(), u.end());
        }
    }
    if (parts.size() < 3 || parts[0] != "proc") return false;
    if (parts[1] != "self" && parts[1] != "thread-self" && !isDigits(parts[1])) return false;
    size_t idx = 2;
    if (parts[idx] == "task" && parts.size() >= 5 && isDigits(parts[idx + 1])) idx += 2;
    if (idx >= parts.size()) return false;
    const std::string& e = parts[idx];
    if (e == "exe") return idx + 1 == parts.size();
    if (e == "root" || e == "cwd") return idx < parts.size();
    if (e == "fd" || e == "map_files") return idx + 1 < parts.size();
    return false;
}
#endif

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
#if !defined(_WIN32)
            if (isProcMagicLink(resolved)) continue;
#endif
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

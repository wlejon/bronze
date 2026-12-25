#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "runtime/gc.h"
#include "wasm/rt/runtime.h"
#include "wasm/wasi/state.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// The ways out of the folders a program was given, each of which is refused.

using namespace bronze::wasm;
using namespace bronze::wasm::wasi;
namespace fs = std::filesystem;
using bronze::ShadowStackFrame;

namespace {

constexpr uint32_t kGiven = 3;
constexpr uint32_t kAnswer = 0;
constexpr uint32_t kFolder = 2;  // path_open: a folder is wanted

std::string utf8(const fs::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

std::string contents(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void makeFile(const fs::path& path, std::string_view text) {
    std::ofstream(path, std::ios::binary) << text;
}

Pinned<MemoryObject> onePage() {
    Limits limits;
    limits.min = 1;
    limits.max = 1;
    limits.hasMax = true;
    return MemoryObject::create(limits);
}

// A link to a folder, on Windows a junction, which needs no privilege.
bool linkFolder(const fs::path& target, const fs::path& made) {
#ifdef _WIN32
    const std::string command = "mklink /J \"" + made.string() + "\" \"" + target.string() + "\" >nul 2>nul";
    return std::system(command.c_str()) == 0;
#else
    std::error_code error;
    fs::create_directory_symlink(target, made, error);
    return !error;
#endif
}

// False where this user may make no links.
bool linkTo(const fs::path& target, const fs::path& made) {
    std::error_code error;
    fs::create_symlink(target, made, error);
    return !error;
}

// top/outside/secret.txt, and top/given with in.txt, sub/deep.txt and
// refused-folder/x.txt, which the gate refuses. top/given is descriptor 3.
struct World {
    World() : memory(onePage()) {
        std::random_device random;
        top = fs::canonical(fs::temp_directory_path()) /
              ("bronze-wasi-" + std::to_string(random()) + std::to_string(random()));
        fs::create_directories(top / "outside");
        fs::create_directories(top / "given" / "sub");
        fs::create_directories(top / "given" / "refused-folder");
        makeFile(top / "outside" / "secret.txt", "secret");
        makeFile(top / "given" / "in.txt", "in");
        makeFile(top / "given" / "sub" / "deep.txt", "deep");
        makeFile(top / "given" / "refused-folder" / "x.txt", "x");
        given = top / "given";

        state.memory = memory.get();
        state.allows = [refused = utf8(given / "refused-folder")](const std::string& path, bool) {
            return path.compare(0, refused.size(), refused) != 0;
        };
        for (int stream = 0; stream < 3; ++stream) {
            Descriptor made;
            made.file = HostFile::standard(stream);
            made.type = FileType::CharacterDevice;
            state.add(std::move(made));
        }
        Descriptor made;
        made.folder = given;
        made.root = given;
        made.isPreopen = true;
        made.preopenName = "/";
        made.type = FileType::Directory;
        REQUIRE(state.add(std::move(made)) == kGiven);
    }
    ~World() {
        state.descriptors.clear();
        std::error_code ignored;
        fs::remove_all(top, ignored);
    }

    int call(std::string_view name, std::initializer_list<uint64_t> values) {
        std::vector<Slot> args;
        for (const uint64_t value : values) args.push_back(Slot::fromI64(static_cast<int64_t>(value)));
        for (const auto& entries : {fileEntries(), pathEntries(), systemEntries()}) {
            for (const Entry& entry : entries) {
                if (name != entry.name) continue;
                REQUIRE(std::strlen(entry.params) == args.size());
                try {
                    entry.run(state, args.data());
                } catch (const Errno error) {
                    return static_cast<int>(error);
                }
                return 0;
            }
        }
        FAIL("no such function");
        return -1;
    }
    // Where the text now is in the program's memory.
    uint32_t put(std::string_view text) {
        next = next > 30000 ? 1024 : next;
        const uint32_t at = next;
        std::memcpy(state.at(at, text.size()), text.data(), text.size());
        next += static_cast<uint32_t>(text.size()) + 1;
        return at;
    }

    int open(std::string_view path, uint32_t how = 0, uint64_t rights = kRightRead, bool follow = true,
             uint32_t from = kGiven) {
        return call("path_open", {from, follow ? 1u : 0u, put(path), path.size(), how, rights, kAllRights, 0, kAnswer});
    }
    uint32_t opened() const { return state.load<uint32_t>(kAnswer); }
    int stat(std::string_view path, bool follow = true) {
        return call("path_filestat_get", {kGiven, follow ? 1u : 0u, put(path), path.size(), 64});
    }
    int symlink(std::string_view target, std::string_view path) {
        return call("path_symlink", {put(target), target.size(), kGiven, put(path), path.size()});
    }
    int link(std::string_view from, std::string_view to, bool follow = false) {
        return call("path_link",
                    {kGiven, follow ? 1u : 0u, put(from), from.size(), kGiven, put(to), to.size()});
    }
    int rename(std::string_view from, std::string_view to) {
        return call("path_rename", {kGiven, put(from), from.size(), kGiven, put(to), to.size()});
    }
    int named(std::string_view function, std::string_view path) {
        return call(function, {kGiven, put(path), path.size()});
    }
    int readlink(std::string_view path) {
        return call("path_readlink", {kGiven, put(path), path.size(), 2048, 512, 32});
    }
    int readdir(uint32_t fd) { return call("fd_readdir", {fd, 2048, 512, 0, 32}); }

    // Every function that takes a path answers `expected` for this one.
    void refuses(std::string_view path, Errno expected) {
        const auto check = [&](const char* what, int answer) {
            const std::string where = std::string(what) + " of " + std::string(path);
            CHECK_MESSAGE(answer == static_cast<int>(expected), where.c_str());
        };
        check("path_open", open(path));
        check("path_open to write", open(path, 0, kRightWrite));
        check("path_open to create", open(path, 1, kRightWrite));
        check("path_open to empty", open(path, 8, kRightRead));
        check("path_open of a folder", open(path, kFolder));
        check("path_filestat_get", stat(path));
        check("path_filestat_set_times",
              call("path_filestat_set_times", {kGiven, 1, put(path), path.size(), 0, 0, 5}));
        check("path_create_directory", named("path_create_directory", path));
        check("path_remove_directory", named("path_remove_directory", path));
        check("path_unlink_file", named("path_unlink_file", path));
        check("path_readlink", readlink(path));
        check("path_link from", link(path, "made"));
        check("path_link to", link("in.txt", path));
        check("path_rename from", rename(path, "made"));
        check("path_rename to", rename("in.txt", path));
        check("path_symlink", symlink("in.txt", path));
        untouched();
    }
    void untouched() const {
        CHECK(contents(top / "outside" / "secret.txt") == "secret");
        CHECK(contents(given / "in.txt") == "in");
        CHECK(contents(given / "refused-folder" / "x.txt") == "x");
        CHECK(!fs::exists(given / "made"));
        CHECK(std::distance(fs::directory_iterator(top / "outside"), fs::directory_iterator()) == 1);
    }

    ShadowStackFrame frame;
    Pinned<MemoryObject> memory;
    Process::State state;
    fs::path top;
    fs::path given;
    uint32_t next = 1024;
};

bool opens(const Options& options) {
    try {
        const Process process(options);
        return true;
    } catch (const std::runtime_error&) {
        return false;
    }
}

#ifdef _WIN32
// Empty when there is none.
fs::path shortForm(const fs::path& path) {
    std::wstring text(1024, L'\0');
    text.resize(GetShortPathNameW(path.c_str(), text.data(), static_cast<DWORD>(text.size())));
    return text;
}
#endif

constexpr int code(Errno error) { return static_cast<int>(error); }

}  // namespace

TEST_CASE("what is in the folder is reached") {
    World w;
    CHECK(w.open("in.txt") == 0);
    CHECK(w.open("sub/../in.txt") == 0);
    CHECK(w.open("sub", kFolder) == 0);
    const uint32_t sub = w.opened();
    CHECK(w.open("deep.txt", 0, kRightRead, true, sub) == 0);
    CHECK(w.open("new.txt", 1, kRightWrite) == 0);
    CHECK(fs::exists(w.given / "new.txt"));
    CHECK(w.stat("sub/deep.txt") == 0);
    CHECK(w.readdir(kGiven) == 0);
    CHECK(w.named("path_create_directory", "made") == 0);
    CHECK(w.rename("made", "moved") == 0);
    CHECK(w.named("path_remove_directory", "moved") == 0);
    CHECK(w.link("in.txt", "again.txt") == 0);
    CHECK(w.named("path_unlink_file", "again.txt") == 0);
    CHECK(contents(w.given / "in.txt") == "in");
}

TEST_CASE("`..` does not leave the folder") {
    World w;
    w.refuses("../outside/secret.txt", Errno::NotCapable);
    w.refuses("sub/../../outside/secret.txt", Errno::NotCapable);
    w.refuses("./sub/.././../outside/secret.txt", Errno::NotCapable);
    w.refuses("..", Errno::NotCapable);
    // Nor by way of a folder opened below, whose own parent was given.
    REQUIRE(w.open("sub", kFolder) == 0);
    CHECK(w.open("../in.txt", 0, kRightRead, true, w.opened()) == code(Errno::NotCapable));
}

TEST_CASE("an absolute path is refused") {
    World w;
    const std::string secret = (w.top / "outside" / "secret.txt").generic_string();
    w.refuses("/etc/passwd", Errno::NotCapable);
    w.refuses("//?/" + secret, Errno::NotCapable);
#ifndef _WIN32
    w.refuses(secret, Errno::NotCapable);
#endif
}

#ifdef _WIN32
TEST_CASE("names Windows takes for something else are refused") {
    World w;
    const std::string secret = (w.top / "outside" / "secret.txt").string();
    const std::string drive = secret.substr(0, 2);
    w.refuses(secret, Errno::NoEntry);
    w.refuses((w.top / "outside" / "secret.txt").generic_string(), Errno::NoEntry);
    w.refuses(R"(\\?\)" + secret, Errno::NoEntry);
    w.refuses(R"(\\.\)" + secret, Errno::NoEntry);
    w.refuses(secret.substr(2), Errno::NoEntry);
    w.refuses(drive + "secret.txt", Errno::NoEntry);
    w.refuses(drive, Errno::NoEntry);
    w.refuses(R"(..\outside\secret.txt)", Errno::NoEntry);
    w.refuses(R"(sub\..\..\outside\secret.txt)", Errno::NoEntry);
    w.refuses("in.txt::$DATA", Errno::NoEntry);
    w.refuses("in.txt:stream", Errno::NoEntry);
    w.refuses("in.txt.", Errno::NoEntry);
    w.refuses("in.txt ", Errno::NoEntry);
    w.refuses(".. /outside/secret.txt", Errno::NoEntry);
    w.refuses("NUL", Errno::NoEntry);
    w.refuses("con.txt", Errno::NoEntry);
    w.refuses("sub/COM1", Errno::NoEntry);
    w.refuses("CONOUT$", Errno::NoEntry);
}
#endif

TEST_CASE("the gate is asked about the place a path names, however it is spelled") {
    World w;
    w.refuses("refused-folder/x.txt", Errno::Access);
    w.refuses("sub/../refused-folder/x.txt", Errno::Access);
    w.refuses(".//refused-folder/./x.txt", Errno::Access);
    // As a file system that ignores case finds it.
    if (fs::exists(w.given / "REFUSED-Folder")) w.refuses("REFUSED-Folder/X.txt", Errno::Access);
#ifdef _WIN32
    const std::string name = utf8(shortForm(w.given / "refused-folder").filename());
    if (!name.empty() && name != "refused-folder") {
        w.refuses(name + "/x.txt", Errno::Access);
    } else {
        MESSAGE("no short names on this volume");
    }
#endif
    CHECK(w.open("refused-folder", kFolder) == code(Errno::Access));
}

TEST_CASE("a link that leads out is not followed") {
    World w;
    if (linkFolder(w.top / "outside", w.given / "out")) {
        w.refuses("out/secret.txt", Errno::NotCapable);
        w.refuses("sub/../out/secret.txt", Errno::NotCapable);
        CHECK(w.open("out", kFolder) == code(Errno::NotCapable));
        CHECK(w.stat("out") == code(Errno::NotCapable));
    } else {
        MESSAGE("no links to folders here");
    }
    if (!linkTo(fs::path("..") / "outside" / "secret.txt", w.given / "relative")) {
        MESSAGE("no symbolic links for this user");
        return;
    }
    REQUIRE(linkTo(w.top / "outside" / "secret.txt", w.given / "absolute"));
    REQUIRE(linkTo("absolute", w.given / "twice"));
    REQUIRE(linkTo(fs::path("refused-folder") / "x.txt", w.given / "to-refused"));
    REQUIRE(linkTo("itself", w.given / "itself"));
    for (const char* name : {"relative", "absolute", "twice"}) {
        CHECK(w.open(name) == code(Errno::NotCapable));
        CHECK(w.open(name, 1, kRightWrite) == code(Errno::NotCapable));
        CHECK(w.open(name, 8, kRightWrite) == code(Errno::NotCapable));
        CHECK(w.open(name, 0, kRightRead, false) == code(Errno::Loop));
        CHECK(w.stat(name) == code(Errno::NotCapable));
        CHECK(w.stat(name, false) == 0);
        CHECK(w.link(name, "made", true) == code(Errno::NotCapable));
    }
    CHECK(w.open("to-refused") == code(Errno::Access));
    CHECK(w.stat("to-refused") == code(Errno::Access));
    CHECK(w.open("itself") == code(Errno::Loop));
    w.untouched();
    // The link goes, and not what it leads to.
    CHECK(w.named("path_unlink_file", "relative") == 0);
    w.untouched();
}

TEST_CASE("no link is made that leads out") {
    World w;
    for (const char* target : {"../outside/secret.txt", "..", "sub/../../outside", "sub/../in.txt", "/etc/passwd"}) {
        CHECK_MESSAGE(w.symlink(target, "made") == code(Errno::NotCapable), target);
    }
    CHECK(w.symlink("../../outside", "sub/made") == code(Errno::NotCapable));
#ifdef _WIN32
    CHECK(w.symlink("C:\\Windows", "made") == code(Errno::NotCapable));
    CHECK(w.symlink("\\Windows", "made") == code(Errno::NotCapable));
    CHECK(w.symlink("..\\outside", "made") == code(Errno::NotCapable));
#endif
    w.untouched();
    // One that stays inside may not be put where it would not.
    if (!linkTo(fs::path("..") / "in.txt", w.given / "sub" / "up")) return;
    CHECK(w.open("sub/up") == 0);
    CHECK(w.rename("sub/up", "made") == code(Errno::NotCapable));
    CHECK(w.link("sub/up", "made") == code(Errno::NotCapable));
    w.untouched();
}

TEST_CASE("the folder itself is not moved or removed") {
    World w;
    for (const char* name : {".", "sub/.."}) {
        CHECK(w.named("path_remove_directory", name) == code(Errno::Invalid));
        CHECK(w.named("path_unlink_file", name) == code(Errno::Invalid));
        CHECK(w.rename(name, "made") == code(Errno::Invalid));
        CHECK(w.rename("sub", name) == code(Errno::Invalid));
    }
    w.untouched();
}

TEST_CASE("the gate is asked again of what is open") {
    World w;
    REQUIRE(w.open("in.txt") == 0);
    const uint32_t file = w.opened();
    bool reads = true;
    w.state.allows = [&reads](const std::string&, bool write) { return reads && !write; };
    CHECK(w.call("fd_filestat_set_times", {file, 0, 0, 5}) == code(Errno::Access));
    CHECK(w.call("fd_filestat_set_times", {kGiven, 0, 0, 5}) == code(Errno::Access));
    CHECK(w.open("new.txt", 1, kRightRead) == code(Errno::Access));
    CHECK(w.open("in.txt", 8, kRightRead) == code(Errno::Access));
    CHECK(w.link("in.txt", "made") == code(Errno::Access));
    CHECK(w.readdir(kGiven) == 0);
    reads = false;
    CHECK(w.readdir(kGiven) == code(Errno::Access));
    CHECK(w.call("fd_filestat_get", {kGiven, 64}) == code(Errno::Access));
    CHECK(!fs::exists(w.given / "new.txt"));
    w.untouched();
}

TEST_CASE("a folder a link takes the place of leads nowhere") {
    World w;
    REQUIRE(w.open("sub", kFolder) == 0);
    const uint32_t sub = w.opened();
    fs::rename(w.given / "sub", w.given / "sub-before");
    if (!linkFolder(w.top / "outside", w.given / "sub")) return;
    CHECK(w.open("secret.txt", 0, kRightRead, true, sub) == code(Errno::NotCapable));
    CHECK(w.readdir(sub) == code(Errno::NotCapable));
    CHECK(w.call("fd_filestat_get", {sub, 64}) == code(Errno::NotCapable));
    w.untouched();
}

TEST_CASE("the gate is asked about the folders given, by their true names") {
    World w;
    std::vector<fs::path> spellings = {
        w.given / "refused-folder",
        w.given / "sub" / ".." / "refused-folder",
    };
    if (fs::exists(w.given / "REFUSED-Folder")) spellings.push_back(w.given / "REFUSED-Folder");
#ifdef _WIN32
    spellings.push_back(LR"(\\?\)" + (w.given / "refused-folder").native());
    if (const fs::path form = shortForm(w.given / "refused-folder"); !form.empty()) spellings.push_back(form);
#endif
    if (linkFolder(w.given / "refused-folder", w.top / "alias")) spellings.push_back(w.top / "alias");
    for (const fs::path& folder : spellings) {
        Options options;
        options.preopens.emplace_back("/", folder);
        options.allows = w.state.allows;
        const std::string name = utf8(folder);
        CHECK_MESSAGE(!opens(options), name.c_str());
    }
    // One relative to the working folder, or to a drive's.
    const fs::path before = fs::current_path();
    fs::current_path(w.given);
    std::vector<fs::path> relative = {"refused-folder", fs::path(".") / "refused-folder"};
#ifdef _WIN32
    relative.push_back(w.given.root_name().native() + L"refused-folder");
#endif
    for (const fs::path& folder : relative) {
        Options options;
        options.preopens.emplace_back("/", folder);
        options.allows = w.state.allows;
        const std::string name = utf8(folder);
        CHECK_MESSAGE(!opens(options), name.c_str());
    }
    fs::current_path(before);
}

TEST_CASE("arguments and environment are those given, and there are no sockets") {
    World w;
    const auto sizes = [&](Process& process, const char* function) {
        process.setMemory(w.memory.get());
        const Slot args[2] = {Slot::fromI32(0), Slot::fromI32(4)};
        Slot results[1];
        callFunc(process.function(function), args, results);
        CHECK(results[0].i32() == 0);
        return std::pair(w.state.load<uint32_t>(0), w.state.load<uint32_t>(4));
    };
    Process none{Options{}};
    CHECK(sizes(none, "environ_sizes_get") == std::pair<uint32_t, uint32_t>(0, 0));
    CHECK(sizes(none, "args_sizes_get") == std::pair<uint32_t, uint32_t>(0, 0));
    Options options;
    options.args = {"program", "one"};
    options.env = {{"NAME", "value"}};
    Process some(options);
    CHECK(sizes(some, "environ_sizes_get") == std::pair<uint32_t, uint32_t>(1, 11));
    CHECK(sizes(some, "args_sizes_get") == std::pair<uint32_t, uint32_t>(2, 12));

    for (const uint32_t fd : {0u, 1u, 2u, kGiven}) {
        CHECK(w.call("sock_accept", {fd, 0, 64}) == code(Errno::NotSocket));
        CHECK(w.call("sock_recv", {fd, 64, 0, 0, 32, 36}) == code(Errno::NotSocket));
        CHECK(w.call("sock_send", {fd, 64, 0, 0, 32}) == code(Errno::NotSocket));
        CHECK(w.call("sock_shutdown", {fd, 3}) == code(Errno::NotSocket));
    }
    CHECK(w.call("sock_accept", {99, 0, 64}) == code(Errno::BadFd));
}

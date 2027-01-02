// A native module's build in a process of its own (native_build.h): this
// executable run again with one argument, the job sent over a channel that
// stays open for as long as the build is wanted.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <climits>
#include <mach-o/dyld.h>
#endif
extern char** environ;
#endif

#include <brass/core/parallel_for.hpp>

#include "eval/code_cache_internal.h"
#include "eval/native_build.h"
#include "support/parallel.h"

namespace bronze::eval::cache::detail {

namespace {

constexpr uint32_t kJobMagic = 0x314A4E42u;  // "BNJ1"

// How the build's process ends when there is no module and it has said why
// itself. Not 1: on Windows that is the status of one that was killed.
constexpr int kNotBuilt = 3;

std::string& buildArgument() {
    static auto* s = new std::string();
    return *s;
}

void putStrs(std::string& out, const std::vector<std::string>& v) {
    putU64(out, v.size());
    for (const std::string& s : v) putStr(out, s);
}

std::vector<std::string> strs(Cursor& c) {
    std::vector<std::string> v(c.count(8));
    for (std::string& s : v) s = std::string(c.str());
    return v;
}

void putPath(std::string& out, const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    putStr(out, std::string_view(reinterpret_cast<const char*>(s.data()), s.size()));
}

std::filesystem::path path(Cursor& c) {
    const std::string_view s = c.str();
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

}  // namespace

bool nativeBuildsHaveProcess() { return !buildArgument().empty(); }

std::string packNativeBuildJob(const NativeBuildJob& job) {
    std::string out;
    putU32(out, kJobMagic);
    putU32(out, kVersion);
    putStr(out, job.dir);
    putU64(out, job.maxBytes);
    putU64(out, job.key.lo);
    putU64(out, job.key.hi);
    putU64(out, job.bzcChecksum);
    putStr(out, job.resName);
    putStr(out, job.entryText);
    putU64(out, job.functionCount);

    const EvalOptions& o = job.options;
    putStr(out, o.filename);
    putPath(out, o.entryResolvesAs);
    putU64(out, o.moduleRoots.size());
    for (const modules::ModuleRoot& r : o.moduleRoots) {
        putStr(out, r.prefix);
        putPath(out, r.target);
    }
    for (const bool b : {o.retainSource, o.classicScript, o.publishTopLevel, o.emitDebugInfo, o.moduleRegistry,
                         o.publishEntry, o.importsAtRun, o.madeByImport, o.evalCode.has_value(),
                         o.customModuleLoader != nullptr}) {
        putU32(out, b ? 1 : 0);
    }
    putStr(out, o.classicScriptMarker);
    putStr(out, o.evalCode.value_or(""));
    putStrs(out, o.externalModules);
    putStrs(out, o.runningModules);
    putU32(out, o.part ? 1 : 0);
    if (o.part) {
        putStrs(out, o.part->modules);
        putU32(out, o.part->entry ? 1 : 0);
        putStr(out, o.part->unit);
    }
    putStrs(out, o.extraModuleExtensions);
    const modules::CompileSettings& s = o.settings;
    putStr(out, s.tsconfigPath);
    putStrs(out, s.conditions);
    putU32(out, s.development ? 1 : 0);
    putU32(out, s.commonJsEntry ? 1 : 0);
    putU32(out, s.classicJsx ? (*s.classicJsx ? 2 : 1) : 0);
    putStr(out, s.jsxImportSource);
    putStr(out, s.jsxFactory);
    putStr(out, s.jsxFragmentFactory);

    putStrs(out, job.inputs.hostGlobals);
    putStr(out, job.inputs.manifestJson);
    putStr(out, job.inputs.feedbackText);
    return out;
}

bool unpackNativeBuildJob(std::string_view bytes, NativeBuildJob& job) {
    Cursor c(bytes);
    if (c.u32() != kJobMagic || c.u32() != kVersion) return false;
    const auto str = [&] { return std::string(c.str()); };
    const auto flag = [&] { return c.u32() != 0; };
    job.dir = str();
    job.maxBytes = c.u64();
    job.key.lo = c.u64();
    job.key.hi = c.u64();
    job.bzcChecksum = c.u64();
    job.resName = str();
    job.entryText = str();
    job.functionCount = static_cast<size_t>(c.u64());

    EvalOptions& o = job.options;
    o.filename = str();
    o.entryResolvesAs = path(c);
    o.moduleRoots.resize(c.count(16));
    for (modules::ModuleRoot& r : o.moduleRoots) {
        r.prefix = str();
        r.target = path(c);
    }
    o.retainSource = flag();
    o.classicScript = flag();
    o.publishTopLevel = flag();
    o.emitDebugInfo = flag();
    o.moduleRegistry = flag();
    o.publishEntry = flag();
    o.importsAtRun = flag();
    o.madeByImport = flag();
    const bool evalCode = flag();
    // (A program that used the loader is not cached: only that there is one
    // is part of the key.)
    if (flag()) o.customModuleLoader = [](const std::filesystem::path&) { return modules::CustomModuleResult{}; };
    o.classicScriptMarker = str();
    std::string evalText = str();
    if (evalCode) o.evalCode = std::move(evalText);
    o.externalModules = strs(c);
    o.runningModules = strs(c);
    o.externalModulesCaptured = true;
    if (flag()) {
        o.part.emplace();
        o.part->modules = strs(c);
        o.part->entry = flag();
        o.part->unit = str();
    }
    o.extraModuleExtensions = strs(c);
    modules::CompileSettings& s = o.settings;
    s.tsconfigPath = str();
    s.conditions = strs(c);
    s.development = flag();
    s.commonJsEntry = flag();
    if (const uint32_t jsx = c.u32()) s.classicJsx = jsx == 2;
    s.jsxImportSource = str();
    s.jsxFactory = str();
    s.jsxFragmentFactory = str();

    job.inputs.hostGlobals = strs(c);
    job.inputs.manifestJson = str();
    job.inputs.feedbackText = str();
    if (!c.ok() || !c.atEnd()) return false;
    if (!job.inputs.manifestJson.empty()) {
        std::string err;
        job.inputs.nativeManifest = lower::NativeManifest::parse(job.inputs.manifestJson, "<registry>", err);
        if (!job.inputs.nativeManifest) return false;
    }
    return true;
}

// ---- the app's side ------------------------------------------------------

struct NativeBuildProcess::State {
    std::mutex mutex;
    std::condition_variable cv;
    bool ended = false;    // and reaped: its id may be another's now
    bool stopped = false;  // by stop()
    int status = -1;       // its exit status, or 256 + the signal (or exception) that ended it
#ifdef _WIN32
    HANDLE process = nullptr;
    HANDLE group = nullptr;  // a job object: what is in it ends when the last handle to it does
    HANDLE channel = nullptr;
    ~State() {
        if (channel) CloseHandle(channel);
        if (process) CloseHandle(process);
        if (group) CloseHandle(group);
    }
    bool send(const char* data, size_t n) {
        while (n > 0) {
            DWORD wrote = 0;
            const DWORD some = static_cast<DWORD>(std::min<size_t>(n, size_t{1} << 20));
            if (!WriteFile(channel, data, some, &wrote, nullptr) || wrote == 0) return false;
            data += wrote;
            n -= wrote;
        }
        return true;
    }
    void kill() {
        if (process) TerminateProcess(process, 1);
    }
    int wait() {
        WaitForSingleObject(process, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(process, &code);
        return code < 256 ? static_cast<int>(code) : 256 + static_cast<int>(code & 0xFFFF);
    }
#else
    pid_t pid = -1;
    int channel = -1;
    ~State() {
        if (channel >= 0) ::close(channel);
    }
    bool send(const char* data, size_t n) {
        while (n > 0) {
#ifdef MSG_NOSIGNAL
            const ssize_t wrote = ::send(channel, data, n, MSG_NOSIGNAL);
#else
            const ssize_t wrote = ::send(channel, data, n, 0);  // (SO_NOSIGPIPE)
#endif
            if (wrote < 0 && errno == EINTR) continue;
            if (wrote <= 0) return false;
            data += wrote;
            n -= static_cast<size_t>(wrote);
        }
        return true;
    }
    void kill() {
        if (pid > 0) ::kill(pid, SIGKILL);
    }
#endif
};

NativeBuildProcess::NativeBuildProcess(std::shared_ptr<State> state) : state_(std::move(state)) {
    // Waits for the process on a thread nobody waits for: the system takes a
    // while to end one that holds gigabytes.
    std::thread([state = state_] {
#ifdef _WIN32
        const int status = state->wait();
        std::lock_guard<std::mutex> lock(state->mutex);
#else
        // Known to have ended before it is reaped, so that kill() never
        // signals an id that has gone to another process.
        siginfo_t info{};
        while (::waitid(P_PID, static_cast<id_t>(state->pid), &info, WEXITED | WNOWAIT) < 0 && errno == EINTR) {
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        int raw = 0;
        int status = -1;
        pid_t r;
        while ((r = ::waitpid(state->pid, &raw, 0)) < 0 && errno == EINTR) {
        }
        if (r == state->pid) status = WIFEXITED(raw) ? WEXITSTATUS(raw) : 256 + (WIFSIGNALED(raw) ? WTERMSIG(raw) : 0);
#endif
        state->status = status;
        state->ended = true;
        state->cv.notify_all();
    }).detach();
}

NativeBuildProcess::~NativeBuildProcess() { stop(); }

void NativeBuildProcess::stop() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->ended) return;
    state_->stopped = true;
    state_->kill();
    state_->cv.notify_all();
}

/// The memory nothing uses now, in bytes; 0 where the system does not say.
static uint64_t memoryToSpare() {
#ifdef _WIN32
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys : 0;
#elif defined(__linux__)
    unsigned long long kb = 0;
    if (std::FILE* f = std::fopen("/proc/meminfo", "r")) {
        char line[128];
        while (std::fgets(line, sizeof(line), f)) {
            if (std::sscanf(line, "MemAvailable: %llu", &kb) == 1) break;
        }
        std::fclose(f);
    }
    return kb * 1024;
#else
    return 0;
#endif
}

bool NativeBuildProcess::run(const NativeBuildJob& job, std::string& err) {
    err.clear();
    const std::string bytes = packNativeBuildJob(job);
    // A build takes some hundreds of times its program's size. Where that is not to
    // spare it would push the app itself out to the disk: the app does without.
    const uint64_t spare = memoryToSpare(), wants = uint64_t(bytes.size()) * 350 + (uint64_t(1) << 31);
    if (spare != 0 && bytes.size() > (1u << 20) && spare < wants) {
        err = "it wants about " + std::to_string(wants >> 20) + " MB of memory, and " + std::to_string(spare >> 20) + " MB are free";
        return false;
    }
    std::string size;
    putU64(size, bytes.size());
    // One that ends before it has read it all says so by its status.
    (void)(state_->send(size.data(), size.size()) && state_->send(bytes.data(), bytes.size()));
    std::unique_lock<std::mutex> lock(state_->mutex);
    state_->cv.wait(lock, [&] { return state_->ended || state_->stopped; });
    if (state_->stopped) return false;
    if (state_->status >= 256) err = "its process was ended (" + std::to_string(state_->status - 256) + ")";
    else if (state_->status != 0 && state_->status != kNotBuilt) err = "its process ended with status " + std::to_string(state_->status);
    return state_->status == 0;
}

#ifdef _WIN32
std::shared_ptr<NativeBuildProcess> NativeBuildProcess::start(std::string& err) {
    const auto failed = [&](const char* what) {
        err = std::string(what) + " failed (error " + std::to_string(GetLastError()) + ")";
        return nullptr;
    };
    std::wstring self(1024, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
        if (n == 0) return failed("GetModuleFileName");
        if (n < self.size()) {
            self.resize(n);
            break;
        }
        self.resize(self.size() * 2);
    }
    const std::string& arg = buildArgument();
    std::wstring cmd = L"\"" + self + L"\" " + std::wstring(arg.begin(), arg.end());

    auto state = std::make_shared<State>();
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in = nullptr;
    if (!CreatePipe(&in, &state->channel, &sa, 0)) return failed("CreatePipe");
    SetHandleInformation(state->channel, HANDLE_FLAG_INHERIT, 0);
    HANDLE null = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (null == INVALID_HANDLE_VALUE) null = nullptr;
    // What it has to say goes where this process's errors do, if anywhere.
    HANDLE errors = nullptr;
    const HANDLE ours = GetStdHandle(STD_ERROR_HANDLE);
    if (ours && ours != INVALID_HANDLE_VALUE &&
        !DuplicateHandle(GetCurrentProcess(), ours, GetCurrentProcess(), &errors, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        errors = nullptr;
    }

    // It inherits these handles and no other of the app's.
    std::vector<HANDLE> inherit{in};
    if (null) inherit.push_back(null);
    if (errors) inherit.push_back(errors);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = null;
    si.StartupInfo.hStdError = errors ? errors : null;
    SIZE_T listBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &listBytes);
    std::vector<char> list(listBytes);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list.data());
    PROCESS_INFORMATION pi{};
    BOOL ok = InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &listBytes);
    if (ok) {
        ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(),
                                       inherit.size() * sizeof(HANDLE), nullptr, nullptr) &&
             CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | CREATE_SUSPENDED | IDLE_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT,
                            nullptr, nullptr, &si.StartupInfo, &pi);
        const DWORD why = GetLastError();
        DeleteProcThreadAttributeList(si.lpAttributeList);
        SetLastError(why);
    }
    const DWORD why = GetLastError();
    CloseHandle(in);
    if (null) CloseHandle(null);
    if (errors) CloseHandle(errors);
    SetLastError(why);
    if (!ok) return failed("CreateProcess");

    state->process = pi.hProcess;
    state->group = CreateJobObjectW(nullptr, nullptr);
    if (state->group) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(state->group, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        AssignProcessToJobObject(state->group, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return std::shared_ptr<NativeBuildProcess>(new NativeBuildProcess(std::move(state)));
}
#else
std::shared_ptr<NativeBuildProcess> NativeBuildProcess::start(std::string& err) {
#ifdef __APPLE__
    char self[PATH_MAX];
    uint32_t selfSize = sizeof(self);
    if (_NSGetExecutablePath(self, &selfSize) != 0) {
        err = "this executable's path is not known";
        return nullptr;
    }
#else
    // Not a path: this very file, though another has taken its name since.
    static char self[] = "/proc/self/exe";
#endif
    auto state = std::make_shared<State>();
    int ends[2];
#ifdef SOCK_CLOEXEC
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) {
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0) {
#endif
        err = std::string("socketpair: ") + std::strerror(errno);
        return nullptr;
    }
#ifndef SOCK_CLOEXEC
    ::fcntl(ends[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(ends[1], F_SETFD, FD_CLOEXEC);
#endif
#ifdef SO_NOSIGPIPE
    const int on = 1;
    ::setsockopt(ends[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    state->channel = ends[0];

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, ends[1], 0);
    posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef __APPLE__
    // It inherits what is named here and nothing else of the app's.
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
    posix_spawn_file_actions_adddup2(&files, 2, 2);
#endif
    sigset_t none, usual;
    sigemptyset(&none);
    sigemptyset(&usual);
    for (const int s : {SIGPIPE, SIGCHLD, SIGINT, SIGTERM, SIGHUP}) sigaddset(&usual, s);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setsigdefault(&attr, &usual);
    posix_spawnattr_setflags(&attr, flags);
    char* const argv[] = {self, buildArgument().data(), nullptr};
    const int failed = ::posix_spawn(&state->pid, self, &files, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attr);
    ::close(ends[1]);
    if (failed != 0) {
        err = std::string("posix_spawn: ") + std::strerror(failed);
        return nullptr;
    }
    return std::shared_ptr<NativeBuildProcess>(new NativeBuildProcess(std::move(state)));
}
#endif

// ---- the build's side ----------------------------------------------------

namespace {

// Up to `n` bytes of the channel; 0 when the app has gone.
size_t receive(char* data, size_t n) {
#ifdef _WIN32
    DWORD got = 0;
    if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), data, static_cast<DWORD>(std::min<size_t>(n, size_t{1} << 20)), &got,
                  nullptr)) {
        return 0;
    }
    return got;
#else
    for (;;) {
        const ssize_t got = ::read(0, data, n);
        if (got < 0 && errno == EINTR) continue;
        return got > 0 ? static_cast<size_t>(got) : 0;
    }
#endif
}

bool receiveAll(char* data, size_t n) {
    while (n > 0) {
        const size_t got = receive(data, n);
        if (got == 0) return false;
        data += got;
        n -= got;
    }
    return true;
}

// Nothing here is worth the time a tidy exit takes.
[[noreturn]] void leave(int status) {
    std::fflush(stderr);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(status));
    std::abort();
#else
    ::_exit(status);
#endif
}

constexpr uint64_t kLargestJob = uint64_t{1} << 30;

int buildReceivedJob() {
    std::string size(8, '\0');
    if (!receiveAll(size.data(), size.size())) return 1;
    Cursor sizeCursor(size);
    const uint64_t n = sizeCursor.u64();
    if (n > kLargestJob) return 1;
    std::string bytes(static_cast<size_t>(n), '\0');
    if (!receiveAll(bytes.data(), bytes.size())) return 1;
    // Nothing more is sent: what ends this read is the app's end.
    std::thread([] {
        char c;
        while (receive(&c, 1) != 0) {
        }
        leave(1);
    }).detach();

    brass::make_thread_background();
    makeThreadBackground(&brass::make_thread_background);
#ifdef __linux__
    // Should memory run out, this goes and not the app.
    if (std::FILE* f = std::fopen("/proc/self/oom_score_adj", "w")) {
        std::fputs("1000", f);
        std::fclose(f);
    }
#endif

    NativeBuildJob job;
    if (!unpackNativeBuildJob(bytes, job)) {
        std::fprintf(stderr, "bronze: code cache: a native module's build could not be read\n");
        return kNotBuilt;
    }
    bytes = {};
    // The key is of everything a compile reads, this binary included: another
    // one is another program, or another compiler.
    const modules::ModuleOptions modOpts = bronze::eval::detail::moduleOptionsFor(job.options);
    if (bronze::eval::detail::programKey(processKeyMaterial(), job.options, modOpts, job.inputs, job.entryText) !=
        job.key) {
        std::fprintf(stderr, "bronze: code cache: native module for %s not built: its process sees another program\n",
                     job.options.filename.c_str());
        return kNotBuilt;
    }
    return buildNativeModuleHere(job, nullptr) ? 0 : kNotBuilt;
}

}  // namespace

}  // namespace bronze::eval::cache::detail

namespace bronze::eval {

void serveNativeBuilds(int argc, char** argv, const char* argument) {
    namespace d = cache::detail;
    if (argc == 2 && argv[1] && std::strcmp(argv[1], argument) == 0) {
        int status = 1;
        try {
            status = d::buildReceivedJob();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "bronze: code cache: native module not built: %s\n", e.what());
            status = d::kNotBuilt;
        } catch (...) {
        }
        d::leave(status);
    }
    d::buildArgument() = argument;
}

}  // namespace bronze::eval

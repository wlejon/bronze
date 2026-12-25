// `bronze debug` for an editor: the Debug Adapter Protocol on stdin and stdout.
//
// The program runs on the main thread. A second thread reads requests and
// answers those that need no JavaScript; the rest go to the thread that is
// paused, which answers them from inside Delegate::paused. What the program
// prints goes through a pipe and on to the editor as output events, stdout
// being the protocol's.

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "cli/debug_cmd.h"
#include "cli/debug_json.h"
#include "embed/embed.h"
#include "host/cli_sys.h"
#include "modules/json_file.h"

namespace bronze::cli {

namespace {

namespace debug = embed::debug;
using modules::jsonMember;
using modules::jsonText;

// ---- file descriptors ------------------------------------------------------

#if defined(_WIN32)
int readFd(int fd, char* out, unsigned size) { return _read(fd, out, size); }
int writeFd(int fd, const char* data, unsigned size) { return _write(fd, data, size); }
int copyFd(int fd) { return _dup(fd); }
void replaceFd(int from, int to) { (void)_dup2(from, to); }
void closeFd(int fd) { _close(fd); }
bool makePipe(int (&ends)[2]) { return _pipe(ends, 1 << 16, _O_BINARY | _O_NOINHERIT) == 0; }
int openNull() {
    int fd = -1;
    return _sopen_s(&fd, "NUL", _O_WRONLY | _O_BINARY, _SH_DENYNO, 0) == 0 ? fd : -1;
}
void binary(int fd) { _setmode(fd, _O_BINARY); }
#else
int readFd(int fd, char* out, unsigned size) { return static_cast<int>(::read(fd, out, size)); }
int writeFd(int fd, const char* data, unsigned size) { return static_cast<int>(::write(fd, data, size)); }
int copyFd(int fd) { return ::dup(fd); }
void replaceFd(int from, int to) { (void)::dup2(from, to); }
void closeFd(int fd) { ::close(fd); }
bool makePipe(int (&ends)[2]) { return ::pipe(ends) == 0; }
int openNull() { return ::open("/dev/null", O_WRONLY); }
void binary(int) {}
#endif

constexpr uint64_t kFramesPerThread = 10000;
constexpr uint64_t kHandlesPerThread = 1000000;

uint64_t numberOf(const json::Value* v, uint64_t otherwise = 0) {
    return v && v->kind == json::Value::Kind::Number && v->number >= 0 && v->number < 9e15
               ? static_cast<uint64_t>(v->number)
               : otherwise;
}

bool isTrue(const json::Value* v) { return v && v->kind == json::Value::Kind::Bool && v->boolean; }
bool isFalse(const json::Value* v) { return v && v->kind == json::Value::Kind::Bool && !v->boolean; }

const char* typeText(embed::Value v) {
    if (embed::isUndefined(v)) return "undefined";
    if (embed::isNull(v)) return "null";
    if (embed::isString(v)) return "string";
    if (embed::isNumber(v)) return "number";
    if (embed::isBool(v)) return "boolean";
    if (embed::isBigInt(v)) return "bigint";
    if (embed::isSymbol(v)) return "symbol";
    return embed::isFunction(v) ? "function" : "object";
}

struct Request {
    uint64_t seq = 0;
    std::string command;
    json::ValuePtr message;
    const json::Value* arguments = nullptr;  // in `message`; null when there are none

    const json::Value* argument(std::string_view name) const {
        return arguments ? jsonMember(*arguments, name) : nullptr;
    }
    std::string textOf(std::string_view name) const { return jsonText(argument(name)); }
};

// What a `variablesReference` stands for while its thread is paused.
struct Handle {
    size_t frame = 0;
    size_t scope = 0;
    bool isScope = false;
    embed::Persistent object;
};

struct Stopped {
    uint64_t thread = 0;
    std::deque<std::shared_ptr<Request>> requests;  // under the adapter's mutex
    std::condition_variable arrived;
    std::vector<Handle> handles;
    // Properties dataBreakpointInfo was asked about, by data id.
    std::map<std::string, std::pair<size_t, std::string>> watchable;
};

class Adapter : public debug::Delegate {
public:
    explicit Adapter(DebugProgram program) : program_(std::move(program)) {}

    int run() {
        binary(0);
        out_ = copyFd(1);
        binary(out_);
        std::thread([this] { readRequests(); }).detach();
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [&] { return launched_ && configured_; });
        }
        redirect();
        embed::setupIo();
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        if (stopOnEntry_) debug::pauseAtNextStatement();
        return runDebugged(program_, uncaught_, [this] { ended(); });
    }

    // ---- Delegate ----------------------------------------------------------

    debug::Resume paused(debug::Paused& at) override {
        std::fflush(stdout);
        std::fflush(stderr);
        Stopped here;
        here.thread = at.thread();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_[here.thread] = &here;
        }
        sendStopped(at);
        std::optional<debug::Resume> how;
        while (!how) {
            std::shared_ptr<Request> request;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                here.arrived.wait(lock, [&] { return !here.requests.empty(); });
                request = here.requests.front();
                here.requests.pop_front();
            }
            how = answerPaused(here, at, *request);
        }
        std::deque<std::shared_ptr<Request>> late;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_.erase(here.thread);
            late.swap(here.requests);
        }
        for (const auto& r : late) refuse(*r, "the thread is running");
        return *how;
    }

    void scriptLoaded(const debug::ScriptInfo& script) override {
        event("loadedSource", JsonObject().text("reason", "new").raw("source", source(script.file, script.id)));
    }

    void logged(uint32_t, const debug::Location& at, const std::string& text) override {
        JsonObject body;
        body.text("category", "console").text("output", text + "\n").raw("source", source(at.file, 0));
        body.number("line", toClient(at.line, lineBase_)).number("column", toClient(at.column, columnBase_));
        event("output", body);
    }

    void breakpointResolved(uint32_t id, const debug::BreakpointStatus&) override {
        event("breakpoint", JsonObject().text("reason", "changed").raw("breakpoint", breakpoint(id)));
    }

private:
    // ---- the wire ----------------------------------------------------------

    void send(JsonObject& message) {
        std::lock_guard<std::mutex> lock(outMutex_);
        const std::string body = message.number("seq", ++seq_).str();
        const std::string all = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        for (size_t at = 0; at < all.size();) {
            const auto size = static_cast<unsigned>(std::min<size_t>(all.size() - at, 1 << 16));
            const int n = writeFd(out_, all.data() + at, size);
            if (n <= 0) return;
            at += static_cast<size_t>(n);
        }
    }

    void event(const char* name, const JsonObject& body = {}) {
        JsonObject message;
        message.text("type", "event").text("event", name).raw("body", body.str());
        send(message);
    }

    void respond(const Request& to, const JsonObject& body = {}) {
        JsonObject message;
        message.text("type", "response").number("request_seq", to.seq).flag("success", true);
        message.text("command", to.command).raw("body", body.str());
        send(message);
    }

    void refuse(const Request& to, const std::string& why) {
        JsonObject message;
        message.text("type", "response").number("request_seq", to.seq).flag("success", false);
        message.text("command", to.command).text("message", why);
        send(message);
    }

    bool readExactly(std::string& out, size_t size) {
        out.resize(size);
        for (size_t at = 0; at < size;) {
            const auto part = static_cast<unsigned>(std::min<size_t>(size - at, 1 << 16));
            const int n = readFd(0, out.data() + at, part);
            if (n <= 0) return false;
            at += static_cast<size_t>(n);
        }
        return true;
    }

    // One message's bytes after its header; false at the end of the input.
    bool readMessage(std::string& body) {
        size_t length = 0;
        std::string line;
        while (true) {
            char c = 0;
            if (readFd(0, &c, 1) != 1) return false;
            if (c != '\n') {
                line += c;
                continue;
            }
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) {
                if (length != 0) return readExactly(body, length);
                continue;
            }
            constexpr std::string_view kLength = "Content-Length:";
            if (line.compare(0, kLength.size(), kLength) == 0) {
                length = static_cast<size_t>(std::strtoull(line.c_str() + kLength.size(), nullptr, 10));
            }
            line.clear();
        }
    }

    void readRequests() {
        std::string body;
        while (readMessage(body)) {
            auto request = std::make_shared<Request>();
            std::string error;
            request->message = json::parse(modules::jsonUnits(body), error);
            if (!request->message || jsonText(jsonMember(*request->message, "type")) != "request") continue;
            request->seq = numberOf(jsonMember(*request->message, "seq"));
            request->command = jsonText(jsonMember(*request->message, "command"));
            request->arguments = jsonMember(*request->message, "arguments");
            take(request);
        }
        // The editor is gone, and the program with it.
        std::_Exit(0);
    }

    // ---- the program's output ----------------------------------------------

    void redirect() {
        redirectOne(1, "stdout");
        redirectOne(2, "stderr");
    }

    void redirectOne(int fd, const char* category) {
        int ends[2] = {-1, -1};
        if (!makePipe(ends)) return;
        replaceFd(ends[1], fd);
        closeFd(ends[1]);
        readers_.emplace_back([this, from = ends[0], category] {
            char buffer[4096];
            std::string held;
            while (true) {
                const int n = readFd(from, buffer, sizeof(buffer));
                if (n <= 0) break;
                held.append(buffer, static_cast<size_t>(n));
                // A character cut in two waits for its other half.
                size_t whole = held.size();
                size_t tail = 0;
                while (tail < 3 && tail < whole && (static_cast<unsigned char>(held[whole - 1 - tail]) & 0xC0) == 0x80) {
                    ++tail;
                }
                if (tail < whole) {
                    const auto lead = static_cast<unsigned char>(held[whole - 1 - tail]);
                    const size_t need = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
                    if (need > tail) whole -= tail + 1;
                }
                if (whole == 0) continue;
                event("output", JsonObject().text("category", category).text("output", held.substr(0, whole)));
                held.erase(0, whole);
            }
            if (!held.empty()) event("output", JsonObject().text("category", category).text("output", held));
            closeFd(from);
        });
    }

    // On the program's thread, when it has ended.
    void ended() {
        if (!uncaught_.empty()) std::fprintf(stderr, "%s\n", uncaught_.c_str());
        std::fflush(stdout);
        std::fflush(stderr);
        const int nothing = openNull();
        if (nothing >= 0) {
            // The pipes end with their last writer, and their readers with them.
            replaceFd(nothing, 1);
            replaceFd(nothing, 2);
            closeFd(nothing);
            for (std::thread& t : readers_) t.join();
        } else {
            for (std::thread& t : readers_) t.detach();
        }
        readers_.clear();
        debug::detach();
        // The system keeps the low byte of a code on the platforms that have
        // signals, and all of it on Windows; the editor is told what was given.
        const int code = host::requestedExitCode().value_or(uncaught_.empty() ? 0 : 1);
        event("exited", JsonObject().raw("exitCode", std::to_string(code)));
        event("terminated");
    }

    // ---- requests ----------------------------------------------------------

    static uint64_t toClient(uint32_t ours, uint32_t base) { return ours + base > 0 ? ours + base - 1 : 0; }
    static uint32_t fromClient(uint64_t theirs, uint32_t base) { return static_cast<uint32_t>(theirs + 1 - base); }

    static std::string source(const std::string& file, uint32_t script) {
        std::error_code ec;
        const std::filesystem::path path = std::filesystem::absolute(file, ec);
        JsonObject s;
        s.text("name", std::filesystem::path(file).filename().string());
        if (!ec && std::filesystem::exists(path, ec)) s.text("path", path.string());
        else if (script != 0) s.number("sourceReference", script);
        return s.str();
    }

    std::string breakpoint(uint32_t id) {
        const debug::BreakpointStatus status = debug::breakpointStatus(id);
        JsonObject b;
        b.number("id", id).flag("verified", status.verified);
        if (status.verified) {
            b.number("line", toClient(status.location.line, lineBase_));
            b.number("column", toClient(status.location.column, columnBase_));
            b.raw("source", source(status.location.file, 0));
        } else {
            b.text("message", "no loaded file has a statement there yet");
        }
        return b.str();
    }

    // "5", ">= 5" and "> 5": from which time on it stops.
    static uint32_t ignoredBy(const std::string& hits) {
        const size_t digit = hits.find_first_of("0123456789");
        if (digit == std::string::npos) return 0;
        const auto n = static_cast<uint32_t>(std::strtoul(hits.c_str() + digit, nullptr, 10));
        const bool after = hits.find('>') != std::string::npos && hits.find('=') == std::string::npos;
        return after || n == 0 ? n : n - 1;
    }

    // Replaces the breakpoints of `group` by those of a request.
    void setBreakpoints(const Request& request, const std::string& group, const std::string& file) {
        for (uint32_t id : std::exchange(groups_[group], {})) debug::removeBreakpoint(id);
        std::vector<std::string> made;
        const json::Value* list = request.argument("breakpoints");
        if (list && list->kind == json::Value::Kind::Array) {
            for (const auto& b : list->elements) {
                debug::BreakpointSpec spec;
                spec.file = file;
                spec.function = jsonText(jsonMember(*b, "name"));
                if (!file.empty()) {
                    spec.line = fromClient(numberOf(jsonMember(*b, "line")), lineBase_);
                    if (const json::Value* column = jsonMember(*b, "column")) {
                        spec.column = fromClient(numberOf(column), columnBase_);
                    }
                }
                spec.condition = jsonText(jsonMember(*b, "condition"));
                spec.logMessage = jsonText(jsonMember(*b, "logMessage"));
                spec.ignore = ignoredBy(jsonText(jsonMember(*b, "hitCondition")));
                const uint32_t id = debug::setBreakpoint(std::move(spec));
                groups_[group].push_back(id);
                made.push_back(breakpoint(id));
            }
        }
        respond(request, JsonObject().raw("breakpoints", jsonArray(made)));
    }

    void take(const std::shared_ptr<Request>& shared) {
        const Request& r = *shared;
        const std::string& c = r.command;
        if (c == "initialize") {
            if (isFalse(r.argument("linesStartAt1"))) lineBase_ = 0;
            if (isFalse(r.argument("columnsStartAt1"))) columnBase_ = 0;
            initialize(r);
        } else if (c == "launch") {
            launch(r);
        } else if (c == "configurationDone") {
            respond(r);
            std::lock_guard<std::mutex> lock(mutex_);
            configured_ = true;
            changed_.notify_all();
        } else if (c == "setBreakpoints") {
            const json::Value* from = r.argument("source");
            std::string path = from ? jsonText(jsonMember(*from, "path")) : std::string();
            if (path.empty() && from) path = jsonText(jsonMember(*from, "name"));
            setBreakpoints(r, "file:" + path, path);
        } else if (c == "setFunctionBreakpoints") {
            setBreakpoints(r, "functions", "");
        } else if (c == "setExceptionBreakpoints") {
            debug::ExceptionMode mode = debug::ExceptionMode::None;
            if (const json::Value* filters = r.argument("filters"); filters) {
                for (const auto& f : filters->elements) {
                    const std::string name = jsonText(f.get());
                    if (name == "all") mode = debug::ExceptionMode::All;
                    else if (name == "uncaught" && mode == debug::ExceptionMode::None) mode = debug::ExceptionMode::Uncaught;
                }
            }
            debug::setExceptionMode(mode);
            respond(r);
        } else if (c == "breakpointLocations") {
            breakpointLocations(r);
        } else if (c == "threads") {
            std::vector<std::string> list;
            for (const debug::ThreadInfo& t : debug::threads()) {
                list.push_back(JsonObject().number("id", t.id).text("name", t.name).str());
            }
            respond(r, JsonObject().raw("threads", jsonArray(list)));
        } else if (c == "pause") {
            debug::requestPause(numberOf(r.argument("threadId")));
            respond(r);
        } else if (c == "loadedSources") {
            std::vector<std::string> list;
            for (const debug::ScriptInfo& s : debug::scripts()) list.push_back(source(s.file, s.id));
            respond(r, JsonObject().raw("sources", jsonArray(list)));
        } else if (c == "source") {
            uint64_t id = numberOf(r.argument("sourceReference"));
            if (const json::Value* s = r.argument("source"); id == 0 && s) id = numberOf(jsonMember(*s, "sourceReference"));
            respond(r, JsonObject().text("content", debug::scriptText(static_cast<uint32_t>(id))));
        } else if (c == "disconnect" || c == "terminate") {
            respond(r);
            if (c == "terminate") event("terminated");
            std::_Exit(0);
        } else {
            forward(shared);
        }
    }

    // To the thread the request is about, if that is paused.
    void forward(const std::shared_ptr<Request>& r) {
        uint64_t thread = numberOf(r->argument("threadId"));
        if (thread == 0) thread = numberOf(r->argument("frameId")) / kFramesPerThread;
        if (thread == 0) thread = numberOf(r->argument("variablesReference")) / kHandlesPerThread;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = thread == 0 ? stopped_.begin() : stopped_.find(thread);
            if (it != stopped_.end()) {
                it->second->requests.push_back(r);
                it->second->arrived.notify_all();
                return;
            }
        }
        refuse(*r, "the program is running");
    }

    void initialize(const Request& r) {
        JsonObject can;
        for (const char* name :
             {"supportsConfigurationDoneRequest", "supportsFunctionBreakpoints", "supportsConditionalBreakpoints",
              "supportsHitConditionalBreakpoints", "supportsLogPoints", "supportsEvaluateForHovers",
              "supportsSetVariable", "supportsExceptionInfoRequest", "supportsLoadedSourcesRequest",
              "supportsBreakpointLocationsRequest", "supportsDataBreakpoints", "supportsTerminateRequest"}) {
            can.flag(name, true);
        }
        const std::string all = JsonObject().text("filter", "all").text("label", "Every exception").str();
        const std::string uncaught =
            JsonObject().text("filter", "uncaught").text("label", "Uncaught exceptions").flag("default", true).str();
        can.raw("exceptionBreakpointFilters", jsonArray({all, uncaught}));
        respond(r, can);
        event("initialized");
    }

    void launch(const Request& r) {
        if (const std::string cwd = r.textOf("cwd"); !cwd.empty()) {
            std::error_code ec;
            std::filesystem::current_path(cwd, ec);
            if (ec) return refuse(r, "cannot run in " + cwd);
        }
        if (const std::string file = r.textOf("program"); !file.empty()) program_.file = file;
        if (program_.file.empty()) return refuse(r, "launch names no \"program\"");
        if (const json::Value* args = r.argument("args"); args && args->kind == json::Value::Kind::Array) {
            program_.args.clear();
            for (const auto& a : args->elements) program_.args.push_back(jsonText(a.get()));
        }
        stopOnEntry_ = isTrue(r.argument("stopOnEntry"));
        if (isTrue(r.argument("noDebug"))) debug::detach();
        respond(r);
        std::lock_guard<std::mutex> lock(mutex_);
        launched_ = true;
        changed_.notify_all();
    }

    void breakpointLocations(const Request& r) {
        const json::Value* from = r.argument("source");
        const std::string path = from ? jsonText(jsonMember(*from, "path")) : std::string();
        const uint32_t line = fromClient(numberOf(r.argument("line")), lineBase_);
        const json::Value* endLine = r.argument("endLine");
        const uint32_t last = endLine ? fromClient(numberOf(endLine), lineBase_) : line;
        std::vector<std::string> list;
        for (const debug::Location& at : debug::breakpointLocations(path, line, last)) {
            list.push_back(JsonObject()
                               .number("line", toClient(at.line, lineBase_))
                               .number("column", toClient(at.column, columnBase_))
                               .str());
        }
        respond(r, JsonObject().raw("breakpoints", jsonArray(list)));
    }

    // ---- while paused, on the program's thread -----------------------------

    void sendStopped(debug::Paused& at) {
        JsonObject body;
        const char* reason = "step";
        switch (at.reason()) {
            case debug::PauseReason::Step: break;
            case debug::PauseReason::Breakpoint: reason = "breakpoint"; break;
            case debug::PauseReason::DebuggerStatement: reason = "breakpoint"; break;
            case debug::PauseReason::Exception: reason = "exception"; break;
            case debug::PauseReason::Requested: reason = "pause"; break;
            case debug::PauseReason::PropertyWrite: reason = "data breakpoint"; break;
        }
        body.text("reason", reason).number("threadId", at.thread()).flag("allThreadsStopped", false);
        if (at.reason() == debug::PauseReason::Exception) body.text("text", debug::describe(at.value()));
        if (at.reason() == debug::PauseReason::PropertyWrite) body.text("text", at.write());
        std::vector<std::string> ids;
        for (uint32_t id : at.breakpoints()) ids.push_back(std::to_string(id));
        if (!ids.empty()) body.raw("hitBreakpointIds", jsonArray(ids));
        event("stopped", body);
    }

    static uint64_t frameId(const Stopped& s, size_t index) { return s.thread * kFramesPerThread + index + 1; }
    static size_t frameIndex(const Request& r) {
        const uint64_t id = numberOf(r.argument("frameId"));
        return id == 0 ? 0 : static_cast<size_t>(id % kFramesPerThread) - 1;
    }

    static uint64_t addHandle(Stopped& s, Handle handle) {
        s.handles.push_back(std::move(handle));
        return s.thread * kHandlesPerThread + s.handles.size();
    }

    static Handle* handleOf(Stopped& s, uint64_t reference) {
        const uint64_t index = reference % kHandlesPerThread;
        return index == 0 || index > s.handles.size() ? nullptr : &s.handles[index - 1];
    }

    // A value as `variables`, `evaluate` and `setVariable` answer with it.
    static void addValue(Stopped& s, JsonObject& to, const char* member, embed::Value value, size_t frame) {
        to.text(member, debug::describe(value)).text("type", typeText(value));
        uint64_t reference = 0;
        if (embed::isObject(value)) {
            Handle h;
            h.frame = frame;
            h.object.set(value);
            reference = addHandle(s, std::move(h));
        }
        to.number("variablesReference", reference);
    }

    std::optional<debug::Resume> answerPaused(Stopped& s, debug::Paused& at, const Request& r) {
        const std::string& c = r.command;
        const auto resume = [&](debug::Resume how) {
            respond(r, JsonObject().flag("allThreadsContinued", false));
            return std::optional<debug::Resume>(how);
        };
        if (c == "continue") return resume(debug::Resume::Continue);
        if (c == "next") return resume(debug::Resume::StepOver);
        if (c == "stepIn") return resume(debug::Resume::StepIn);
        if (c == "stepOut") return resume(debug::Resume::StepOut);
        if (c == "stackTrace") stackTrace(s, at, r);
        else if (c == "scopes") scopes(s, at, r);
        else if (c == "variables") variables(s, at, r);
        else if (c == "setVariable") setVariable(s, at, r);
        else if (c == "evaluate") evaluate(s, at, r);
        else if (c == "exceptionInfo") exceptionInfo(at, r);
        else if (c == "dataBreakpointInfo") dataBreakpointInfo(s, at, r);
        else if (c == "setDataBreakpoints") setDataBreakpoints(s, at, r);
        else refuse(r, "'" + c + "' is not supported");
        return std::nullopt;
    }

    void stackTrace(Stopped& s, debug::Paused& at, const Request& r) {
        const std::vector<debug::Frame>& frames = at.frames();
        const auto first = static_cast<size_t>(numberOf(r.argument("startFrame")));
        const auto levels = static_cast<size_t>(numberOf(r.argument("levels")));
        std::vector<std::string> list;
        for (size_t i = first; i < frames.size() && (levels == 0 || i < first + levels); ++i) {
            const debug::Frame& f = frames[i];
            JsonObject frame;
            frame.number("id", frameId(s, i));
            frame.text("name", (f.function.empty() ? "(top level)" : f.function) + (f.waiting ? " (waiting)" : ""));
            frame.number("line", toClient(f.location.line, lineBase_));
            frame.number("column", toClient(f.location.column, columnBase_));
            if (!f.location.file.empty()) frame.raw("source", source(f.location.file, f.script));
            list.push_back(frame.str());
        }
        respond(r, JsonObject().raw("stackFrames", jsonArray(list)).number("totalFrames", frames.size()));
    }

    void scopes(Stopped& s, debug::Paused& at, const Request& r) {
        const size_t frame = frameIndex(r);
        const std::vector<debug::Scope> all = at.scopes(frame);
        std::vector<std::string> list;
        for (size_t i = 0; i < all.size(); ++i) {
            if (all[i].names.empty() && i != 0) continue;
            const char* name = "Block";
            if (all[i].kind == DebugScope::Kind::Function) name = "Function";
            if (all[i].kind == DebugScope::Kind::Catch) name = "Catch";
            if (all[i].kind == DebugScope::Kind::Module) name = "Module";
            if (all[i].kind == DebugScope::Kind::With) name = "With";
            Handle h;
            h.frame = frame;
            h.scope = i;
            h.isScope = true;
            JsonObject scope;
            scope.text("name", name).number("variablesReference", addHandle(s, std::move(h))).flag("expensive", false);
            if (i == 0) scope.text("presentationHint", "locals");
            list.push_back(scope.str());
        }
        respond(r, JsonObject().raw("scopes", jsonArray(list)));
    }

    void variables(Stopped& s, debug::Paused& at, const Request& r) {
        const Handle* found = handleOf(s, numberOf(r.argument("variablesReference")));
        if (!found) return refuse(r, "no such variable any more");
        const Handle handle = *found;
        std::vector<std::string> list;
        if (handle.isScope && handle.scope == 0) {
            const embed::Value self = at.thisValue(handle.frame);
            if (!embed::isUndefined(self)) {
                JsonObject v;
                v.text("name", "this").text("evaluateName", "this");
                addValue(s, v, "value", self, handle.frame);
                list.push_back(v.str());
            }
        }
        const std::vector<debug::Variable> all =
            handle.isScope ? at.variables(handle.frame, handle.scope) : at.properties(handle.object.get());
        for (const debug::Variable& variable : all) {
            JsonObject v;
            v.text("name", variable.name);
            if (variable.uninitialized || variable.accessor) {
                v.text("value", variable.accessor ? "(accessor)" : "(not initialized yet)").number("variablesReference", 0);
            } else {
                if (handle.isScope) v.text("evaluateName", variable.name);
                addValue(s, v, "value", variable.value.get(), handle.frame);
            }
            if (!variable.enumerable) v.raw("presentationHint", JsonObject().text("visibility", "internal").str());
            list.push_back(v.str());
        }
        respond(r, JsonObject().raw("variables", jsonArray(list)));
    }

    void setVariable(Stopped& s, debug::Paused& at, const Request& r) {
        const Handle* found = handleOf(s, numberOf(r.argument("variablesReference")));
        if (!found) return refuse(r, "no such variable any more");
        const Handle handle = *found;
        const embed::CallResult value = at.evaluate(r.textOf("value"), handle.frame);
        if (value.thrown) return refuse(r, debug::describe(value.value));
        const std::string name = r.textOf("name");
        const embed::CallResult set = handle.isScope
                                          ? at.setVariable(handle.frame, handle.scope, name, value.value)
                                          : at.setProperty(handle.object.get(), name, value.value);
        if (set.thrown) return refuse(r, debug::describe(set.value));
        JsonObject body;
        addValue(s, body, "value", set.value, handle.frame);
        respond(r, body);
    }

    void evaluate(Stopped& s, debug::Paused& at, const Request& r) {
        const size_t frame = frameIndex(r);
        const embed::CallResult result = at.evaluate(r.textOf("expression"), frame);
        if (result.thrown) return refuse(r, debug::describe(result.value, 1000));
        JsonObject body;
        addValue(s, body, "result", result.value, frame);
        respond(r, body);
    }

    void exceptionInfo(debug::Paused& at, const Request& r) {
        const embed::Value value = at.value();
        JsonObject body;
        body.text("exceptionId", debug::describe(value)).text("breakMode", at.uncaught() ? "unhandled" : "always");
        body.raw("details", JsonObject().text("stackTrace", embed::uncaughtReport(value)).str());
        respond(r, body);
    }

    void dataBreakpointInfo(Stopped& s, debug::Paused& at, const Request& r) {
        const std::string name = r.textOf("name");
        const uint64_t reference = numberOf(r.argument("variablesReference"));
        const Handle* handle = handleOf(s, reference);
        JsonObject body;
        bool has = false;
        if (handle && !handle->isScope) {
            for (const debug::Variable& v : at.properties(handle->object.get())) has = has || (v.name == name && !v.accessor);
        }
        if (has) {
            const std::string id = std::to_string(s.thread) + ":" + std::to_string(++dataIds_) + ":" + name;
            s.watchable[id] = {static_cast<size_t>(reference % kHandlesPerThread) - 1, name};
            body.text("dataId", id).text("description", name).raw("accessTypes", jsonArray({jsonQuoted("write")}));
        } else {
            body.raw("dataId", "null").text("description", "only an object's own data property can be watched");
        }
        respond(r, body);
    }

    void setDataBreakpoints(Stopped& s, debug::Paused& at, const Request& r) {
        std::map<std::string, uint32_t> kept;
        std::vector<std::string> made;
        const json::Value* list = r.argument("breakpoints");
        if (list && list->kind == json::Value::Kind::Array) {
            for (const auto& b : list->elements) {
                const std::string id = jsonText(jsonMember(*b, "dataId"));
                uint32_t watch = 0;
                if (const auto it = watches_.find(id); it != watches_.end()) {
                    watch = it->second;
                } else if (const auto w = s.watchable.find(id); w != s.watchable.end()) {
                    const embed::Value object = s.handles[w->second.first].object.get();
                    watch = at.watchProperty(object, w->second.second);
                }
                if (watch != 0) kept[id] = watch;
                made.push_back(JsonObject().flag("verified", watch != 0).str());
            }
        }
        for (const auto& [id, watch] : watches_) {
            if (!kept.count(id)) at.unwatchProperty(watch);
        }
        watches_ = std::move(kept);
        respond(r, JsonObject().raw("breakpoints", jsonArray(made)));
    }

    DebugProgram program_;
    bool stopOnEntry_ = false;
    std::string uncaught_;
    int out_ = 1;
    std::mutex outMutex_;
    uint64_t seq_ = 0;
    uint32_t lineBase_ = 1;
    uint32_t columnBase_ = 1;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool launched_ = false;
    bool configured_ = false;
    std::map<uint64_t, Stopped*> stopped_;
    std::map<std::string, std::vector<uint32_t>> groups_;  // the reading thread's
    std::vector<std::thread> readers_;
    // The program's main thread's: watches are made and dropped there.
    std::map<std::string, uint32_t> watches_;
    uint64_t dataIds_ = 0;
};

}  // namespace

int runDebugAdapter(DebugProgram program) {
    // Never destroyed: the reading thread is in it until the process ends.
    auto* adapter = new Adapter(std::move(program));
    debug::attach(adapter);
    return adapter->run();
}

}  // namespace bronze::cli

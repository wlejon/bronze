#include "embed/embed_debug.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "embed/embed_debug_state.h"
#include "runtime/atomic_ref.h"
#include "runtime/source_map.h"
#include "runtime/stack_trace.h"

namespace bronze::embed::debug {

namespace {

struct Process {
    std::mutex mutex;
    std::atomic<Delegate*> delegate{nullptr};
    std::atomic<const SnippetCompiler*> compiler{nullptr};
    std::atomic<uint8_t*> flags{nullptr};
    std::atomic<ExceptionMode> exceptions{ExceptionMode::None};
    // By their first site, ascending.
    std::vector<std::unique_ptr<LoadedScript>> scripts;
    std::unordered_map<std::string, std::vector<LoadedScript*>> byFile;
    uint32_t nextSite = 1;
    std::map<uint32_t, std::shared_ptr<Breakpoint>> breakpoints;
    uint32_t nextBreakpoint = 1;
    std::vector<ThreadState*> threads;
};

// Never destroyed: threads that outlive main may still look.
Process& process() {
    static auto* p = new Process();
    return *p;
}

thread_local int t_undebugged = 0;

std::string plainPath(std::string path) {
    if (path.rfind("file:///", 0) == 0) path.erase(0, path.size() > 9 && path[9] == ':' ? 8 : 7);
    for (char& c : path) {
        if (c == '\\') c = '/';
#if defined(_WIN32)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
    }
    while (path.rfind("./", 0) == 0) path.erase(0, 2);
    return path;
}

bool endsWithPath(const std::string& path, const std::string& end) {
    return path.size() > end.size() && path.compare(path.size() - end.size(), end.size(), end) == 0 &&
           path[path.size() - end.size() - 1] == '/';
}

// A file as a person or a tool names it, against the name a script has.
bool samePath(const std::string& asked, const std::string& name) {
    const std::string a = plainPath(asked);
    const std::string b = plainPath(name);
    return !a.empty() && !b.empty() && (a == b || endsWithPath(b, a) || endsWithPath(a, b));
}

bool sameFunction(const std::string& asked, const std::string& name) {
    if (asked == name) return true;
    return name.size() > asked.size() && name.compare(name.size() - asked.size(), asked.size(), asked) == 0 &&
           name[name.size() - asked.size() - 1] == '.';
}

// Calls `use(site number, line, column)` for the sites of a file.
template <typename Use>
void eachPlace(LoadedScript& script, const std::string& file, Use use) {
    const auto count = static_cast<uint32_t>(script.data.sites.size());
    if (samePath(file, script.data.file)) {
        // The compiled text itself was asked for, unless its own map says a
        // source of the same name is another text.
        script.place();
        const bool mapped = std::any_of(script.files.begin(), script.files.end(), [&](const std::string& f) {
            return f != script.data.file && samePath(file, f);
        });
        if (!mapped) {
            for (uint32_t i = 0; i < count; ++i) {
                use(script.base + i, script.data.sites[i].line, script.data.sites[i].column);
            }
            return;
        }
    }
    script.place();
    std::vector<bool> wanted(script.files.size());
    for (size_t i = 0; i < wanted.size(); ++i) wanted[i] = samePath(file, script.files[i]);
    if (std::find(wanted.begin(), wanted.end(), true) == wanted.end()) return;
    for (uint32_t i = 0; i < count; ++i) {
        const LoadedScript::Place& p = script.places[i];
        if (wanted[p.file]) use(script.base + i, p.line, p.column);
    }
}

std::vector<uint32_t> sitesFor(const BreakpointSpec& spec, LoadedScript& script) {
    std::vector<uint32_t> out;
    if (!spec.function.empty()) {
        for (const DebugFunction& f : script.data.functions) {
            if (sameFunction(spec.function, f.name)) out.push_back(script.base + f.firstSite);
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    if (spec.file.empty() || spec.line == 0) return out;
    uint32_t best = 0;
    uint32_t bestLine = UINT32_MAX;
    uint32_t bestColumn = UINT32_MAX;
    eachPlace(script, spec.file, [&](uint32_t site, uint32_t line, uint32_t column) {
        if (line < spec.line || line > bestLine) return;
        const bool before = line == spec.line && spec.column != 0 && column < spec.column;
        // On the line asked for, a place before the column is only better
        // than another line.
        const uint32_t rank = before ? UINT32_MAX - 1 : column;
        if (line < bestLine || rank < bestColumn) {
            best = site;
            bestLine = line;
            bestColumn = rank;
        }
    });
    if (best != 0) out.push_back(best);
    return out;
}

void setFlag(uint32_t site, uint8_t flag, bool on) {
    uint8_t* flags = process().flags.load(std::memory_order_acquire);
    if (!flags || site == 0 || site >= kMaxSites) return;
    // Written under the process's mutex alone.
    const runtime::AtomicRef<uint8_t> state(flags[site]);
    const uint8_t now = state.load(std::memory_order_relaxed);
    state.store(static_cast<uint8_t>(on ? now | flag : now & ~flag), std::memory_order_relaxed);
}

LoadedScript* findScript(Process& p, uint32_t site) {
    if (site == 0) return nullptr;
    auto it = std::upper_bound(p.scripts.begin(), p.scripts.end(), site,
                               [](uint32_t s, const std::unique_ptr<LoadedScript>& x) { return s < x->base; });
    if (it == p.scripts.begin()) return nullptr;
    LoadedScript* script = std::prev(it)->get();
    return site - script->base < script->data.sites.size() ? script : nullptr;
}

BreakpointStatus statusOf(Process& p, const Breakpoint& b) {
    BreakpointStatus s;
    s.hits = b.hits.load(std::memory_order_relaxed);
    if (b.sites.empty()) return s;
    if (LoadedScript* script = findScript(p, b.sites.front())) {
        s.verified = true;
        s.location = script->written(b.sites.front());
        // Asked for in the compiled text, answered there.
        if (!b.spec.file.empty() && !samePath(b.spec.file, s.location.file)) {
            s.location = script->compiled(b.sites.front());
        }
    }
    return s;
}

ScriptInfo infoOf(LoadedScript& script) {
    script.place();
    ScriptInfo info;
    info.id = script.base;
    info.file = script.data.file;
    for (const std::string& f : script.files) {
        if (f != script.data.file) info.sources.push_back(f);
    }
    return info;
}

// The sink every debugged compile hands its files to. A file compiled again
// as it was keeps its numbers, so what is shared between threads stops for
// each, and a page reloaded finds its breakpoints.
uint32_t addScript(DebugScript&& data) {
    Process& p = process();
    LoadedScript* script = nullptr;
    std::vector<std::pair<uint32_t, BreakpointStatus>> resolved;
    {
        std::lock_guard<std::mutex> lock(p.mutex);
        for (LoadedScript* s : p.byFile[data.file]) {
            if (s->data.text == data.text && s->data.sites.size() == data.sites.size()) script = s;
        }
        if (!script) {
            const auto count = static_cast<uint32_t>(data.sites.size());
            if (count == 0 || count > kMaxSites - p.nextSite) return 0;
            auto made = std::make_unique<LoadedScript>();
            made->base = p.nextSite;
            made->data = std::move(data);
            p.nextSite += count;
            script = made.get();
            p.byFile[script->data.file].push_back(script);
            p.scripts.push_back(std::move(made));
            for (uint32_t i = 0; i < count; ++i) {
                if (script->data.sites[i].kind == DebugSiteKind::Debugger) setFlag(script->base + i, kDebuggerFlag, true);
            }
            for (auto& [id, b] : p.breakpoints) {
                const std::vector<uint32_t> sites = sitesFor(b->spec, *script);
                if (sites.empty()) continue;
                const bool first = b->sites.empty();
                b->sites.insert(b->sites.end(), sites.begin(), sites.end());
                for (uint32_t site : sites) setFlag(site, kBreakpointFlag, true);
                if (first) resolved.emplace_back(id, statusOf(p, *b));
            }
        }
    }
    if (Delegate* d = currentDelegate()) {
        d->scriptLoaded(infoOf(*script));
        for (const auto& [id, status] : resolved) d->breakpointResolved(id, status);
    }
    return script->base;
}

size_t textWidth(const std::string& s) {
    return static_cast<size_t>(
        std::count_if(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

}  // namespace

// ---- scripts ---------------------------------------------------------------

void LoadedScript::place() {
    std::call_once(placed, [this] {
        std::unordered_map<std::string, uint32_t> known;
        places.reserve(data.sites.size());
        for (const DebugSite& s : data.sites) {
            std::string file = data.file;
            uint32_t line = s.line;
            uint32_t column = s.column;
            runtime::toSourceSpan(file, line, column);
            runtime::toOriginalPosition(file, line, column);
            const auto [it, added] = known.emplace(file, static_cast<uint32_t>(files.size()));
            if (added) files.push_back(file);
            places.push_back({it->second, line, column});
        }
    });
}

Location LoadedScript::compiled(uint32_t number) const {
    const DebugSite& s = site(number);
    return {data.file, s.line, s.column};
}

Location LoadedScript::written(uint32_t number) {
    place();
    const Place& p = places[number - base];
    return {files[p.file], p.line, p.column};
}

LoadedScript* scriptOf(uint32_t site) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    return findScript(p, site);
}

std::vector<ScriptInfo> scripts() {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    std::vector<ScriptInfo> out;
    for (const auto& s : p.scripts) out.push_back(infoOf(*s));
    return out;
}

std::string scriptText(uint32_t id) {
    LoadedScript* s = scriptOf(id);
    return s && s->base == id ? s->data.text : std::string();
}

std::vector<Location> breakpointLocations(const std::string& file, uint32_t from, uint32_t to) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    std::vector<std::pair<uint32_t, uint32_t>> found;
    for (const auto& s : p.scripts) {
        eachPlace(*s, file, [&](uint32_t, uint32_t line, uint32_t column) {
            if (line >= from && line <= to) found.emplace_back(line, column);
        });
    }
    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    std::vector<Location> out;
    for (const auto& [line, column] : found) out.push_back({file, line, column});
    return out;
}

// ---- attaching -------------------------------------------------------------

Delegate* currentDelegate() { return process().delegate.load(std::memory_order_acquire); }
uint8_t* siteFlags() { return process().flags.load(std::memory_order_acquire); }
void flagSite(uint32_t site, uint8_t flag, bool on) {
    std::lock_guard<std::mutex> lock(process().mutex);
    setFlag(site, flag, on);
}
ExceptionMode exceptionMode() { return process().exceptions.load(std::memory_order_acquire); }
const SnippetCompiler* snippetCompiler() { return process().compiler.load(std::memory_order_acquire); }
void setSnippetCompiler(const SnippetCompiler* compiler) {
    process().compiler.store(compiler, std::memory_order_release);
}

bool attach(Delegate* delegate) {
    if (!delegate) return false;
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    if (p.delegate.load()) return false;
    if (!p.flags.load()) {
        auto* flags = static_cast<uint8_t*>(std::calloc(kMaxSites, 1));
        if (!flags) return false;
        p.flags.store(flags, std::memory_order_release);
    }
    p.delegate.store(delegate, std::memory_order_release);
    return true;
}

void detach() {
    setExceptionMode(ExceptionMode::None);
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    p.delegate.store(nullptr, std::memory_order_release);
    for (const auto& [id, b] : p.breakpoints) {
        for (uint32_t site : b->sites) setFlag(site, kBreakpointFlag, false);
    }
    p.breakpoints.clear();
}

bool attached() { return currentDelegate() != nullptr; }

DebugScriptSink scriptSink() {
    if (t_undebugged != 0 || !attached()) return {};
    return &addScript;
}

Undebugged::Undebugged() { ++t_undebugged; }
Undebugged::~Undebugged() { --t_undebugged; }

// ---- breakpoints -----------------------------------------------------------

uint32_t setBreakpoint(BreakpointSpec spec) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    auto b = std::make_shared<Breakpoint>();
    b->id = p.nextBreakpoint++;
    b->spec = std::move(spec);
    b->table.breakpoint = b->id;
    for (const auto& s : p.scripts) {
        const std::vector<uint32_t> sites = sitesFor(b->spec, *s);
        b->sites.insert(b->sites.end(), sites.begin(), sites.end());
    }
    for (uint32_t site : b->sites) setFlag(site, kBreakpointFlag, true);
    p.breakpoints.emplace(b->id, b);
    return b->id;
}

bool removeBreakpoint(uint32_t id) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    const auto it = p.breakpoints.find(id);
    if (it == p.breakpoints.end()) return false;
    const std::shared_ptr<Breakpoint> gone = it->second;
    p.breakpoints.erase(it);
    for (uint32_t site : gone->sites) {
        const bool other = std::any_of(p.breakpoints.begin(), p.breakpoints.end(), [&](const auto& e) {
            return std::binary_search(e.second->sites.begin(), e.second->sites.end(), site);
        });
        if (!other) setFlag(site, kBreakpointFlag, false);
    }
    return true;
}

BreakpointStatus breakpointStatus(uint32_t id) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    const auto it = p.breakpoints.find(id);
    return it == p.breakpoints.end() ? BreakpointStatus{} : statusOf(p, *it->second);
}

std::vector<std::shared_ptr<Breakpoint>> breakpointsAt(uint32_t site) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    std::vector<std::shared_ptr<Breakpoint>> out;
    for (const auto& [id, b] : p.breakpoints) {
        if (std::binary_search(b->sites.begin(), b->sites.end(), site)) out.push_back(b);
    }
    return out;
}

std::optional<RecordTable> recordTable(uint32_t breakpoint) {
    std::shared_ptr<Breakpoint> b;
    BreakpointStatus status;
    {
        Process& p = process();
        std::lock_guard<std::mutex> lock(p.mutex);
        const auto it = p.breakpoints.find(breakpoint);
        if (it == p.breakpoints.end() || !it->second->spec.record) return std::nullopt;
        b = it->second;
        status = statusOf(p, *b);
    }
    std::lock_guard<std::mutex> lock(b->tableMutex);
    RecordTable table = b->table;
    table.location = status.location;
    return table;
}

std::string formatTable(const RecordTable& table) {
    const std::string number = "#";
    std::vector<size_t> widths{std::max(number.size(), std::to_string(table.rows.size()).size())};
    for (size_t c = 0; c < table.columns.size(); ++c) {
        size_t width = textWidth(table.columns[c]);
        for (const auto& row : table.rows) {
            if (c < row.size()) width = std::max(width, textWidth(row[c]));
        }
        widths.push_back(width);
    }
    std::string out;
    const auto line = [&](const std::string& first, const std::vector<std::string>& cells) {
        std::string text = first + std::string(widths[0] - textWidth(first), ' ');
        for (size_t c = 0; c < table.columns.size(); ++c) {
            const std::string cell = c < cells.size() ? cells[c] : std::string();
            text += "  " + cell + std::string(widths[c + 1] - textWidth(cell), ' ');
        }
        text.erase(text.find_last_not_of(' ') + 1);
        out += text + "\n";
    };
    line(number, table.columns);
    for (size_t r = 0; r < table.rows.size(); ++r) line(std::to_string(r + 1), table.rows[r]);
    if (table.dropped != 0) out += "(" + std::to_string(table.dropped) + " more rows not kept)\n";
    return out;
}

// ---- threads ---------------------------------------------------------------

void addThread(ThreadState* t) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    static uint64_t next = 1;
    t->id = next++;
    if (t->name.empty()) t->name = t->id == 1 ? "main" : "thread " + std::to_string(t->id);
    p.threads.push_back(t);
}

void removeThread(ThreadState* t) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    std::erase(p.threads, t);
}

std::vector<ThreadInfo> threads() {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    std::vector<ThreadInfo> out;
    for (const ThreadState* t : p.threads) out.push_back({t->id, t->name, t->paused.load()});
    return out;
}

void nameThread(std::string name) {
    ThreadState* t = threadState();
    if (!t) return;
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    t->name = std::move(name);
}

void requestPause(uint64_t thread) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    for (ThreadState* t : p.threads) {
        if (thread != 0 && t->id != thread) continue;
        t->pauseRequested.store(true);
        runtime::AtomicRef<uint8_t>(t->control[0]).store(1);
    }
}

void setExceptionMode(ExceptionMode mode) {
    Process& p = process();
    std::lock_guard<std::mutex> lock(p.mutex);
    p.exceptions.store(mode, std::memory_order_release);
    for (ThreadState* t : p.threads) {
        runtime::AtomicRef<uint8_t>(t->control[1]).store(static_cast<uint8_t>(mode));
    }
}

const char* pauseReasonName(PauseReason reason) {
    switch (reason) {
        case PauseReason::Step: return "step";
        case PauseReason::Breakpoint: return "breakpoint";
        case PauseReason::DebuggerStatement: return "debugger statement";
        case PauseReason::Exception: return "exception";
        case PauseReason::Requested: return "pause";
        case PauseReason::PropertyWrite: return "property write";
    }
    return "";
}

Delegate::~Delegate() = default;
void Delegate::scriptLoaded(const ScriptInfo&) {}
void Delegate::logged(uint32_t, const Location&, const std::string&) {}
void Delegate::breakpointResolved(uint32_t, const BreakpointStatus&) {}

}  // namespace bronze::embed::debug

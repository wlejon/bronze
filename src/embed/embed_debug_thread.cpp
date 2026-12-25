// What a thread does when its code calls the debugger: decide whether to stop,
// and how a step goes on (embed_debug_state.h).

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <span>
#include <utility>

#include "embed/embed_debug_state.h"
#include "embed/embed_typed_array.h"
#include "runtime/atomic_ref.h"

namespace bronze::embed::debug {

namespace {

constexpr size_t kCellLimit = 60;

bool sameValue(Value a, Value b) { return a.rawBits() == b.rawBits(); }

uint32_t toSite(Value v) { return v.isNumber() ? static_cast<uint32_t>(v.asNumber()) : 0; }

// The columns of a breakpoint's table at the site that adds to it first: those
// asked for, or what the statement reads and then writes.
void nameColumns(Breakpoint& b, const DebugSite& site) {
    if (!b.table.columns.empty()) return;
    if (!b.spec.expressions.empty()) {
        b.table.columns = b.spec.expressions;
        return;
    }
    b.table.columns = site.reads;
    for (const std::string& w : site.writes) b.table.columns.push_back(w + " after");
}

std::string cell(const CallResult& r) {
    const std::string text = describe(r.value, kCellLimit);
    return r.thrown ? "(" + text + ")" : text;
}

void addRow(ThreadState& t, const std::shared_ptr<RealmHelper>& helper, const std::shared_ptr<Breakpoint>& b,
            Value frame, uint32_t site, Value scope) {
    const LoadedScript* script = scriptOf(site);
    if (!script) return;
    const DebugSite& at = script->site(site);
    const bool own = b->spec.expressions.empty();
    std::vector<std::string> row;
    {
        std::lock_guard<std::mutex> lock(b->tableMutex);
        nameColumns(*b, at);
        if (b->table.rows.size() >= b->spec.maxRows) {
            ++b->table.dropped;
            return;
        }
    }
    const std::vector<std::string>& values = own ? at.reads : b->spec.expressions;
    row.reserve(values.size() + at.writes.size());
    for (const std::string& text : values) row.push_back(cell(evaluateAt(*helper, site, scope, text)));
    std::lock_guard<std::mutex> lock(b->tableMutex);
    b->table.rows.push_back(std::move(row));
    if (own && !at.writes.empty()) {
        PendingRow p;
        p.breakpoint = b;
        p.row = b->table.rows.size() - 1;
        p.site = site;
        p.frame.set(frame);
        p.scope.set(scope);
        t.pending.push_back(std::move(p));
    }
}

// The rows whose statement has run: `frame` is at its next one, or left.
void finishRows(ThreadState& t, const std::shared_ptr<RealmHelper>& helper, Value frame) {
    for (size_t i = 0; i < t.pending.size();) {
        if (!sameValue(t.pending[i].frame.get(), frame)) {
            ++i;
            continue;
        }
        const PendingRow p = t.pending[i];
        t.pending.erase(t.pending.begin() + static_cast<std::ptrdiff_t>(i));
        const LoadedScript* script = scriptOf(p.site);
        if (!script) continue;
        std::vector<std::string> cells;
        for (const std::string& text : script->site(p.site).writes) {
            cells.push_back(cell(evaluateAt(*helper, p.site, p.scope.get(), text)));
        }
        std::lock_guard<std::mutex> lock(p.breakpoint->tableMutex);
        if (p.row >= p.breakpoint->table.rows.size()) continue;
        auto& row = p.breakpoint->table.rows[p.row];
        row.insert(row.end(), cells.begin(), cells.end());
    }
}

// `text` with each `{expression}` replaced by its value; `\{` is a brace.
std::string logText(RealmHelper& helper, uint32_t site, Value scope, const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && (text[i + 1] == '{' || text[i + 1] == '}')) {
            out += text[++i];
            continue;
        }
        if (text[i] != '{') {
            out += text[i];
            continue;
        }
        size_t depth = 1;
        size_t end = i + 1;
        for (; end < text.size(); ++end) {
            if (text[end] == '{') ++depth;
            if (text[end] == '}' && --depth == 0) break;
        }
        if (end >= text.size()) {
            out += text.substr(i);
            break;
        }
        const CallResult r = evaluateAt(helper, site, scope, text.substr(i + 1, end - i - 1));
        out += !r.thrown && r.value.isString() ? toUtf8(r.value) : describe(r.value);
        i = end;
    }
    return out;
}

// A breakpoint's site was reached. True when the program is to stop there.
bool reached(ThreadState& t, const std::shared_ptr<RealmHelper>& helper, const std::shared_ptr<Breakpoint>& b,
             Value frame, uint32_t site) {
    const BreakpointSpec& spec = b->spec;
    const Value scope = getProperty(frame, "scope");
    const auto say = [&](const std::string& text) {
        Delegate* d = currentDelegate();
        LoadedScript* script = scriptOf(site);
        if (d && script) d->logged(b->id, script->written(site), text);
    };
    if (!spec.condition.empty()) {
        const CallResult r = evaluateAt(*helper, site, scope, spec.condition);
        if (r.thrown) {
            if (!b->complained.exchange(true)) {
                say("condition '" + spec.condition + "' could not be evaluated: " + describe(r.value));
            }
            return false;
        }
        if (!toBool(r.value)) return false;
    }
    if (b->reached.fetch_add(1) < spec.ignore) return false;
    b->hits.fetch_add(1);
    if (!spec.logMessage.empty()) say(logText(*helper, site, scope, spec.logMessage));
    if (spec.record) addRow(t, helper, b, frame, site, scope);
    return spec.logMessage.empty() && !spec.record;
}

void stop(PausedImpl& at) {
    ThreadState& t = at.thread;
    Delegate* d = currentDelegate();
    if (!d) return;
    t.step = StepMode::None;
    t.pauseRequested.store(false);
    t.paused.store(true);
    Paused paused(at);
    const Resume how = d->paused(paused);
    t.paused.store(false);
    if (how == Resume::Continue || at.entries.empty() || !attached()) return;
    t.stepFrame.set(at.entries.front().frame.get());
    switch (how) {
        case Resume::StepIn: t.step = StepMode::In; break;
        case Resume::StepOver: t.step = StepMode::Over; break;
        case Resume::StepOut: t.step = StepMode::Out; break;
        case Resume::Continue: break;
    }
}

void hit(ThreadState& t, const std::shared_ptr<RealmHelper>& helper, Value frame, uint32_t site) {
    finishRows(t, helper, frame);
    if (site == 0) return;
    const uint8_t* flags = siteFlags();
    const uint8_t wanted = flags && site < kMaxSites ? flags[site] : 0;
    if (wanted & kCoverageFlag) flagSite(site, kCoverageFlag, false);
    std::vector<uint32_t> stopping;
    if (wanted & kBreakpointFlag) {
        for (const auto& b : breakpointsAt(site)) {
            if (reached(t, helper, b, frame, site)) stopping.push_back(b->id);
        }
    }
    PauseReason reason = PauseReason::Step;
    if (!stopping.empty()) {
        reason = PauseReason::Breakpoint;
    } else if (wanted & kDebuggerFlag) {
        reason = PauseReason::DebuggerStatement;
    } else if (t.pauseRequested.load()) {
        reason = PauseReason::Requested;
    } else if (t.step != StepMode::In &&
               !(t.step == StepMode::Over && sameValue(t.stepFrame.get(), frame))) {
        return;
    }
    PausedImpl at(t, helper);
    at.reason = reason;
    at.breakpoints = std::move(stopping);
    stop(at);
}

// True when it stopped, which is once for each thing thrown.
bool thrown(ThreadState& t, const std::shared_ptr<RealmHelper>& helper, Value value, bool escaped) {
    const ExceptionMode mode = exceptionMode();
    if (mode == ExceptionMode::None) return false;
    PausedImpl at(t, helper);
    at.uncaught = !at.willBeCaught(escaped);
    if (mode == ExceptionMode::Uncaught && !at.uncaught) return false;
    at.reason = PauseReason::Exception;
    at.value.set(value);
    stop(at);
    return true;
}

void left(ThreadState& t, const std::shared_ptr<RealmHelper>& helper, Value frame) {
    finishRows(t, helper, frame);
    if ((t.step != StepMode::Over && t.step != StepMode::Out) || !sameValue(t.stepFrame.get(), frame)) return;
    const Value next = helper->invoke("after", {frame});
    if (next.isObject()) {
        t.stepFrame.set(next);
        t.step = StepMode::Over;
    } else {
        // Out of the last frame: whatever the host calls next is the next
        // statement.
        t.stepFrame.set(undefined());
        t.step = StepMode::None;
    }
}

void wrote(ThreadState& t, const std::shared_ptr<RealmHelper>& helper, Value value, Value old, uint32_t watch) {
    const auto it = std::find_if(t.watches.begin(), t.watches.end(), [&](const Watch& w) { return w.id == watch; });
    if (it == t.watches.end()) return;
    PausedImpl at(t, helper);
    at.reason = PauseReason::PropertyWrite;
    at.value.set(value);
    at.write = it->name + ": " + describe(old, kCellLimit) + " -> " + describe(value, kCellLimit);
    stop(at);
}

Value onEvent(const std::shared_ptr<RealmHelper>& helper, std::span<const Value> args) {
    ThreadState* t = threadState();
    if (!t || !helper->alive || t->busy != 0 || !attached() || args.size() < 3) {
        if (t && !attached()) {
            t->step = StepMode::None;
            t->pauseRequested.store(false);
            t->pending.clear();
            t->updateAttention();
        }
        return fromBool(false);
    }
    const auto arg = [&](size_t i) { return i < args.size() ? args[i] : undefined(); };
    const Value frame = arg(1);
    const Value value = arg(3);
    const Value old = arg(4);
    const uint32_t watch = toSite(arg(5));
    const uint32_t site = toSite(arg(2));
    bool stopped = false;
    {
        Busy busy(*t);
        switch (static_cast<int>(toSite(arg(0)))) {
            case kHitEvent: hit(*t, helper, frame, site); break;
            case kThrewEvent: stopped = thrown(*t, helper, value, true); break;
            case kCaughtEvent: stopped = thrown(*t, helper, value, false); break;
            case kLeftEvent: left(*t, helper, frame); break;
            case kWroteEvent: wrote(*t, helper, value, old, watch); break;
            default: break;
        }
    }
    t->updateAttention();
    return fromBool(stopped);
}

void letGo(ThreadState& t, RealmHelper& helper) {
    helper.alive = false;
    helper.snippets.clear();
    helper.object.set(undefined());
    t.step = StepMode::None;
    t.stepFrame.set(undefined());
    t.pending.clear();
    std::erase_if(t.watches, [&](const Watch& w) { return w.helper.get() == &helper; });
}

void onRealmDestroyed(Realm* realm) {
    ThreadState* t = threadState();
    if (!t) return;
    const auto it = t->helpers.find(realm);
    if (it == t->helpers.end()) return;
    letGo(*t, *it->second);
    t->helpers.erase(it);
}

struct ThreadHolder {
    ThreadState* state = nullptr;
    ~ThreadHolder() {
        if (!state) return;
        removeThread(state);
        for (auto& [realm, helper] : state->helpers) letGo(*state, *helper);
        delete state;
        state = nullptr;
    }
};

// Plain storage, still readable while the holder is being destroyed.
thread_local bool t_ended = false;

Value uint8View(uint8_t* bytes, uint32_t length) {
    const Value buffer = createExternalArrayBuffer(bytes, length, [](void*, uint8_t*) {}, nullptr);
    return createTypedArrayView(elements::Uint8, buffer, 0, length);
}

std::shared_ptr<RealmHelper> makeHelper(ThreadState& t, Realm* realm) {
    const SnippetCompiler* compiler = snippetCompiler();
    uint8_t* flags = siteFlags();
    if (!compiler || !flags) return nullptr;
    addRealmDestroyHook(&onRealmDestroyed);
    auto helper = std::make_shared<RealmHelper>();
    helper->thread = &t;
    helper->realm = realm;
    Busy busy(t);
    CallResult made;
    {
        Undebugged plain;
        made = compiler->run(kHelperSource, "<debugger>");
    }
    if (made.thrown || !isFunction(made.value)) return nullptr;
    const Value native = makeFunction(
        NativeFn([helper](Value, std::span<const Value> args) { return onEvent(helper, args); }), 6, "debugger");
    const Value args[] = {uint8View(flags, kMaxSites), uint8View(t.control, 2), native};
    const CallResult object = call(made.value, undefined(), args);
    if (object.thrown || !object.value.isObject()) return nullptr;
    helper->object.set(object.value);
    helper->alive = true;
    registerGlobal(kDebuggerGlobal, object.value);
    t.helpers[realm] = helper;
    return helper;
}

}  // namespace

ThreadState* threadState() {
    if (t_ended) return nullptr;
    struct Guard {
        ThreadHolder holder;
        ~Guard() { t_ended = true; }
    };
    static thread_local Guard guard;
    if (!guard.holder.state) {
        auto* t = new ThreadState();
        t->control = static_cast<uint8_t*>(std::calloc(8, 1));
        if (!t->control) {
            delete t;
            return nullptr;
        }
        addThread(t);
        t->control[1] = static_cast<uint8_t>(exceptionMode());
        guard.holder.state = t;
    }
    return guard.holder.state;
}

std::shared_ptr<RealmHelper> realmHelper() {
    ThreadState* t = threadState();
    if (!t) return nullptr;
    Realm* realm = currentRealm();
    const auto it = t->helpers.find(realm);
    return it != t->helpers.end() ? it->second : makeHelper(*t, realm);
}

Value RealmHelper::invoke(const char* method, std::initializer_list<Value> args) {
    if (!alive) return undefined();
    const Value fn = getProperty(object.get(), method);
    if (!isFunction(fn)) return undefined();
    const CallResult r = call(fn, object.get(), std::span<const Value>(args.begin(), args.size()));
    return r.thrown ? undefined() : r.value;
}

void ThreadState::updateAttention() {
    const runtime::AtomicRef<uint8_t> all(control[0]);
    const bool wanted = step != StepMode::None || !pending.empty() || pauseRequested.load();
    all.store(static_cast<uint8_t>(wanted ? 1 : 0));
    // One asked for in between set the byte before it was overwritten.
    if (pauseRequested.load()) all.store(1);
}

void pauseAtNextStatement() {
    if (ThreadState* t = threadState()) {
        t->pauseRequested.store(true);
        t->updateAttention();
    }
}

// ---- running a program -----------------------------------------------------

ProgramRun::ProgramRun() {
    // Code compiled under a debugger since gone still calls the helper.
    if (!siteFlags()) return;
    const std::shared_ptr<RealmHelper> helper = realmHelper();
    if (!helper) return;
    active_ = true;
    top_.set(helper->invoke("top", {}));
}

ProgramRun::~ProgramRun() {
    if (!active_ || std::uncaught_exceptions() != 0) return;
    if (const std::shared_ptr<RealmHelper> helper = realmHelper()) helper->invoke("setTop", {top_.get()});
}

void ProgramRun::threw(Value value) {
    if (!active_ || exceptionMode() == ExceptionMode::None) return;
    const std::shared_ptr<RealmHelper> helper = realmHelper();
    if (!helper) return;
    const Value top = helper->invoke("top", {});
    if (top.isObject() && !sameValue(top, top_.get())) helper->invoke("threw", {top, value});
}

}  // namespace bronze::embed::debug

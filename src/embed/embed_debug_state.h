#pragma once

// Inside of the debugger (embed_debug.h): what the process knows, what each
// thread does, and how the two meet the helper instrumented code calls.

#include <atomic>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "embed/embed_debug.h"

namespace bronze::embed::debug {

// ---- the helper (embed_debug_prelude.cpp) ----------------------------------

extern const char* const kHelperSource;

// The first argument of the helper's `native`.
enum HelperEvent : int {
    kHitEvent = 0,     // frame, site
    kThrewEvent = 1,   // frame, site, value: leaving the function
    kCaughtEvent = 2,  // frame, site, value: into a `catch` of the function
    kLeftEvent = 3,    // frame, site
    kWroteEvent = 4,   // frame, site, new value, old value, watch
};

// ---- the process (embed_debug.cpp) -----------------------------------------

// A byte each in the flags all threads' code reads, 0 being the site of code
// there was no room for.
inline constexpr uint32_t kMaxSites = 1u << 21;
inline constexpr uint8_t kBreakpointFlag = 1;
inline constexpr uint8_t kDebuggerFlag = 2;
// On a site that is counted and has not run yet (embed_coverage.cpp).
inline constexpr uint8_t kCoverageFlag = 4;

struct LoadedScript {
    uint32_t base = 0;  // the number of its first site, and its id
    DebugScript data;

    // Where each site was written, worked out when first asked for.
    struct Place {
        uint32_t file = 0;
        uint32_t line = 0;
        uint32_t column = 0;
    };
    std::once_flag placed;
    std::vector<std::string> files;
    std::vector<Place> places;
    void place();

    const DebugSite& site(uint32_t number) const { return data.sites[number - base]; }
    Location compiled(uint32_t number) const;
    Location written(uint32_t number);
};

struct Breakpoint {
    uint32_t id = 0;
    BreakpointSpec spec;
    std::vector<uint32_t> sites;  // ascending; under the process's mutex
    std::atomic<uint32_t> reached{0};
    std::atomic<uint32_t> hits{0};
    std::atomic<bool> complained{false};
    std::mutex tableMutex;
    RecordTable table;
};

Delegate* currentDelegate();
uint8_t* siteFlags();  // null until a debugger was first attached
// Sets or clears one flag of a site.
void flagSite(uint32_t site, uint8_t flag, bool on);
ExceptionMode exceptionMode();
const SnippetCompiler* snippetCompiler();
// Null for site 0 and for what no script has. Scripts are never let go of.
LoadedScript* scriptOf(uint32_t site);
std::vector<std::shared_ptr<Breakpoint>> breakpointsAt(uint32_t site);

// Compiles made while one of these is alive on the thread are not debugged.
class Undebugged {
public:
    Undebugged();
    ~Undebugged();
    Undebugged(const Undebugged&) = delete;
    Undebugged& operator=(const Undebugged&) = delete;
};

// ---- threads (embed_debug_thread.cpp) --------------------------------------

struct Binding {
    std::string name;
    uint32_t depth = 0;
    uint32_t index = 0;
    bool constant = false;
};

struct CompiledSnippet {
    Persistent function;
    Persistent bindings;  // the array the helper's `scope` takes
    bool awaits = false;  // the function takes `settled` too
    Persistent settled;
    std::string error;    // why there is no function
};

struct ThreadState;

// The helper of one realm.
struct RealmHelper {
    ThreadState* thread = nullptr;
    Realm* realm = nullptr;
    bool alive = false;
    Persistent object;
    // By the scope the text stands in and the text.
    std::unordered_map<std::string, std::unique_ptr<CompiledSnippet>> snippets;

    // Undefined when the helper throws, which it does only for what it was
    // handed.
    Value invoke(const char* method, std::initializer_list<Value> args);
};

struct PendingRow {
    std::shared_ptr<Breakpoint> breakpoint;
    size_t row = 0;
    uint32_t site = 0;
    Persistent frame;
    Persistent scope;
};

struct Watch {
    uint32_t id = 0;
    std::string name;
    std::shared_ptr<RealmHelper> helper;
    Persistent restore;
};

enum class StepMode : uint8_t { None, In, Over, Out };

struct ThreadState {
    uint64_t id = 0;
    std::string name;        // under the process's mutex
    uint8_t* control = nullptr;  // two bytes the helper reads; never freed
    std::atomic<bool> pauseRequested{false};
    std::atomic<bool> paused{false};
    int busy = 0;  // stopped, or running code of the debugger's
    StepMode step = StepMode::None;
    Persistent stepFrame;
    std::vector<PendingRow> pending;
    std::vector<Watch> watches;
    std::map<Realm*, std::shared_ptr<RealmHelper>> helpers;

    // Sets the byte that has every statement of the thread call in, or not.
    void updateAttention();
};

// The calling thread's, made on first use; null once the thread is ending.
ThreadState* threadState();
// The process's list of them, which `embed_debug.cpp` keeps.
void addThread(ThreadState* t);
void removeThread(ThreadState* t);

// The current realm's, made on first use; null without a snippet compiler.
std::shared_ptr<RealmHelper> realmHelper();

class Busy {
public:
    explicit Busy(ThreadState& t) : t_(t) { ++t_.busy; }
    ~Busy() { --t_.busy; }
    Busy(const Busy&) = delete;
    Busy& operator=(const Busy&) = delete;

private:
    ThreadState& t_;
};

// ---- looking at frames (embed_debug_paused.cpp) ----------------------------

// Evaluates `text` where `site` stands, over the scope closure the frame gave
// there (undefined: none).
CallResult evaluateAt(RealmHelper& helper, uint32_t site, Value scope, const std::string& text);

class PausedImpl {
public:
    struct Entry {
        Persistent frame;
        uint32_t site = 0;
    };

    PausedImpl(ThreadState& thread, std::shared_ptr<RealmHelper> helper);

    ThreadState& thread;
    std::shared_ptr<RealmHelper> helper;
    PauseReason reason = PauseReason::Step;
    std::vector<uint32_t> breakpoints;
    Persistent value;
    bool uncaught = false;
    std::string write;

    std::vector<Entry> entries;
    std::vector<Frame> frames;

    // Whether something on the stack will catch what left (`escaped`) or was
    // thrown in the innermost frame.
    bool willBeCaught(bool escaped) const;
    Value scopeOf(size_t frame) const;
    const DebugScript* dataOf(size_t frame, uint32_t& scopeIndex) const;
};

}  // namespace bronze::embed::debug

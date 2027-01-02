#include "runtime/stack_trace.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <brass/gc/native_unwind.hpp>
#include <dlfcn.h>
#include <pthread.h>
#include <unwind.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <sys/resource.h>
#endif
#endif

#include <brass/runtime/coroutine.hpp>
#include <brass/gc/fiber.hpp>
#include <brass/gc/native_frames.hpp>

#include "abi/bronze_abi.h"
#include "runtime/code_stack_maps.h"
#include "runtime/exception.h"
#include "runtime/pc_table.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/interpreted_frames.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_replaceable_builtins.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/source_map.h"
#include "runtime/stack_call_sites.h"
#include "runtime/string.h"
#include "runtime/tls_block.h"
#include "support/deflate.h"

namespace bronze::runtime {

namespace {

struct CodeRangeRegistry {
    std::mutex mu;
    std::atomic<size_t> entry_count{0};
    std::atomic<uintptr_t> min_addr{UINTPTR_MAX};
    std::atomic<uintptr_t> max_addr{0};
    struct RangeEntry {
        uintptr_t start;
        uintptr_t end;
        const bronze_code_range* range;
    };
    std::vector<RangeEntry> entries;
    std::unordered_set<const void*> registered_ptrs;

    void registerRanges(const bronze_code_range* ranges, uint32_t count) {
        if (!ranges || count == 0) return;
        std::lock_guard<std::mutex> lock(mu);
        if (registered_ptrs.count(ranges)) return;
        registered_ptrs.insert(ranges);
        uintptr_t mn = min_addr.load(std::memory_order_relaxed);
        uintptr_t mx = max_addr.load(std::memory_order_relaxed);
        // The new entries sorted by themselves and merged in. The tiered
        // engine registers its code a function at a time, as it installs it,
        // so a whole-table sort per call would make n installs cost
        // n^2 log n; a built program and the self-hosted library register
        // thousands at once, so an insertion each would move the table
        // thousands of times.
        const auto held = static_cast<std::ptrdiff_t>(entries.size());
        const auto byStart = [](const RangeEntry& a, const RangeEntry& b) { return a.start < b.start; };
        for (uint32_t i = 0; i < count; ++i) {
            if (!ranges[i].code_start || ranges[i].code_size == 0) continue;
            uintptr_t s = reinterpret_cast<uintptr_t>(ranges[i].code_start);
            uintptr_t e = s + ranges[i].code_size;
            if (s < mn) mn = s;
            if (e > mx) mx = e;
            entries.push_back({s, e, &ranges[i]});
        }
        const auto added = entries.begin() + held;
        std::stable_sort(added, entries.end(), byStart);
        // Only what stands above the lowest new one moves.
        if (added != entries.end()) {
            const auto from = std::upper_bound(entries.begin(), added, *added, byStart);
            if (entries.end() - added == 1) std::rotate(from, added, entries.end());
            else std::inplace_merge(from, added, entries.end(), byStart);
        }
        min_addr.store(mn, std::memory_order_release);
        max_addr.store(mx, std::memory_order_release);
        entry_count.store(entries.size(), std::memory_order_release);
    }

    void unregisterRanges(const bronze_code_range* ranges, uint32_t count) {
        if (!ranges) return;
        std::lock_guard<std::mutex> lock(mu);
        registered_ptrs.erase(ranges);
        entries.erase(
            std::remove_if(entries.begin(), entries.end(),
                           [ranges, count](const RangeEntry& re) {
                                return re.range >= ranges && re.range < ranges + count;
                           }),
            entries.end());
        if (entries.empty()) {
            min_addr.store(UINTPTR_MAX, std::memory_order_release);
            max_addr.store(0, std::memory_order_release);
        } else {
            min_addr.store(entries.front().start, std::memory_order_release);
            uintptr_t mx = 0;
            for (const auto& e : entries) if (e.end > mx) mx = e.end;
            max_addr.store(mx, std::memory_order_release);
        }
        entry_count.store(entries.size(), std::memory_order_release);
    }

    const bronze_code_range* find(const void* pc) {
        if (!pc || entry_count.load(std::memory_order_acquire) == 0) return nullptr;
        uintptr_t addr = reinterpret_cast<uintptr_t>(pc);
        if (addr < min_addr.load(std::memory_order_relaxed) ||
            addr >= max_addr.load(std::memory_order_relaxed)) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mu);
        if (entries.empty()) return nullptr;
        auto it = std::upper_bound(
            entries.begin(), entries.end(), addr,
            [](uintptr_t val, const RangeEntry& e) { return val < e.start; });
        if (it == entries.begin()) return nullptr;
        --it;
        if (addr >= it->start && addr < it->end) {
            return it->range;
        }
        return nullptr;
    }

    // The descriptor whose `code` (a function object's entry) is `code`: a
    // scan, for the rare question a frame's own descriptor did not answer.
    const bronze_fn_desc* descOfCode(const void* code) {
        std::lock_guard<std::mutex> lock(mu);
        for (const RangeEntry& e : entries) {
            if (e.range->desc && e.range->desc->code == code) return e.range->desc;
        }
        return nullptr;
    }

    // A descriptor of a function in `file` (its own pointer) whose code `has` answers for.
    const bronze_fn_desc* descInFile(const char* file, bool (*has)(const void*)) {
        std::lock_guard<std::mutex> lock(mu);
        for (const RangeEntry& e : entries) {
            if (e.range->desc && e.range->desc->file == file && has(e.range->desc->code)) return e.range->desc;
        }
        return nullptr;
    }
};

// Descriptors of one source function: its generic code, its speculated
// copies and their resume twin each have their own, which agree on the
// function's file, position and name.
bool sameSourceFunction(const bronze_fn_desc* a, const bronze_fn_desc* b) {
    return a == b || (a != nullptr && b != nullptr && a->def_line == b->def_line && a->def_col == b->def_col &&
                      a->file == b->file && a->name != nullptr && b->name != nullptr &&
                      std::strcmp(a->name, b->name) == 0);
}

static CodeRangeRegistry g_code_ranges;

struct InflatedPcChunk {
    uint32_t fnCount = 0;
    std::vector<uint8_t> data;
};

struct PcChunkCache {
    static constexpr uint32_t kMagic = 0x5A544350u;  // "PCTZ"
    static constexpr uint32_t kVersion = 1u;
    static constexpr size_t kHeaderSize = 24u;
    std::mutex mu;
    std::unordered_map<const uint8_t*, std::shared_ptr<const InflatedPcChunk>> cache;

    static uint32_t readU32Le(const uint8_t* p) noexcept {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    std::shared_ptr<const InflatedPcChunk> get(const uint8_t* chunk) {
        if (!chunk) return nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (auto it = cache.find(chunk); it != cache.end()) return it->second;
        }
        const uint32_t magic = readU32Le(chunk);
        const uint32_t version = readU32Le(chunk + 4);
        const uint8_t codec = chunk[8];
        const uint32_t fnCount = readU32Le(chunk + 12);
        const uint32_t rawSize = readU32Le(chunk + 16);
        const uint32_t compSize = readU32Le(chunk + 20);
        if (magic != kMagic || version != kVersion || fnCount == 0 ||
            rawSize == 0 || rawSize > support::deflate::kMaxInflateSourceBytes ||
            static_cast<uint64_t>(fnCount) * 8u > rawSize) {
            return nullptr;
        }
        auto fresh = std::make_shared<InflatedPcChunk>();
        fresh->fnCount = fnCount;
        const uint8_t* payload = chunk + kHeaderSize;
        if (codec == 0) {
            if (compSize != rawSize) return nullptr;
            fresh->data.assign(payload, payload + rawSize);
        } else if (codec == 1) {
            if (compSize == 0) return nullptr;
            fresh->data.reserve(std::min<size_t>(rawSize, 1u << 20));
            support::deflate::Inflater inf(support::deflate::DeflateFormat::Raw);
            inf.setMaxOutput(rawSize);
            std::string err;
            if (!inf.push(payload, compSize, fresh->data, err) || !inf.finish(fresh->data, err) ||
                fresh->data.size() != rawSize) {
                return nullptr;
            }
        } else {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mu);
        return cache.emplace(chunk, std::move(fresh)).first->second;
    }

    void evict(const std::vector<const uint8_t*>& ptrs) {
        if (ptrs.empty()) return;
        std::lock_guard<std::mutex> lock(mu);
        for (const uint8_t* p : ptrs) cache.erase(p);
    }
};

PcChunkCache& pcChunks() {
    static auto* c = new PcChunkCache();
    return *c;
}

std::atomic<InterpretedFrameWalker> g_interpreted_walker{nullptr};

// The calling thread's interpreted frames, innermost first (ascending stack
// address), or none without a walker.
std::vector<InterpretedFrame> interpretedFrames() {
    std::vector<InterpretedFrame> out;
    InterpretedFrameWalker walker = g_interpreted_walker.load(std::memory_order_acquire);
    if (!walker) return out;
    out.resize(64);
    size_t n = walker(out.data(), out.size());
    if (n > out.size()) {
        out.resize(n);
        n = walker(out.data(), out.size());
    }
    out.resize(std::min(n, out.size()));
    return out;
}

static void query_stack_bounds(uintptr_t& low, uintptr_t& high) {
#if defined(_WIN32)
    NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    if (tib) {
        low = reinterpret_cast<uintptr_t>(tib->StackLimit);
        high = reinterpret_cast<uintptr_t>(tib->StackBase);
        return;
    }
#elif defined(__APPLE__)
    char marker = 0;
    const uintptr_t cur_sp = reinterpret_cast<uintptr_t>(&marker);
    uintptr_t addr = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
    size_t stack_size = pthread_get_stacksize_np(pthread_self());
    if (pthread_main_np()) {
        struct rlimit rl;
        if (getrlimit(RLIMIT_STACK, &rl) == 0) {
            if (rl.rlim_cur >= RLIM_INFINITY || rl.rlim_cur == 0) {
                stack_size = 8 * 1024 * 1024;
            } else {
                stack_size = static_cast<size_t>(rl.rlim_cur);
            }
        } else {
            stack_size = 8 * 1024 * 1024;
        }
    }
    if (addr > cur_sp) {
        high = addr;
        low = (high > stack_size) ? (high - stack_size) : 0;
    } else {
        low = addr;
        high = low + stack_size;
    }
    return;
#elif defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* stack_addr = nullptr;
        size_t stack_size = 0;
        pthread_attr_getstack(&attr, &stack_addr, &stack_size);
        pthread_attr_destroy(&attr);
        low = reinterpret_cast<uintptr_t>(stack_addr);
        high = low + stack_size;
        return;
    }
#endif
    low = 0;
    high = UINTPTR_MAX;
}

// A thread's stack does not move, and asking for it is not cheap: glibc
// answers pthread_getattr_np for the main thread by reading /proc/self/maps
// line by line, which was a file read per Error created. Asked once per
// thread. A fiber (a compartment's code, so every bro Worker's) runs on a
// stack of its own and knows its bounds: by the thread's, every frame on it
// was out of bounds and a stack had no compiled frame in it.
static void get_stack_bounds(uintptr_t& low, uintptr_t& high) {
    if (auto* f = brass::gc::Fiber::current()) {
        f->stack_bounds(low, high);
        return;
    }
    thread_local uintptr_t t_low = 0;
    thread_local uintptr_t t_high = 0;
    thread_local bool t_known = false;
    if (!t_known) {
        query_stack_bounds(t_low, t_high);
        t_known = true;
    }
    low = t_low;
    high = t_high;
}

// Whether a key's text is `ascii`, compared in place: converting every key
// on the chain to UTF-8 to compare it was an allocation per key per Error.
bool keyIs(const StringHeader* key, std::string_view ascii) {
    if (key->getLength() != ascii.size()) return false;
    if (key->isLatin1()) return std::memcmp(key->latin1Data(), ascii.data(), ascii.size()) == 0;
    const uint16_t* units = key->utf16Data();
    for (size_t i = 0; i < ascii.size(); ++i) {
        if (units[i] != static_cast<unsigned char>(ascii[i])) return false;
    }
    return true;
}

bool lookupProp(ObjectHeader* obj, std::string_view keyStr, Value& out) {
    for (uint32_t depth = 0; depth <= ObjectHeader::kMaxPrototypeDepth; ++depth) {
        ObjectHeader* cur = depth == 0 ? obj : obj->protoAncestor(depth);
        if (!cur) return false;
        if (!cur->shape) continue;
        for (PropertyKey k : cur->shape->ownKeysInInsertionOrder()) {
            if (k.isString() && keyIs(k.string(), keyStr)) {
                PropertyInfo info;
                if (cur->shape->lookupProperty(k, info) && !info.accessor) {
                    out = cur->getSlot(info.slot);
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

uint32_t getStackTraceLimit() {
    const Value limit = rtReplaceableBuiltinValue(ReplaceableBuiltin::ErrorStackTraceLimit);
    if (!limit.isNumber()) return 0;
    const double d = limit.asNumber();
    if (!(d > 0.0)) return 0;
    return d > 10000.0 ? 10000 : static_cast<uint32_t>(d);
}

}  // namespace

void rtSetInterpretedFrameWalker(InterpretedFrameWalker walker) noexcept {
    g_interpreted_walker.store(walker, std::memory_order_release);
}

InterpretedFrameWalker rtGetInterpretedFrameWalker() noexcept {
    return g_interpreted_walker.load(std::memory_order_acquire);
}

void bronze_register_code_ranges_internal(const void* ranges, uint32_t count) {
    g_code_ranges.registerRanges(static_cast<const bronze_code_range*>(ranges), count);
}

void bronze_unregister_code_ranges_internal(const void* ranges, uint32_t count) {
    const auto* cr = static_cast<const bronze_code_range*>(ranges);
    std::vector<const uint8_t*> evictPtrs;
    if (cr && count > 0) {
        std::unordered_set<const uint8_t*> seen;
        for (uint32_t i = 0; i < count; ++i) {
            if ((cr[i].flags & BRONZE_CODE_RANGE_PC_CHUNKED) != 0 && cr[i].pc_table &&
                seen.insert(cr[i].pc_table).second) {
                evictPtrs.push_back(cr[i].pc_table);
            }
        }
    }
    g_code_ranges.unregisterRanges(cr, count);
    pcChunks().evict(evictPtrs);
}

const bronze_code_range* find_code_range(const void* pc) {
    return g_code_ranges.find(pc);
}

bool find_code_site(const void* pc, CodeSite& out) {
    const bronze_code_range* cr = find_code_range(pc);
    if (!cr || !cr->desc) return false;
    out.range = cr;
    out.desc = cr->desc;
    out.line = cr->desc->def_line;
    out.col = cr->desc->def_col;
    out.file = cr->desc->file;
    out.inline_frame = 0;
    const uintptr_t pc_off = reinterpret_cast<uintptr_t>(pc) - reinterpret_cast<uintptr_t>(cr->code_start);
    bronze_pc_entry at{};
    bool hasEntry = false;
    std::shared_ptr<const InflatedPcChunk> chunkHolder;
    const bool pcChunked = (cr->flags & BRONZE_CODE_RANGE_PC_CHUNKED) != 0;
    if (cr->pc_table && pc_off <= UINT32_MAX) {
        if (pcChunked) {
            chunkHolder = pcChunks().get(cr->pc_table);
            if (chunkHolder && cr->pc_count < chunkHolder->fnCount) {
                const uint8_t* dir = chunkHolder->data.data() + static_cast<size_t>(cr->pc_count) * 8u;
                const uint32_t byteOff = PcChunkCache::readU32Le(dir);
                const uint32_t entryCount = PcChunkCache::readU32Le(dir + 4);
                const uint64_t dirEnd = static_cast<uint64_t>(chunkHolder->fnCount) * 8u;
                if (byteOff >= dirEnd && byteOff < chunkHolder->data.size() && entryCount > 0) {
                    const uint8_t* chunkEnd = chunkHolder->data.data() + chunkHolder->data.size();
                    hasEntry = pctable::lookup(chunkHolder->data.data() + byteOff, entryCount,
                                               static_cast<uint32_t>(pc_off), at, chunkEnd);
                }
            }
        } else if (cr->pc_count > 0) {
            hasEntry = pctable::lookup(cr->pc_table, cr->pc_count, static_cast<uint32_t>(pc_off), at);
        }
    }
    if (hasEntry) {
        out.line = at.line;
        out.col = at.col;
        const bool ownFile = cr->files && at.file < cr->file_count && cr->files[at.file];
        if (ownFile) out.file = cr->files[at.file];
        if (at.inline_frame != 0 && at.inline_frame <= cr->inline_frame_count && cr->inline_frames) {
            const bronze_inline_frame& f = cr->inline_frames[at.inline_frame - 1];
            if (f.desc) {
                out.desc = f.desc;
                out.inline_frame = at.inline_frame;
                // A position whose pc entry names no file is in the
                // callee's own file, not the range's.
                if (!ownFile) out.file = f.desc->file;
            }
        }
    }
    return true;
}

bool outer_code_site(CodeSite& site) {
    const bronze_code_range* cr = site.range;
    if (!cr || site.inline_frame == 0 || site.inline_frame > cr->inline_frame_count || !cr->inline_frames) {
        return false;
    }
    const bronze_inline_frame& f = cr->inline_frames[site.inline_frame - 1];
    const bronze_inline_frame* parent =
        (f.parent != 0 && f.parent <= cr->inline_frame_count) ? &cr->inline_frames[f.parent - 1] : nullptr;
    site.desc = (parent && parent->desc) ? parent->desc : cr->desc;
    site.inline_frame = parent ? f.parent : 0;
    site.line = f.line;
    site.col = f.col;
    site.file = (cr->files && f.file < cr->file_count && cr->files[f.file]) ? cr->files[f.file] : site.desc->file;
    return true;
}

// The async functions waiting on the one running now, as node prints them:
// "at async <name>" for each frame of brass's async stack past the running
// one (which the walk above already showed, as its body's frame). A body is
// named for its function (lower_generator.cpp: "<fn>.body"), less the
// "mod<N>." a module-graph function carries.
static void appendAsyncFrames(std::string& out, uint32_t& count, uint32_t limit, std::vector<StackSite>* sites) {
    if (brass::runtime::current_coro_frame() == 0) return;
    const std::vector<brass::runtime::CoroStackEntry> chain = brass::runtime::current_async_stack();
    for (size_t i = 1; i < chain.size() && count < limit; ++i) {
        std::string name(chain[i].name);
        // A fixed-code frame (a built program's) names no body: its code
        // does, through the program's code ranges.
        const auto* f = reinterpret_cast<const brass::runtime::BrassCoroFrame*>(chain[i].frame);
        if (name.empty() && (f->flags & brass::runtime::CORO_FLAG_BODY) == 0) {
            if (const bronze_code_range* cr = find_code_range(f->fn_ptr); cr && cr->desc && cr->desc->name) {
                name = cr->desc->name;
            }
        }
        if (name.size() > 5 && name.compare(name.size() - 5, 5, ".body") == 0) name.resize(name.size() - 5);
        if (name.size() > 3 && name.compare(0, 3, "mod") == 0) {
            size_t d = 3;
            while (d < name.size() && name[d] >= '0' && name[d] <= '9') ++d;
            if (d > 3 && d < name.size() && name[d] == '.') name.erase(0, d + 1);
        }
        if (name.empty() || name.compare(0, 5, "__anon") == 0) name = "<anonymous>";
        out += "\n    at async " + name;
        if (sites) {
            StackSite site{.text = "async " + name, .function = name, .file = {}, .async = true};
            if (name == "<anonymous>") site.function.clear();
            sites->push_back(std::move(site));
        }
        ++count;
    }
}

namespace {
std::shared_mutex g_spansMutex;
std::atomic<bool> g_haveSpans{false};
std::unordered_map<std::string, std::vector<SourceSpan>>& sourceSpans() {
    static auto* spans = new std::unordered_map<std::string, std::vector<SourceSpan>>();
    return *spans;
}
}  // namespace

void toSourceSpan(std::string& file, uint32_t& line, uint32_t& col) {
    if (!g_haveSpans.load(std::memory_order_acquire)) return;
    std::shared_lock lock(g_spansMutex);
    const auto unit = sourceSpans().find(file);
    if (unit == sourceSpans().end()) return;
    const SourceSpan* in = nullptr;
    for (const SourceSpan& s : unit->second) {
        if (s.line > line) break;
        in = &s;
    }
    if (!in) return;
    if (line == in->line && col > in->cols) col -= in->cols;
    line = in->fileLine + (line - in->line);
    file = std::string(in->file);
}

void setSourceSpans(const std::string& unit, std::vector<SourceSpan> spans) {
    std::unique_lock lock(g_spansMutex);
    if (spans.empty()) sourceSpans().erase(unit);
    else sourceSpans()[unit] = std::move(spans);
    g_haveSpans.store(!sourceSpans().empty(), std::memory_order_release);
}

namespace {
struct StackFrameInfo {
    const bronze_fn_desc* desc = nullptr;
    uint32_t line = 0;
    uint32_t col = 0;
    const void* code = nullptr;
    const char* builtin_name = nullptr;
    const char* file = nullptr;  // the position's file (CodeSite::file)
};

#if defined(__APPLE__) && defined(BRASS_NATIVE_UNWIND)
static std::atomic<uint64_t> g_appleImageGen{1};

static void appleImageChanged(const struct mach_header*, intptr_t) {
    g_appleImageGen.fetch_add(1, std::memory_order_release);
}

static const char* appleNativeDisplayName(const void* call_pc) {
    static std::once_flag registered;
    std::call_once(registered, [] {
        _dyld_register_func_for_add_image(&appleImageChanged);
        _dyld_register_func_for_remove_image(&appleImageChanged);
    });
    struct Entry {
        const void* pc = nullptr;
        uint64_t imageGen = 0;
        uint64_t nameGen = 0;
        const char* name = nullptr;
    };
    constexpr size_t kSlots = 256;
    thread_local Entry cache[kSlots]{};
    const uint64_t imageGen = g_appleImageGen.load(std::memory_order_acquire);
    const uint64_t nameGen = rtNativeDisplayNameGen();
    const uintptr_t addr = reinterpret_cast<uintptr_t>(call_pc);
    Entry& e = cache[((addr >> 2) * 11400714819323198485ull) >> 56];
    if (e.pc == call_pc && e.imageGen == imageGen && e.nameGen == nameGen) {
        return e.name;
    }
    const char* name = nullptr;
    Dl_info dlinfo;
    if (dladdr(call_pc, &dlinfo) && dlinfo.dli_saddr) {
        name = rtGetNativeDisplayName(dlinfo.dli_saddr);
    }
    e = {call_pc, imageGen, nameGen, name};
    return name;
}
#endif

// The calling thread's JS frames, innermost first, up to `cap` of them.
std::vector<StackFrameInfo> collectFrames(size_t cap) {
    uintptr_t stack_low = 0, stack_high = 0;
    get_stack_bounds(stack_low, stack_high);

    auto valid_ptr = [&](const void* p, size_t sz = sizeof(void*)) -> bool {
        uintptr_t a = reinterpret_cast<uintptr_t>(p);
        return (a & 7) == 0 && a >= stack_low && a + sz <= stack_high;
    };

    std::vector<StackFrameInfo> frames;

    // Compiled frames are found by walking the native stack; interpreted ones
    // are the interpreter's to report (interpreted_frames.h), each with the
    // stack address of its record. The two lists merge by that address: an
    // interpreted frame whose record lies below a native frame's stack
    // pointer is more recent than that native frame. The walk ends at the
    // first top-level frame of either kind, the program's outermost.
    const std::vector<InterpretedFrame> interpreted = interpretedFrames();
    size_t nextInterpreted = 0;
    bool reachedTop = false;
    const auto done = [&] { return reachedTop || frames.size() >= cap; };
    const auto flushInterpreted = [&](uintptr_t bound) {
        while (!done() && nextInterpreted < interpreted.size() &&
               interpreted[nextInterpreted].stackAddress < bound) {
            const InterpretedFrame& f = interpreted[nextInterpreted++];
            if (!f.desc) continue;
            frames.push_back({f.desc, f.line, f.col, f.desc->code, nullptr, f.file});
            reachedTop = (f.desc->flags & BRONZE_FN_DESC_TOPLEVEL) != 0;
        }
    };
    // One frame per function the position is in: an inlined call's callee
    // frames first, innermost out, then the range's own, each at the
    // position its frame would have reported had the call been made.
    //
    // The frame under a resume twin's is the one whose guard left for it
    // (BRONZE_CODE_RANGE_TWIN): the twin has reported that activation, so at
    // its caller's position the twin's function is passed over, with the
    // calls compiled into it that the guard was in. That frame is the
    // function's speculated code (its own leave) or a caller's that inlined it
    // (a resume.call, positioned at the guard in the inlined copy:
    // opt/inline splice.cpp), whose descriptors are not the twin's (G's) but
    // describe the same source function (sameSourceFunction).
    const bronze_fn_desc* underTwin = nullptr;
    const auto pushCompiled = [&](const CodeSite& found) {
        CodeSite site = found;
        const bronze_fn_desc* finished = underTwin;
        underTwin = (found.range->flags & BRONZE_CODE_RANGE_TWIN) != 0 ? found.range->desc : nullptr;
        while (finished != nullptr) {
            const bool last = sameSourceFunction(site.desc, finished);
            if (!outer_code_site(site)) return;
            if (last) break;
        }
        while (true) {
            const bool own = site.inline_frame == 0 && site.desc == site.range->desc;
            frames.push_back({site.desc, site.line, site.col, own ? site.range->code_start : site.desc->code, nullptr,
                              site.file});
            reachedTop = (site.desc->flags & BRONZE_FN_DESC_TOPLEVEL) != 0;
            if (done() || !outer_code_site(site)) break;
        }
    };

#if defined(_WIN32) && defined(_M_X64)
    CONTEXT ctx;
    RtlCaptureContext(&ctx);

    while (ctx.Rip != 0 && !done()) {
        uintptr_t prev_rip = ctx.Rip;
        uintptr_t prev_rsp = ctx.Rsp;

        // This frame's own locals lie at or above its stack pointer.
        flushInterpreted(ctx.Rsp);
        if (done()) break;

        // The first frame's Rip is the instruction after the call into the
        // runtime, and every later one a return address: the byte before it
        // is the call, and the range and pc-table lookups both see that byte.
        // A frame that deoptimized is finished by its Tier-0 frame, which
        // the interpreted frames report (brass_native_frame_deoptimized).
        if (CodeSite site; !brass::brass_native_frame_deoptimized(ctx.Rip) &&
                           find_code_site(reinterpret_cast<const void*>(ctx.Rip - 1), site)) {
            pushCompiled(site);
            if (done()) break;
        }

        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fnEntry = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
        if (fnEntry) {
            void* fnBegin = reinterpret_cast<void*>(imageBase + fnEntry->BeginAddress);
            const char* builtinName = rtGetNativeDisplayName(fnBegin);
            if (builtinName) {
                frames.push_back({nullptr, 0, 0, nullptr, builtinName});
            }

            void* handlerData = nullptr;
            DWORD64 establisherFrame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fnEntry,
                             &ctx, &handlerData, &establisherFrame, nullptr);
        } else {
            // Leaf function or unrecorded frame: rip = [rsp]; rsp += 8
            if (!valid_ptr(reinterpret_cast<const void*>(ctx.Rsp), 8)) {
                break;
            }
            ctx.Rip = *reinterpret_cast<const uintptr_t*>(ctx.Rsp);
            ctx.Rsp += 8;
        }

        if (ctx.Rip == prev_rip && ctx.Rsp == prev_rsp) {
            break;
        }
    }
#elif defined(BRASS_NATIVE_UNWIND)
    // Every frame stepped by its unwind information (brass's
    // brass_unwind_step): the CFI generated code registers as it is loaded,
    // and each image's own, so neither the runtime nor a host needs a
    // frame-pointer chain. Each frame's pc is the address after its call, so
    // the byte before it is what the lookups see: a call that ends a function
    // (a throw, say) returns to the next function's first byte.
    //
    // A builtin is named by the start of the function holding the pc, which
    // the unwinder's FDE lookup answers the way RtlLookupFunctionEntry does
    // above. dladdr cannot: it knows dynamic symbols only, and the shared
    // runtime exports the ABI and nothing else, so it would name the nearest
    // export before the pc rather than the builtin itself.
    // Rows found by earlier walks are reused while no unwind information
    // has changed (native_unwind.hpp): an Error's frames are mostly the
    // ones the last Error saw.
    brass::UnwindRowCacheScope row_cache;
    brass::NativeUnwindFrame cur;
    bool have = brass::brass_capture_frame(cur, 0);
    while (have && !done()) {
        if (!valid_ptr(reinterpret_cast<const void*>(cur.sp), 8)) break;
        void* call_pc = reinterpret_cast<void*>(cur.ip - 1);

        // This frame's own locals lie at or above its stack pointer;
        // everything below it is more recent than the frame.
        flushInterpreted(cur.sp);
        if (done()) break;

        if (brass::brass_native_frame_deoptimized(cur.ip)) {
            // Finished by its Tier-0 frame, which the interpreted frames
            // report (brass_native_frame_deoptimized): not a frame of its own.
        } else if (CodeSite site; find_code_site(call_pc, site)) {
            pushCompiled(site);
            if (done()) break;
#if defined(__APPLE__)
        } else if (const char* builtinName = appleNativeDisplayName(call_pc)) {
            frames.push_back({nullptr, 0, 0, nullptr, builtinName});
        }
#else
        } else if (void* fnBegin = reinterpret_cast<void*>(
                       brass::brass_function_start(reinterpret_cast<uintptr_t>(call_pc)))) {
            const char* builtinName = rtGetNativeDisplayName(fnBegin);
            if (builtinName) {
                frames.push_back({nullptr, 0, 0, nullptr, builtinName});
            }
        }
#endif
        have = brass::brass_unwind_step(cur);
    }
#endif
    // Interpreted frames older than every native frame the walk reached.
    flushInterpreted(UINTPTR_MAX);
    // A part of a function stands for the frame that called it.
    for (size_t i = 0; i + 1 < frames.size(); ++i) {
        if (frames[i].desc && (frames[i].desc->flags & BRONZE_FN_DESC_PART) != 0) {
            frames.erase(frames.begin() + static_cast<ptrdiff_t>(i) + 1);
        }
    }
    return frames;
}
}  // namespace

bool rtInnermostJsPosition(JsPosition& out) {
    const std::vector<StackFrameInfo> frames = collectFrames(1);
    if (frames.empty() || !frames[0].desc || frames[0].line == 0 || frames[0].col == 0) return false;
    const StackFrameInfo& f = frames[0];
    if (f.desc->flags & (BRONZE_FN_DESC_BUILTIN | BRONZE_FN_DESC_HIDDEN)) return false;
    out = {f.desc, f.file ? f.file : f.desc->file, f.line, f.col};
    return true;
}

const bronze_fn_desc* rtDescInFile(const char* file, bool (*has)(const void* code)) {
    return g_code_ranges.descInFile(file, has);
}

std::string bronze_format_stack_trace(Value errorObj, Value skipFn, std::vector<StackSite>* sites) {
    std::string nameStr = "Error";
    std::string msgStr = "";

    if (errorObj.isObject() && errorObj.asObject<HeapObjectHeader>()->flags == HeapKind::Plain) {
        ObjectHeader* obj = errorObj.asObject<ObjectHeader>();
        Value nameVal;
        if (lookupProp(obj, "name", nameVal) && nameVal.isString()) {
            nameStr = rtUtf8Chars(nameVal.asString<StringHeader>());
        }
        Value msgVal;
        if (lookupProp(obj, "message", msgVal) && msgVal.isString()) {
            msgStr = rtUtf8Chars(msgVal.asString<StringHeader>());
        }
    }

    std::string header;
    if (nameStr.empty()) {
        header = msgStr;
    } else if (msgStr.empty()) {
        header = nameStr;
    } else {
        header = nameStr + ": " + msgStr;
    }

    const uint32_t limit = getStackTraceLimit();
    if (limit == 0) return header;

    // More than are shown: what is above `skipFn`, however deep the natives between are.
    const std::vector<StackFrameInfo> frames = collectFrames(limit + (skipFn.isObject() ? 64 : 10));

    size_t start_idx = 0;
    if (skipFn.isObject() && skipFn.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        FunctionHeader* fn = skipFn.asObject<FunctionHeader>();
        const void* targetCode = reinterpret_cast<const void*>(fn->code);
        bool found = false;
        for (size_t i = 0; i < frames.size(); ++i) {
            if (frames[i].desc && targetCode != nullptr) {
                if (frames[i].desc->code == targetCode || frames[i].code == targetCode) {
                    start_idx = i + 1;
                    found = true;
                    break;
                }
                const bronze_code_range* cr = find_code_range(targetCode);
                if (cr && cr->desc == frames[i].desc) {
                    start_idx = i + 1;
                    found = true;
                    break;
                }
            }
        }
        // The activation may be another copy's frame: the generic code's
        // resume twin finishing the call after a guard of the speculated code
        // the function object enters left, or the generic code once that code
        // retired.
        if (const bronze_fn_desc* own = found || targetCode == nullptr ? nullptr : g_code_ranges.descOfCode(targetCode)) {
            for (size_t i = 0; i < frames.size() && !found; ++i) {
                if (frames[i].desc && sameSourceFunction(frames[i].desc, own)) {
                    start_idx = i + 1;
                    found = true;
                }
            }
        }
        if (!found) return header;
    }

    std::string out = header;
    uint32_t count = 0;
    for (size_t i = start_idx; i < frames.size() && count < limit; ++i) {
        const auto& fi = frames[i];
        if (fi.builtin_name) {
            const std::string name = fi.builtin_name;
            out += "\n    at " + name + " (<anonymous>)";
            if (sites) sites->push_back({.text = name + " (<anonymous>)", .function = name, .file = {}});
            ++count;
            continue;
        }
        const bronze_fn_desc* desc = fi.desc;
        if (!desc) continue;
        // A self-hosted builtin's own helpers (lower_selfhost.cpp): part of
        // the builtin's algorithm, as unlisted as a C++ builtin's calls.
        if (desc->flags & BRONZE_FN_DESC_HIDDEN) continue;

        std::string lineStr;
        bool isAnon = ((desc->flags & BRONZE_FN_DESC_TOPLEVEL) || !desc->name ||
                       desc->name[0] == '\0' || strcmp(desc->name, "<anonymous>") == 0);
        const char* file = fi.file ? fi.file : desc->file;
        std::string fileStr = (file && file[0] != '\0') ? file : "<anonymous>";
        uint32_t line = fi.line ? fi.line : desc->def_line;
        uint32_t col = fi.col ? fi.col : desc->def_col;
        if (line == 0) line = 1;
        if (col == 0) col = 1;
        toSourceSpan(fileStr, line, col);
        toOriginalPosition(fileStr, line, col);

        if (desc->flags & BRONZE_FN_DESC_BUILTIN) {
            lineStr = "    at " + std::string(desc->name ? desc->name : "<anonymous>") +
                      " (<anonymous>)";
        } else if (isAnon) {
            if (fileStr == "<anonymous>") {
                lineStr = "    at <anonymous>";
            } else {
                lineStr = "    at " + fileStr + ":" + std::to_string(line) + ":" +
                          std::to_string(col);
            }
        } else {
            std::string fnName;
            if (desc->flags & BRONZE_FN_DESC_CONSTRUCTOR) {
                fnName = "new " + std::string(desc->name);
            } else {
                fnName = desc->name;
            }
            if (fileStr == "<anonymous>") {
                lineStr = "    at " + fnName + " (<anonymous>)";
            } else {
                lineStr = "    at " + fnName + " (" + fileStr + ":" + std::to_string(line) +
                          ":" + std::to_string(col) + ")";
            }
        }
        out += "\n" + lineStr;
        if (sites) {
            const bool placed = !(desc->flags & BRONZE_FN_DESC_BUILTIN) && fileStr != "<anonymous>";
            sites->push_back({.text = lineStr.substr(lineStr.find("at ") + 3),
                              .function = isAnon ? std::string() : std::string(desc->name),
                              .file = placed ? fileStr : std::string(),
                              .line = placed ? line : 0,
                              .col = placed ? col : 0,
                              .constructs = !isAnon && (desc->flags & BRONZE_FN_DESC_CONSTRUCTOR) != 0});
        }
        ++count;
    }
    appendAsyncFrames(out, count, limit, sites);
    return out;
}

void bronze_install_stack(Value errorObj, Value skipFn) {
    if (!errorObj.isObject()) return;
    Rooted<Value> self{errorObj};
    Rooted<Value> skip{skipFn};
    Rooted<Value> prepare{rtStackPreparer()};
    Rooted<Value> val{Value::fromUndefined()};
    std::vector<StackSite> sites;
    const bool asked = !prepare.get().isUndefined();
    const std::string stackStr = bronze_format_stack_trace(self.get(), skip.get(), asked ? &sites : nullptr);
    if (!asked || !rtPrepareStack(prepare, self, sites, val)) val.set(rtMakeString(stackStr));
    Rooted<Value> key{rtMakeString("stack")};
    self.get().asObject<ObjectHeader>()->setProp(
        rtHeap(), rtArena(), key, val,
        /*ic=*/nullptr, /*enumerable=*/false, /*defineOwn=*/true,
        /*receiver=*/nullptr, /*refused=*/nullptr,
        /*writable=*/true, /*configurable=*/true);
}

bool findCurrentJsCaller(char* outBuf, size_t outSize) {
    if (!outBuf || outSize == 0) return false;
#if defined(BRASS_NATIVE_UNWIND)
    brass::UnwindRowCacheScope row_cache;
    brass::NativeUnwindFrame cur;
    bool have = brass::brass_capture_frame(cur, 1);
    for (int step = 0; have && step < 8; ++step) {
        if (cur.sp < 0x1000 || cur.ip < 0x1000) break;
        void* call_pc = reinterpret_cast<void*>(cur.ip - 1);
        CodeSite site;
        if (!brass::brass_native_frame_deoptimized(cur.ip) && find_code_site(call_pc, site) && site.desc) {
            const char* fn = (site.desc->name && site.desc->name[0]) ? site.desc->name : "(anon)";
            std::snprintf(outBuf, outSize, "@%s:%u", fn, site.line);
            return true;
        }
        have = brass::brass_unwind_step(cur);
    }
#endif
    return false;
}

}  // namespace bronze::runtime

extern "C" void bronze_register_code_ranges(const void* ranges, uint32_t count) {
    bronze::runtime::bronze_register_code_ranges_internal(ranges, count);
    bronze::runtime::registerCodeStackMaps(static_cast<const bronze_code_range*>(ranges), count);
}

extern "C" void bronze_unregister_code_ranges(const void* ranges, uint32_t count) {
    bronze::runtime::unregisterCodeStackMaps(static_cast<const bronze_code_range*>(ranges));
    bronze::runtime::bronze_unregister_code_ranges_internal(ranges, count);
}

#include "embed/embed_unread_options.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <set>

#include "embed/embed_bind_watch.h"
#include "embed/embed_watch.h"
#include "runtime/heap.h"
#include "runtime/host_property_watch.h"
#include "runtime/key_list.h"
#include "runtime/object.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"

namespace bronze::embed {
namespace detail {

using namespace bronze::runtime;

std::atomic<bool> g_watchOptions{false};
thread_local OptionWatch* t_optionWatch = nullptr;

namespace {

const ObjectHeader* barePlain(Value v) {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return nullptr;
    const auto* o = v.asObject<ObjectHeader>();
    return o->isBarePlain() ? o : nullptr;
}

std::vector<std::string> ownNames(const ObjectHeader* o) {
    std::vector<std::string> out;
    if (const auto* keys = rtShapeEnumerableStringKeys(o->shape)) {
        for (const StringHeader* key : *keys) out.push_back(rtUtf8Chars(key));
        return out;
    }
    const StringKeyList keys = rtOwnStringKeysOrdered(o);
    for (const StringHeader* key : keys) out.push_back(rtUtf8Chars(key));
    return out;
}

std::mutex g_mu;
std::shared_ptr<const UnreadOptionHandler> g_handler;

std::set<std::string>& told() {
    static auto* s = new std::set<std::string>();
    return *s;
}

}  // namespace

// The objects one call was given, which `watched` roots.
struct OptionWatch {
    static constexpr int kMost = 16;
    Value objects[kMost];
    std::string paths[kMost];              // "" for an argument, "material." for one in it
    std::vector<std::string> read[kMost];
    bool taken[kMost] = {};
    int count = 0;
    OptionWatch* outer = t_optionWatch;

    OptionWatch() { t_optionWatch = this; }
    ~OptionWatch() { t_optionWatch = outer; }

    // An array is kept for the objects in it, and has no names of its own.
    static bool isArray(Value v) {
        return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::Array;
    }

    void add(Value v, std::string path) {
        if (count == kMost || (!barePlain(v) && !isArray(v))) return;
        for (int i = 0; i < count; ++i)
            if (objects[i].rawBits() == v.rawBits()) return;
        objects[count] = v;
        paths[count++] = std::move(path);
    }
    int find(Value v) const {
        for (int i = 0; i < count; ++i)
            if (objects[i].rawBits() == v.rawBits()) return i;
        return -1;
    }
};

bool holdsPlainObject(std::span<const Value> args) {
    return std::any_of(args.begin(), args.end(), [](Value v) { return barePlain(v) != nullptr; });
}

void noteOptionRead(Value obj, std::string_view key, Value value) {
    // A function called by another reads the options that one was given.
    for (OptionWatch* w = t_optionWatch; w; w = w->outer) {
        const int i = w->find(obj);
        if (i < 0) continue;
        auto& read = w->read[i];
        if (std::find(read.begin(), read.end(), key) == read.end()) read.emplace_back(key);
        w->add(value, w->paths[i] + std::string(key) + ".");
    }
}

void noteOptionElement(Value array, Value value) {
    if (!barePlain(value)) return;
    for (OptionWatch* w = t_optionWatch; w; w = w->outer) {
        const int i = w->find(array);
        if (i < 0) continue;
        std::string path = w->paths[i];
        if (!path.empty()) path.pop_back();
        w->add(value, path + "[].");
    }
}

namespace {
template <typename Call>
void watched(const std::string& name, std::span<const Value> args, Call&& call) {
    std::vector<UnreadOptions> found;
    {
        OptionWatch watch;
        ShadowStackFrame frame;
        frame.rootSpan(watch.objects, OptionWatch::kMost);
        for (Value v : args) watch.add(v, "");
        call();
        for (int i = 0; i < watch.count; ++i) {
            if (watch.taken[i] || watch.read[i].empty()) continue;
            const ObjectHeader* o = barePlain(watch.objects[i]);
            if (!o) continue;
            std::vector<std::string> names = ownNames(o);
            std::erase_if(names, [&](const std::string& key) {
                return std::find(watch.read[i].begin(), watch.read[i].end(), key) != watch.read[i].end();
            });
            if (!names.empty()) found.push_back({name, watch.paths[i], std::move(names), watch.read[i]});
        }
    }
    if (found.empty()) return;
    std::shared_ptr<const UnreadOptionHandler> handler;
    {
        std::lock_guard lock(g_mu);
        handler = g_handler;
        std::erase_if(found, [](const UnreadOptions& u) {
            std::string what = u.function + "\n" + u.path;
            for (const std::string& key : u.unread) what += "\n" + key;
            return !told().insert(std::move(what)).second;
        });
    }
    if (handler && *handler)
        for (const UnreadOptions& u : found) (*handler)(u);
}
}  // namespace

Value callWatched(FastNativeFn fn, void* data, const std::string& name, Value self, std::span<const Value> args) {
    ShadowStackFrame frame;
    Rooted<Value> result{Value::fromUndefined()};
    watched(name, args, [&] { result.set(fn(data, self, args)); });
    return result.get();
}

bool watchesBound(BoundCalls& calls, std::span<const Value> args) {
    if (!g_watchOptions.load(std::memory_order_relaxed) || !holdsPlainObject(args)) return false;
    calls.watched.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void callBoundWatched(const char* name, std::span<const Value> args, void (*call)(void*), void* data) {
    watched(name ? name : "", args, [&] { call(data); });
}

}  // namespace detail

void setUnreadOptionHandler(UnreadOptionHandler handler) {
    const bool any = static_cast<bool>(handler);
    std::lock_guard lock(detail::g_mu);
    detail::g_handler = any ? std::make_shared<const UnreadOptionHandler>(std::move(handler)) : nullptr;
    detail::g_watchOptions.store(any, std::memory_order_relaxed);
}

namespace {
std::atomic<NewHostPropertyHandler> g_newProperty{nullptr};

void newProperty(Rooted<Value>& object, Rooted<Value>& key) {
    if (!isString(key.get())) return;
    if (const auto handler = g_newProperty.load(std::memory_order_relaxed)) handler(object.get(), toUtf8(key.get()));
}
}  // namespace

void setNewHostPropertyHandler(NewHostPropertyHandler handler) {
    g_newProperty.store(handler, std::memory_order_relaxed);
    runtime::g_hostPropertyWatch.store(handler ? &newProperty : nullptr, std::memory_order_relaxed);
}

void noteOptionsTaken(Value obj) {
    for (detail::OptionWatch* w = detail::t_optionWatch; w; w = w->outer)
        if (const int i = w->find(obj); i >= 0) w->taken[i] = true;
}

}  // namespace bronze::embed

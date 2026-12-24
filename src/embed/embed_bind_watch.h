#pragma once

// The options a function bound with embed_bind.h was given and never looked
// at (embed_unread_options.h): the thunks' half. A thunk whose function takes
// a Value runs the call through watchBound; for any other it is the call.

#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>

#include "embed/embed.h"

namespace bronze::embed::detail {

/// Of one bound function: the name scripts know it by, and its calls watched.
struct BoundCalls {
    std::atomic<const char*> name{nullptr};
    std::atomic<uint16_t> watched{0};
};
template <auto Fn>
inline BoundCalls g_boundCalls;

/// Names a function bound; the name is one that stays.
template <auto Fn>
void nameBound(const char* name) {
    g_boundCalls<Fn>.name.store(name, std::memory_order_relaxed);
}

/// Whether this call is to be watched: handlers are set, and `args` holds a
/// plain object. Counts it if so.
BRONZE_EMBED_API bool watchesBound(BoundCalls& calls, std::span<const Value> args);
BRONZE_EMBED_API void callBoundWatched(const char* name, std::span<const Value> args, void (*call)(void*),
                                       void* data);

template <typename T>
inline constexpr bool kIsValueArg = std::is_same_v<std::remove_cvref_t<T>, Value> ||
                                    std::is_same_v<std::remove_cvref_t<T>, std::optional<Value>>;
template <typename Params>
inline constexpr bool kTakesValue = false;
template <typename... Args>
inline constexpr bool kTakesValue<std::tuple<Args...>> = (kIsValueArg<Args> || ...);

/// `call()`, which returns a word or nothing. The word is in this frame while
/// what was found is told, and the frame is read by the collector.
template <auto Fn, typename Call>
auto watchBound(std::span<const Value> args, Call&& call) -> decltype(call()) {
    using R = decltype(call());
    BoundCalls& calls = g_boundCalls<Fn>;
    if (calls.watched.load(std::memory_order_relaxed) >= 64 || !watchesBound(calls, args)) [[likely]]
        return call();
    const char* name = calls.name.load(std::memory_order_relaxed);
    using Bare = std::remove_reference_t<Call>;
    if constexpr (std::is_void_v<R>) {
        callBoundWatched(name, args, [](void* p) { (*static_cast<Bare*>(p))(); }, &call);
    } else {
        struct State {
            Bare* call;
            R result;
        } state{&call, R{}};
        callBoundWatched(name, args, [](void* p) {
            auto* s = static_cast<State*>(p);
            s->result = (*s->call)();
        }, &state);
        return state.result;
    }
}

}  // namespace bronze::embed::detail

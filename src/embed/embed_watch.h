#pragma once

// embed_unread_options.h's half in the host function trampoline and in
// getProperty.

#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "embed/embed.h"

namespace bronze::embed::detail {

inline constexpr uint16_t kWatchedCalls = 64;

extern std::atomic<bool> g_watchOptions;

struct OptionWatch;
extern thread_local OptionWatch* t_optionWatch;

/// `args` holds an object with options in it, perhaps.
bool holdsPlainObject(std::span<const Value> args);

Value callWatched(FastNativeFn fn, void* data, const std::string& name, Value self, std::span<const Value> args);

void noteOptionRead(Value obj, std::string_view key, Value value);
void noteOptionElement(Value array, Value value);

}  // namespace bronze::embed::detail

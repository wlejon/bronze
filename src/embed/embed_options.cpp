#include "embed/embed_options.h"

#include <algorithm>

#include "embed/embed_unread_options.h"

#include "runtime/heap.h"
#include "runtime/key_list.h"
#include "runtime/object.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"

namespace bronze::embed {

using namespace bronze::runtime;

std::optional<std::string> firstKeyNotIn(Value obj, std::span<const std::string_view> known) {
    if (!obj.isObject() || obj.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return std::nullopt;
    const auto* o = obj.asObject<ObjectHeader>();
    // An object with internal slots is a class's own (a Date, a host handle).
    if (!o->isBarePlain()) return std::nullopt;
    auto unknown = [&](const StringHeader* key) -> std::optional<std::string> {
        std::string name = rtUtf8Chars(key);
        if (std::find(known.begin(), known.end(), name) != known.end()) return std::nullopt;
        return name;
    };
    if (const auto* keys = rtShapeEnumerableStringKeys(o->shape)) {
        for (const StringHeader* key : *keys) {
            if (auto name = unknown(key)) return name;
        }
        return std::nullopt;
    }
    const StringKeyList keys = rtOwnStringKeysOrdered(o);
    for (const StringHeader* key : keys) {
        if (auto name = unknown(key)) return name;
    }
    return std::nullopt;
}

void requireKnownKeys(Value obj, std::string_view fn, std::span<const std::string_view> known) {
    noteOptionsTaken(obj);   // looked at here, so not again (embed_unread_options.h)
    const auto key = firstKeyNotIn(obj, known);
    if (!key) return;
    std::string msg = std::string(fn) + ": no option '" + *key + "'";
    const char* sep = " (it takes ";
    for (std::string_view k : known) {
        msg += sep;
        msg += k;
        sep = ", ";
    }
    if (!known.empty()) msg += ")";
    throwTypeError(msg);
}

}  // namespace bronze::embed

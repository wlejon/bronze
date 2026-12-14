#include "opt/core/shape_key.h"

#include <algorithm>
#include <cstdint>
#include <string>

#include "abi/bronze_abi_layout.h"

namespace bronze::opt {

namespace {

bool allDigits(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

}  // namespace

std::optional<ShapeName> parseShapeName(std::string_view name) {
    const size_t open = name.find('{');
    if (open == std::string_view::npos || name.size() < open + 2 || name.back() != '}') return std::nullopt;
    const std::string_view head = name.substr(0, open);
    const std::string_view body = name.substr(open + 1, name.size() - open - 2);
    // One brace pair: anything else is a key or a prototype name with a
    // brace in it, which can print like a different key list.
    if (body.find('{') != std::string_view::npos || body.find('}') != std::string_view::npos) {
        return std::nullopt;
    }
    if (head.find('}') != std::string_view::npos) return std::nullopt;

    ShapeName out;
    out.inlineSlots = BRONZE_ABI_OBJ_INLINE_SLOTS;
    std::string_view proto = head;
    // `#N` is the capacity only when only digits follow the last `#`: a
    // constructor named `a#b` keeps its `#`.
    if (const size_t hash = head.rfind('#'); hash != std::string_view::npos && allDigits(head.substr(hash + 1))) {
        const std::string_view digits = head.substr(hash + 1);
        if (digits.size() > 3) return std::nullopt;
        uint32_t n = 0;
        for (char c : digits) n = n * 10 + static_cast<uint32_t>(c - '0');
        if (n > BRONZE_ABI_OBJ_OVERFLOW_SLOT) return std::nullopt;
        out.inlineSlots = n;
        proto = head.substr(0, hash);
    }
    out.prototype = std::string(proto);
    // Only bare roots over `null` (`null#0`, e.g. non-extends classes and
    // arrays) have a unique prototype name; `Function#0` collides across all
    // base classes because `protoName` maps every Function to `"Function"`.
    if (out.inlineSlots == 0 && out.prototype != "null") return std::nullopt;

    if (body == "dict" || body.compare(0, 5, "dict:") == 0) return std::nullopt;
    if (body.empty()) return out;  // `{}`: a shape with no own keys
    for (size_t at = 0; at <= body.size();) {
        const size_t comma = std::min(body.find(',', at), body.size());
        std::string_view key = body.substr(at, comma - at);
        const bool isAccessor = !key.empty() && key.front() == '&';
        if (isAccessor) key.remove_prefix(1);
        const bool readOnly = !isAccessor && !key.empty() && key.front() == '!';
        if (readOnly) key.remove_prefix(1);
        // A double slot is always a writable data property's.
        const bool number = !isAccessor && !readOnly && !key.empty() && key.front() == '%';
        if (number) key.remove_prefix(1);
        if (key.empty() || key == "@@symbol") return std::nullopt;
        out.keys.emplace_back(key);
        out.accessor.push_back(isAccessor);
        out.readOnly.push_back(readOnly);
        out.number.push_back(number);
        at = comma + 1;
    }
    return out;
}

std::string shapeNameWithKeys(const ShapeName& shape, size_t keyCount) {
    std::string name = shape.prototype;
    if (shape.inlineSlots != BRONZE_ABI_OBJ_INLINE_SLOTS) name += "#" + std::to_string(shape.inlineSlots);
    name += "{";
    for (size_t k = 0; k < keyCount && k < shape.keys.size(); ++k) {
        if (k != 0) name += ",";
        if (shape.accessor[k]) name += "&";
        else if (shape.readOnly[k]) name += "!";
        else if (shape.number[k]) name += "%";
        name += shape.keys[k];
    }
    name += "}";
    return name;
}

std::optional<int32_t> ownSlot(const ShapeName& shape, std::string_view key) {
    // On a bare FunctionHeader shape (#0), `prototype` lives in the header and
    // is handled ahead of own statics (`rt_prop_function.cpp`).
    if (shape.inlineSlots == 0 && key == "prototype") return std::nullopt;
    std::optional<uint32_t> slotFound;
    uint32_t next = 0;
    for (size_t k = 0; k < shape.keys.size(); ++k) {
        const uint32_t width = shape.accessor[k] ? 2u : 1u;
        const uint32_t slot = (next < BRONZE_ABI_OBJ_OVERFLOW_SLOT && next + width > shape.inlineSlots)
                                  ? BRONZE_ABI_OBJ_OVERFLOW_SLOT
                                  : next;
        next = slot + width;
        if (shape.keys[k] != key) continue;
        if (shape.accessor[k]) return std::nullopt;
        if (slotFound) return std::nullopt;  // twice: the name is ambiguous
        slotFound = slot;
    }
    if (!slotFound || *slotFound > static_cast<uint32_t>(INT32_MAX)) return std::nullopt;
    return static_cast<int32_t>(*slotFound);
}

std::optional<int32_t> writableSlot(const ShapeName& shape, std::string_view key) {
    const std::optional<int32_t> slot = ownSlot(shape, key);
    if (!slot) return std::nullopt;
    for (size_t k = 0; k < shape.keys.size(); ++k) {
        if (shape.keys[k] == key && shape.readOnly[k]) return std::nullopt;
    }
    return slot;
}

bool numberSlot(const ShapeName& shape, std::string_view key) {
    if (!ownSlot(shape, key)) return false;
    for (size_t k = 0; k < shape.keys.size(); ++k) {
        if (shape.keys[k] == key) return shape.number[k];
    }
    return false;
}

bool isNamedKey(std::string_view key) {
    if (key.empty()) return false;
    if (!allDigits(key)) return true;
    // A canonical array index has no leading zero (except "0" itself) and is
    // below 2^32 - 1.
    if (key.size() > 1 && key.front() == '0') return true;
    if (key.size() > 10) return true;
    uint64_t v = 0;
    for (char c : key) v = v * 10 + static_cast<uint64_t>(c - '0');
    return v >= 4294967295ull;
}

}  // namespace bronze::opt

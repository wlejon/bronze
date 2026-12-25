// The shape cells (shape_cells.h).

#include "runtime/shape_cells.h"

#include "abi/bronze_abi.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/shape_naming.h"
#include "runtime/string.h"

#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bronze::runtime {

namespace {

// A name parsed: `<prototype>[#N]{k1,...,kn}`. A key holding `,` or `{` does
// not parse back; such a cell is found only by a new shape's full name.
struct ParsedName {
    std::string proto;
    uint32_t inlineSlots = Shape::kDefaultInlineSlots;
    std::vector<std::string> keys;
    bool dict = false;
};

// A cell waiting for its shape.
struct PendingCell {
    uint64_t* cell;
    std::string key;
    uint64_t epoch;
    ParsedName parsed;
    bool parsedValid = false;
};

struct Registry {
    std::vector<PendingCell> pending;
    size_t tombstones = 0;
    // Pending cells by the last key of their name (`` for none) and by
    // prototype name: rebuilt when tombstones accumulate or an entry drops.
    std::unordered_map<std::string, std::vector<size_t>> byLastKey;
    std::unordered_map<std::string, std::vector<size_t>> byProto;
    std::unordered_set<const Shape*> notedRoots;
};

thread_local Registry t_cells;

bool parseName(std::string_view name, ParsedName& out) {
    const size_t brace = name.find('{');
    if (brace == std::string_view::npos || name.empty() || name.back() != '}') return false;
    std::string_view head = name.substr(0, brace);
    const std::string_view body = name.substr(brace + 1, name.size() - brace - 2);
    if (const size_t hash = head.rfind('#'); hash != std::string_view::npos) {
        uint32_t n = 0;
        for (char c : head.substr(hash + 1)) {
            if (c < '0' || c > '9') return false;
            n = n * 10 + static_cast<uint32_t>(c - '0');
        }
        out.inlineSlots = n;
        head = head.substr(0, hash);
    }
    out.proto = std::string(head);
    if (body == "dict") {
        out.dict = true;
        return true;
    }
    size_t at = 0;
    while (at < body.size()) {
        const size_t comma = std::min(body.find(',', at), body.size());
        out.keys.emplace_back(body.substr(at, comma - at));
        at = comma + 1;
    }
    return true;
}

void reindex(Registry& r) {
    r.tombstones = 0;
    r.byLastKey.clear();
    r.byProto.clear();
    for (size_t i = 0; i < r.pending.size(); ++i) {
        const PendingCell& p = r.pending[i];
        const std::string& last =
            (p.parsedValid && !p.parsed.keys.empty()) ? p.parsed.keys.back() : std::string();
        r.byLastKey[last].push_back(i);
        if (p.parsedValid && !p.parsed.dict && !p.parsed.keys.empty()) {
            r.byProto[p.parsed.proto].push_back(i);
        }
    }
}

void compactAndReindex(Registry& r) {
    std::erase_if(r.pending, [](const PendingCell& p) { return p.cell == nullptr; });
    reindex(r);
}

// Whether a slot load and store may touch every property of an object at
// `shape` directly (shape_cells.h).
bool eligible(const Shape* shape) {
    if (shape == nullptr || shape->isDictionary() || shape->used_as_prototype || shape->uncacheable ||
        shape->has_symbol_keys || shape->object_slots != 0) {
        return false;
    }
    // Over Object.prototype only the literal roots' trees: a builtin's own
    // root over it (Math's, JSON's, an iterator result's) names its shapes
    // `Object{...}` too, and the cell is for the objects a program makes.
    const Shape* root = shape->root;
    if (root != nullptr && !rtIsPlainObjectRoot(root) &&
        root->prototypeValue().rawBits() == rtObjectPrototypeIfBuilt().rawBits()) {
        return false;
    }
    // A read-only data property is one slot like any other: its name spells
    // it `!k` (type_feedback.cpp shapeText), and compiled code stores only
    // into the keys its name spells writable. An accessor is spelled `&k` (two
    // slots wide). A double slot is spelled `%k`, and compiled code reads a
    // Number there and stores only a Number.
    for (const Shape* n = shape; n != nullptr && n->parent != nullptr; n = n->parent) {
        if (n->repr == SlotRepr::Object || !n->key.isString()) return false;
        if (!n->accessor) {
            const StringHeader* ks = n->key.string();
            if (ks->getLength() > 0 && ks->charAt(0) == '&') return false;
        }
    }
    return true;
}

// Whether a transition adds the key a name spells: `&k` when it is an
// accessor, `!k` when it is not writable, `%k` when its slot is a double one,
// `k` for a boxed writable one.
bool keyIs(const ShapeTransition& t, const std::string& spelled) {
    const StringHeader* s = t.key.string();
    if (s == nullptr) return false;
    const char mark = t.accessor ? '&' : !t.writable ? '!' : t.repr == SlotRepr::Double ? '%' : '\0';
    std::string_view key = spelled;
    if (mark != '\0') {
        if (key.empty() || key.front() != mark) return false;
        key.remove_prefix(1);
    }
    // No character takes less than a byte, so a longer key cannot be it: most
    // of the edges asked about end here, without a string made of them.
    if (s->getLength() > key.size()) return false;
    return rtUtf8Chars(s) == key;
}

// The eligible shape under `root` whose keys are `keys[at..]` added in order
// below `from`, or null.
const Shape* descend(const Shape* from, const std::vector<std::string>& keys, size_t at) {
    if (at == keys.size()) return eligible(from) ? from : nullptr;
    for (const ShapeTransition& t : from->transitions) {
        if (t.repr == SlotRepr::Object || !keyIs(t, keys[at])) continue;
        if (const Shape* found = descend(t.next_shape, keys, at + 1)) return found;
    }
    return nullptr;
}

void fill(uint64_t* cell, const Shape* shape) {
    *cell = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shape));
}

}  // namespace

bool rtShapeCellEligible(const Shape* shape) { return eligible(shape); }

void rtShapeCellsNoteShape(const Shape* shape) {
    Registry& r = t_cells;
    if (r.pending.empty() || shape == nullptr || !eligible(shape)) return;
    // A root is noted when it is made, which for a class's instances is
    // before its prototype has the `constructor` its name is read from; its
    // first child asks again for it.
    if (shape->parent != nullptr && shape->root != nullptr && shape->root != shape) {
        if (r.notedRoots.insert(shape->root).second) {
            rtShapeCellsNoteShape(shape->root);
            if (r.pending.empty()) return;
        }
    }
    std::string last;
    if (shape->parent != nullptr) {
        const StringHeader* s = shape->key.string();
        if (s == nullptr) return;
        // Spelled as the name spells it (type_feedback.cpp shapeText).
        last = (shape->accessor ? "&" : !shape->writable ? "!" : shape->repr == SlotRepr::Double ? "%" : "") +
               rtUtf8Chars(s);
    }
    const auto it = r.byLastKey.find(last);
    if (it == r.byLastKey.end() || it->second.empty()) return;
    uint32_t depth = 0;
    for (const Shape* n = shape; n->parent != nullptr; n = n->parent) ++depth;
    bool candidate = false;
    for (size_t idx : it->second) {
        const PendingCell& p = r.pending[idx];
        if (p.cell == nullptr) continue;
        if (!p.parsedValid ||
            (p.parsed.inlineSlots == shape->inline_slots && p.parsed.keys.size() == depth)) {
            candidate = true;
            break;
        }
    }
    if (!candidate) return;
    std::unordered_map<const Shape*, std::string> protoNames;
    const std::string name = typeFeedbackShapeName(shape, protoNames);
    std::vector<size_t>& indices = it->second;
    bool filled = false;
    for (size_t j = 0; j < indices.size();) {
        PendingCell& p = r.pending[indices[j]];
        if (p.cell == nullptr) {
            indices[j] = indices.back();
            indices.pop_back();
            continue;
        }
        if (p.key == name) {
            fill(p.cell, shape);
            p.cell = nullptr;
            ++r.tombstones;
            indices[j] = indices.back();
            indices.pop_back();
            filled = true;
            continue;
        }
        ++j;
    }
    if (!filled) return;
    if (r.tombstones >= 256 && r.tombstones * 2 >= r.pending.size()) compactAndReindex(r);
}

void rtShapeCellsWarmPendingChildren(Shape* root) {
    Registry& r = t_cells;
    if (root == nullptr || root->parent != nullptr || r.pending.empty() || !eligible(root)) return;

    std::unordered_map<const Shape*, std::string> protoNames;
    const std::string rootName = typeFeedbackShapeName(root, protoNames);
    ParsedName rootParsed;
    if (!parseName(rootName, rootParsed) || rootParsed.dict || !rootParsed.keys.empty()) return;

    std::vector<ParsedName> targets;
    if (const auto pit = r.byProto.find(rootParsed.proto); pit != r.byProto.end()) {
        targets.reserve(pit->second.size());
        for (size_t idx : pit->second) {
            const PendingCell& p = r.pending[idx];
            if (p.cell != nullptr && p.parsedValid && !p.parsed.dict && !p.parsed.keys.empty() &&
                p.parsed.inlineSlots == rootParsed.inlineSlots) {
                targets.push_back(p.parsed);
            }
        }
    }
    if (targets.empty()) return;

    std::unordered_map<std::string_view, StringHeader*> keyCache;
    for (const ParsedName& target : targets) {
        Shape* cur = root;
        for (const std::string& spelled : target.keys) {
            if (spelled.empty() || spelled[0] == '!' || spelled[0] == '&') {
                cur = nullptr;
                break;
            }
            const SlotRepr desired = spelled[0] == '%' ? SlotRepr::Double : SlotRepr::Boxed;
            const std::string_view rawKey =
                spelled[0] == '%' ? std::string_view(spelled).substr(1) : std::string_view(spelled);
            const uint32_t nextSlot = cur->nextSlotIndex(1);
            if (rawKey.empty() || nextSlot >= cur->inline_slots || nextSlot >= Shape::kOverflowSlot) {
                cur = nullptr;
                break;
            }
            Shape* next = nullptr;
            for (const ShapeTransition& t : cur->transitions) {
                if (t.accessor || !t.enumerable || !t.writable || !t.configurable || t.repr != desired ||
                    !t.key.isString()) {
                    continue;
                }
                if (rtUtf8Chars(t.key.string()) == rawKey) {
                    next = t.next_shape;
                    break;
                }
            }
            if (next != nullptr && !next->isDictionary()) {
                cur = next;
                continue;
            }
            auto [kit, inserted] = keyCache.emplace(rawKey, nullptr);
            if (inserted) {
                kit->second = StringHeader::adoptIntoArena(
                    rtArena(), StringHeader::createFromUTF8InArena(rtArena(), rawKey));
            }
            StringHeader* arenaKey = kit->second;
            const PropertyKey pk = PropertyKey::forString(arenaKey);
            PropertyInfo existing;
            if (cur->lookupProperty(pk, existing)) {
                if (existing.accessor || !existing.enumerable || !existing.writable ||
                    !existing.configurable || cur->slotIsObject(existing.slot) ||
                    cur->slotIsDouble(existing.slot) != (desired == SlotRepr::Double)) {
                    cur = nullptr;
                    break;
                }
            }
            uint32_t outSlot = 0;
            cur = cur->addPropertyKey(rtArena(), pk, outSlot, true, false, true, true, desired);
            if (cur == nullptr || cur->isDictionary()) {
                cur = nullptr;
                break;
            }
        }
        if (cur != nullptr) rtShapeCellsNoteShape(cur);
    }
}

void rtShapeCellsDropWithin(const void* begin, size_t size) {
    Registry& r = t_cells;
    if (r.pending.empty() || begin == nullptr || size == 0) return;
    const auto lo = reinterpret_cast<uintptr_t>(begin);
    const uintptr_t hi = lo + size;
    const size_t before = r.pending.size();
    std::erase_if(r.pending, [lo, hi](const PendingCell& p) {
        const auto a = reinterpret_cast<uintptr_t>(p.cell);
        return a >= lo && a < hi;
    });
    if (r.pending.size() != before) reindex(r);
}

void rtShapeCellsDropEpoch(uint64_t epoch) {
    Registry& r = t_cells;
    if (r.pending.empty()) return;
    const size_t before = r.pending.size();
    std::erase_if(r.pending, [epoch](const PendingCell& p) { return p.epoch == epoch; });
    if (r.pending.size() != before) reindex(r);
}

}  // namespace bronze::runtime

using namespace bronze;
using namespace bronze::runtime;

// `keys`: `count` names, each a u32 byte length and its bytes
// (il2mir::kShapeCellKeysSymbol); `cells`: `count` words, this thread's.
extern "C" void bronze_register_shape_cells(uint64_t* cells, const uint8_t* keys, uint32_t count) {
    if (cells == nullptr || keys == nullptr || count == 0) return;
    std::vector<std::string> names;
    names.reserve(count);
    const uint8_t* at = keys;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t len = 0;
        std::memcpy(&len, at, sizeof len);
        at += sizeof len;
        names.emplace_back(reinterpret_cast<const char*>(at), len);
        at += len;
    }

    // The shapes that exist now: down each root's transition tree along the
    // name's keys, from the roots whose prototype has the name's prototype
    // part.
    std::vector<ParsedName> parsed(count);
    std::vector<bool> open(count, false);
    bool any = false;
    for (uint32_t i = 0; i < count; ++i) {
        cells[i] = 0;
        open[i] = parseName(names[i], parsed[i]) && !parsed[i].dict;
        any = any || open[i];
    }
    if (any) {
        std::unordered_map<const Shape*, std::string> protoNames;
        rtForEachRootShape([&](Shape* root) {
            if (root->uncacheable || root->used_as_prototype) return;
            std::string rootName;
            bool named = false;
            for (uint32_t i = 0; i < count; ++i) {
                if (!open[i] || cells[i] != 0 || root->inline_slots != parsed[i].inlineSlots) continue;
                // The keys first: a thread has tens of thousands of roots (a
                // thousand and more for each realm), nearly all without such a
                // shape, and a prototype's name takes a walk and a string.
                const Shape* found = descend(root, parsed[i].keys, 0);
                if (found == nullptr) continue;
                if (!named) {
                    // The root's own name, `<prototype>[#N]{}`, less its braces.
                    rootName = typeFeedbackShapeName(root, protoNames);
                    rootName.resize(rootName.rfind('{'));
                    if (const size_t hash = rootName.rfind('#'); hash != std::string::npos &&
                                                                 root->inline_slots != Shape::kDefaultInlineSlots) {
                        rootName.resize(hash);
                    }
                    named = true;
                }
                if (rootName == parsed[i].proto) fill(&cells[i], found);
            }
        });
    }

    // The rest wait for their shape.
    Registry& r = t_cells;
    const uint64_t epoch = rtCurrentModuleEpoch();
    for (uint32_t i = 0; i < count; ++i) {
        if (cells[i] == 0) {
            r.pending.push_back({&cells[i], std::move(names[i]), epoch, std::move(parsed[i]), open[i]});
        }
    }
    r.notedRoots.clear();
    reindex(r);
}

// What holds each reference of a heap snapshot (embed_heap_names.h).

#include "embed/embed_heap_names.h"

#include <algorithm>
#include <optional>
#include <string>

#include "runtime/array.h"
#include "runtime/dictionary.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/heap_trace.h"
#include "runtime/map.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/shape.h"

namespace bronze::embed {

namespace {

constexpr int kMaxShapeWalk = 4096;
constexpr size_t kMaxNameBytes = 200;  // a long string can be a Map's key

std::optional<Value> slotOf(const ObjectHeader* o, uint32_t slot) {
    if (slot < ObjectHeader::kOverflowSlot) {
        if (slot >= o->shape->inline_slots) return std::nullopt;
    } else if (slot - ObjectHeader::kOverflowSlot >= o->overflowCapacity()) {
        return std::nullopt;
    }
    return o->rawSlot(slot);
}

class Namer {
public:
    Namer(HeapSnapshot& snapshot, const std::unordered_map<uintptr_t, uint32_t>& nodeAt, const HeapEdgePlaces& edgeAt)
        : s_(snapshot), nodeAt_(nodeAt), edgeAt_(edgeAt) {}

    void object(uint32_t id) {
        const HeapSnapshotNode& n = s_.nodes[id];
        if (n.addr == 0) return;
        const auto addr = static_cast<uintptr_t>(n.addr);
        // brass's own objects have no bronze header to read.
        if (!gc_detail::isBronzeLayout(brass::gc::header_of(addr)->layout)) return;
        const auto* h = reinterpret_cast<const HeapObjectHeader*>(addr);
        if (h->tag != static_cast<uint16_t>(Tag::Object)) return;
        if (h->flags == HeapKind::Env) return environment(id, h);
        if (h->flags == HeapKind::Array) array(id, reinterpret_cast<const ArrayHeader*>(h));
        if (h->flags == HeapKind::Function) function(id, reinterpret_cast<const FunctionHeader*>(h));
        if (HeapKind::holdsNamedProperties(h->flags)) properties(id, reinterpret_cast<const ObjectHeader*>(h));
        const Value self = Value::fromObject(const_cast<HeapObjectHeader*>(h));
        const bool set = runtime::rtIsSetKind(self);
        if (set || runtime::rtIsMapKind(self)) collection(id, reinterpret_cast<const MapHeader*>(h), set);
    }

private:
    uint32_t nodeOf(Value v) const {
        if (!v.isPointer()) return UINT32_MAX;
        const auto it = nodeAt_.find(static_cast<uintptr_t>(v.payload()));
        return it == nodeAt_.end() ? UINT32_MAX : it->second;
    }

    // The first thing said of a reference stands: an object can hold another twice.
    void say(uint32_t from, Value to, HeapVia via, uint32_t at = 0) {
        const uint32_t dst = nodeOf(to);
        if (from == UINT32_MAX || dst == UINT32_MAX) return;
        const auto it = edgeAt_.find(heapEdgeKey(from, dst));
        if (it == edgeAt_.end()) return;
        HeapSnapshotEdge& e = s_.edges[it->second];
        if (e.via != HeapVia::Unknown) return;
        e.via = via;
        e.at = at;
    }

    uint32_t name(const StringHeader* text) {
        const auto [it, added] = nameAt_.emplace(text, static_cast<uint32_t>(s_.names.size()));
        if (added) {
            std::string chars = runtime::rtUtf8Chars(text);
            if (chars.size() > kMaxNameBytes) {
                size_t end = kMaxNameBytes;
                while (end > 0 && (static_cast<unsigned char>(chars[end]) & 0xC0) == 0x80) --end;
                chars.resize(end);
            }
            s_.names.push_back(std::move(chars));
        }
        return it->second;
    }

    void property(uint32_t id, const ObjectHeader* o, PropertyKey key, uint32_t slot, bool accessor) {
        const uint32_t from = slot < ObjectHeader::kOverflowSlot ? id : nodeOf(o->overflow);
        // An accessor's getter and setter are in two slots.
        for (uint32_t i = 0; i < (accessor ? 2u : 1u); ++i) {
            const std::optional<Value> v = slotOf(o, slot + i);
            if (!v || !v->isPointer()) continue;
            if (key.isString()) say(from, *v, HeapVia::Property, name(key.string()));
            else say(from, *v, HeapVia::Symbol);
        }
    }

    void properties(uint32_t id, const ObjectHeader* o) {
        if (!o->shape) return;
        if (o->shape->dict) {
            for (const DictEntry& e : o->shape->dict->entries) {
                if (e.live()) property(id, o, e.key, e.slot, e.accessor);
            }
        } else {
            int steps = 0;
            for (const Shape* s = o->shape; s && steps < kMaxShapeWalk; s = s->parent, ++steps) {
                if (s->key.valid()) property(id, o, s->key, s->slot_index, s->accessor);
            }
        }
        if (o->shape->root) say(id, o->shape->root->prototype, HeapVia::Prototype);
        say(id, o->overflow, HeapVia::Storage);
    }

    void array(uint32_t id, const ArrayHeader* a) {
        if (!a->elements.isPointer()) return;
        say(id, a->elements, HeapVia::Storage);
        const auto* block = reinterpret_cast<const HeapObjectHeader*>(static_cast<uintptr_t>(a->elements.payload()));
        if (block->flags != HeapKind::ValueBlock) return;
        const uint32_t from = nodeOf(a->elements);
        const uint32_t room = static_cast<uint32_t>((block->size - sizeof(HeapObjectHeader)) / sizeof(Value));
        const Value* values = block->payload<Value>();
        for (uint32_t i = 0; i < a->length && a->head_offset + i < room; ++i) {
            say(from, values[a->head_offset + i], HeapVia::Element, i);
        }
    }

    void function(uint32_t id, const FunctionHeader* fn) {
        say(id, fn->prototype, HeapVia::Property, prototypeName());
        say(id, fn->parent, HeapVia::Prototype);
        say(id, fn->env_record, HeapVia::Storage);
    }

    void environment(uint32_t id, const HeapObjectHeader* h) {
        const size_t count = (h->size - sizeof(HeapObjectHeader)) / sizeof(Value);
        const Value* values = h->payload<Value>();
        for (size_t i = 0; i < count; ++i) say(id, values[i], HeapVia::Captured);
    }

    void collection(uint32_t id, const MapHeader* m, bool set) {
        say(id, m->entries, HeapVia::Storage);
        say(id, m->index, HeapVia::Storage);
        if (!m->entries.isPointer()) return;
        const uint32_t from = nodeOf(m->entries);
        for (uint32_t i = 0; i < m->used(); ++i) {
            if (!m->liveAt(i)) continue;
            const Value key = m->keyAt(i);
            if (set) {
                say(from, key, HeapVia::Member);
                continue;
            }
            const Value value = m->valueAt(i);
            if (key.isString()) say(from, value, HeapVia::MapValue, name(key.asString<StringHeader>()));
            else say(from, value, HeapVia::MapValue, UINT32_MAX);
            say(from, key, HeapVia::MapKey);
        }
    }

    uint32_t prototypeName() {
        if (prototype_ == UINT32_MAX) {
            prototype_ = static_cast<uint32_t>(s_.names.size());
            s_.names.emplace_back("prototype");
        }
        return prototype_;
    }

    HeapSnapshot& s_;
    const std::unordered_map<uintptr_t, uint32_t>& nodeAt_;
    const HeapEdgePlaces& edgeAt_;
    std::unordered_map<const StringHeader*, uint32_t> nameAt_;
    uint32_t prototype_ = UINT32_MAX;
};

bool isWord(const std::string& name) {
    return !name.empty() && !(name[0] >= '0' && name[0] <= '9') && std::all_of(name.begin(), name.end(), [](char c) {
        return c == '_' || c == '$' || c == '#' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
               (c >= 'A' && c <= 'Z') || static_cast<unsigned char>(c) >= 0x80;
    });
}

}  // namespace

void nameHeapReferences(HeapSnapshot& snapshot, const std::unordered_map<uintptr_t, uint32_t>& nodeAt,
                        const HeapEdgePlaces& edgeAt) {
    Namer namer(snapshot, nodeAt, edgeAt);
    for (uint32_t i = 0; i < snapshot.nodes.size(); ++i) namer.object(i);
}

std::string heapReferenceText(const HeapSnapshot& snapshot, const HeapSnapshotEdge& e) {
    switch (e.via) {
    case HeapVia::Property: {
        const std::string& name = snapshot.names[e.at];
        return isWord(name) ? "." + name : "[\"" + name + "\"]";
    }
    case HeapVia::Symbol: return "[symbol]";
    case HeapVia::Element: return "[" + std::to_string(e.at) + "]";
    case HeapVia::MapValue: return e.at == UINT32_MAX ? ".get(...)" : ".get(\"" + snapshot.names[e.at] + "\")";
    case HeapVia::MapKey: return "a key of it";
    case HeapVia::Member: return "a member of it";
    case HeapVia::Prototype: return "[[Prototype]]";
    case HeapVia::Unknown:
    case HeapVia::Captured:
    case HeapVia::Storage: break;
    }
    return {};
}

}  // namespace bronze::embed

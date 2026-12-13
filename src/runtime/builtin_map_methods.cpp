// The members of `Map.prototype` (ECMA-262 24.1.3) and `Set.prototype`
// (24.2.3): the bodies. The tables that name them and the constructors that
// build the receivers they read are builtin_map.cpp; the iterator objects
// three of them hand back are builtin_map_iterator.cpp.
//
// A Map and a Set share one table (map.h says why), so `has`, `delete`,
// `clear`, `forEach`, `values` and `entries` are one IMPLEMENTATION each,
// dispatching on the receiver's kind only where the two answer differently —
// a Set's `forEach` passes the element twice, its `values` reads the key
// column. They are still two FUNCTION OBJECTS each: `rtNativeFunction` interns
// by code pointer, so one body would have made `Map.prototype.has ===
// Set.prototype.has` true, and 24.1.3.7 step 2's RequireInternalSlot(M,
// [[MapData]]) is a brand check a Set must fail — `Map.prototype.has.call(
// aSet, x)` is a TypeError, not a lookup. So each shared implementation takes
// the brand its receiver must carry, and the Map and Set entry points below
// are one line each.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/builtin_map_internal.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/map.h"
#include "runtime/map_probe.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/tls_block.h"
#include "runtime/value.h"

namespace bronze::runtime {

bool rtRequireCollection(Value self, bool isSet, const char* method) {
    if (isSet ? rtIsSetKind(self) : rtIsMapKind(self)) return true;
    rtThrowTypeError("Method " + std::string(isSet ? "Set" : "Map") + ".prototype." + method +
                     " called on an incompatible receiver");
    return false;
}

namespace {

uint64_t collectionGet(uint64_t thisBits, uint32_t argc, const uint64_t* argv, bool isSet) {
    // The allocation-free prologue: a hit or a miss against a valid index runs
    // no allocation anywhere, so the rooted copy of the arguments below
    // defends nothing on this path. A stale or absent index — and every
    // receiver the brand check refuses — falls through to the full path and
    // its exact answers.
    if (argc >= 1) {
        Value selfV{Value(thisBits)};
        if (isSet ? rtIsSetKind(selfV) : rtIsMapKind(selfV)) {
            auto* map = selfV.asObject<MapHeader>();
            uint32_t slot;
            const Value* entries = nullptr;
            if (map_probe::probeEntry<false>(rtHeap(), map, Value(argv[0]), slot, entries)) {
                if (slot == UINT32_MAX) return Value::fromUndefined().rawBits();
                return entries[static_cast<size_t>(slot) * 2 + 1].rawBits();
            }
        }
    }
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), isSet, "get")) return Value::fromUndefined().rawBits();
    Rooted<Value> key{args[0]};
    const uint32_t slot = MapHeader::find(rtHeap(), self, key);
    if (slot == UINT32_MAX) return Value::fromUndefined().rawBits();
    return self.get().asObject<MapHeader>()->valueAt(slot).rawBits();
}

uint64_t collectionHas(uint64_t thisBits, uint32_t argc, const uint64_t* argv, bool isSet) {
    // As the `get` fast prologue: no allocation on a valid-index probe, so no
    // roots.
    if (argc >= 1) {
        Value selfV{Value(thisBits)};
        if (isSet ? rtIsSetKind(selfV) : rtIsMapKind(selfV)) {
            auto* map = selfV.asObject<MapHeader>();
            uint32_t slot;
            const Value* entries = nullptr;
            if (map_probe::probeEntry<false>(rtHeap(), map, Value(argv[0]), slot, entries)) {
                return Value::fromBool(slot != UINT32_MAX).rawBits();
            }
        }
    }
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), isSet, "has")) return Value::fromUndefined().rawBits();
    Rooted<Value> key{args[0]};
    return Value::fromBool(MapHeader::find(rtHeap(), self, key) != UINT32_MAX).rawBits();
}

uint64_t collectionDelete(uint64_t thisBits, uint32_t argc, const uint64_t* argv, bool isSet) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), isSet, "delete")) return Value::fromUndefined().rawBits();
    Rooted<Value> key{args[0]};
    return Value::fromBool(MapHeader::remove(rtHeap(), self, key)).rawBits();
}

uint64_t collectionClear(uint64_t thisBits, bool isSet) {
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), isSet, "clear")) return Value::fromUndefined().rawBits();
    MapHeader::clear(self);
    return Value::fromUndefined().rawBits();
}

uint64_t collectionForEach(uint64_t thisBits, uint32_t argc, const uint64_t* argv, bool isSet) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), isSet, "forEach")) {
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> cb{args[0]};
    if (!rtIsCallableValue(cb.get())) {
        return rtThrowTypeError(std::string(isSet ? "Set" : "Map") +
                                ".prototype.forEach needs a function argument")
            .rawBits();
    }
    Rooted<Value> thisArg{args[1]};
    // The bound is re-read every step: 24.1.3.5 visits entries added DURING
    // the walk, which is the one place a Map's iteration is not a snapshot.
    for (uint32_t at = 0; at < self.get().asObject<MapHeader>()->used(); ++at) {
        auto* map = self.get().asObject<MapHeader>();
        if (!map->liveAt(at)) continue;
        uint64_t block[3] = {(isSet ? map->keyAt(at) : map->valueAt(at)).rawBits(),
                             map->keyAt(at).rawBits(), self.get().rawBits()};
        bronze_dynamic_call(cb.get().rawBits(), thisArg.get().rawBits(), 3, block);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t collectionIterator(uint64_t thisBits, bool isSet, uint32_t kind, const char* method) {
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), isSet, method)) return Value::fromUndefined().rawBits();
    return rtMakeMapIterator(self, kind).rawBits();
}

}  // namespace

// ---- Map.prototype (24.1.3) ---------------------------------------------------

uint64_t rtMapGetBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return collectionGet(thisBits, argc, argv, /*isSet=*/false);
}

uint64_t rtMapSetBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    // Allocation-free fast path: updates an existing entry or appends to a
    // spare slot against a valid index without constructing Rooted handles.
    // Falls through only when the index is missing/stale, capacity is full,
    // or the receiver is invalid.
    bool triedFast = false;
    if (argc >= 2 && rtIsMapKind(Value(thisBits))) {
        auto* map = Value(thisBits).asObject<MapHeader>();
        const uint64_t normKey = argv[0] == 0x8000000000000000ULL ? 0ULL : argv[0];
        if (map_probe::setFast<false>(rtHeap(), map, Value(normKey), Value(argv[1]))) {
            return thisBits;
        }
        triedFast = true;
    }
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), false, "set")) return Value::fromUndefined().rawBits();
    Rooted<Value> key{args[0]};
    if (key.get().rawBits() == 0x8000000000000000ULL) key.set(Value::fromDouble(0.0));
    Rooted<Value> val{args[1]};
    if (triedFast) {
        MapHeader::setAfterFastMiss(rtHeap(), self, key, val);
    } else {
        MapHeader::set(rtHeap(), self, key, val);
    }
    return self.get().rawBits();  // 24.1.3.9 returns the map, so `.set` chains
}

uint64_t rtMapHasBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return collectionHas(thisBits, argc, argv, /*isSet=*/false);
}

uint64_t rtMapDeleteBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return collectionDelete(thisBits, argc, argv, /*isSet=*/false);
}

uint64_t rtMapClearBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return collectionClear(thisBits, /*isSet=*/false);
}

uint64_t rtMapForEachBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return collectionForEach(thisBits, argc, argv, /*isSet=*/false);
}

uint64_t rtMapKeysBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return collectionIterator(thisBits, /*isSet=*/false, MapIterKeys, "keys");
}

uint64_t rtMapValuesBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return collectionIterator(thisBits, /*isSet=*/false, MapIterValues, "values");
}

uint64_t rtMapEntriesBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return collectionIterator(thisBits, /*isSet=*/false, MapIterEntries, "entries");
}

// ---- Set.prototype (24.2.3) ---------------------------------------------------

uint64_t rtMapGetOrInsertBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), false, "getOrInsert")) {
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> key{args[0]};
    if (key.get().rawBits() == 0x8000000000000000ULL) key.set(Value::fromDouble(0.0));
    const uint32_t slot = MapHeader::find(rtHeap(), self, key);
    if (slot != UINT32_MAX) {
        return self.get().asObject<MapHeader>()->valueAt(slot).rawBits();
    }
    Rooted<Value> val{args[1]};
    MapHeader::set(rtHeap(), self, key, val);
    return val.get().rawBits();
}

uint64_t rtMapGetOrInsertComputedBody(uint64_t, uint64_t thisBits, uint32_t argc,
                                      const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), false, "getOrInsertComputed")) {
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> cb{args[1]};
    if (!rtIsCallableValue(cb.get())) {
        return rtThrowTypeError("Map.prototype.getOrInsertComputed callback is not a function")
            .rawBits();
    }
    Rooted<Value> key{args[0]};
    if (key.get().rawBits() == 0x8000000000000000ULL) key.set(Value::fromDouble(0.0));
    const uint32_t slot = MapHeader::find(rtHeap(), self, key);
    if (slot != UINT32_MAX) {
        return self.get().asObject<MapHeader>()->valueAt(slot).rawBits();
    }
    const uint64_t callArg[1] = {key.get().rawBits()};
    Rooted<Value> computed{Value(
        bronze_dynamic_call(cb.get().rawBits(), Value::fromUndefined().rawBits(), 1, callArg))};
    // Spec: set overwrites even if callback mutated the map for `key`, and returns `computed`.
    MapHeader::set(rtHeap(), self, key, computed);
    return computed.get().rawBits();
}

uint64_t rtSetAddBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    bool triedFast = false;
    if (argc >= 1 && rtIsSetKind(Value(thisBits))) {
        auto* map = Value(thisBits).asObject<MapHeader>();
        const uint64_t normKey = argv[0] == 0x8000000000000000ULL ? 0ULL : argv[0];
        const Value key(normKey);
        if (map_probe::setFast<false>(rtHeap(), map, key, key)) {
            return thisBits;
        }
        triedFast = true;
    }
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!rtRequireCollection(self.get(), true, "add")) return Value::fromUndefined().rawBits();
    Rooted<Value> key{args[0]};
    if (key.get().rawBits() == 0x8000000000000000ULL) key.set(Value::fromDouble(0.0));
    // 24.2.3.1: an element already present keeps its POSITION, which falls
    // out of MapHeader::set updating in place rather than re-inserting.
    if (triedFast) {
        MapHeader::setAfterFastMiss(rtHeap(), self, key, key);
    } else {
        MapHeader::set(rtHeap(), self, key, key);
    }
    return self.get().rawBits();
}

uint64_t rtSetHasBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return collectionHas(thisBits, argc, argv, /*isSet=*/true);
}

uint64_t rtSetDeleteBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return collectionDelete(thisBits, argc, argv, /*isSet=*/true);
}

uint64_t rtSetClearBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return collectionClear(thisBits, /*isSet=*/true);
}

uint64_t rtSetForEachBody(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return collectionForEach(thisBits, argc, argv, /*isSet=*/true);
}

// 24.2.3.11: `Set.prototype.keys` IS `Set.prototype.values`, one function
// object — so there is no keys body, and both names install this one.
uint64_t rtSetValuesBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return collectionIterator(thisBits, /*isSet=*/true, MapIterValues, "values");
}

uint64_t rtSetEntriesBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return collectionIterator(thisBits, /*isSet=*/true, MapIterEntries, "entries");
}

}  // namespace bronze::runtime

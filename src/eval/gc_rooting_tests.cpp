// Unit tests for moving-GC runtime hardening: Rooted<PropertyKey>, NoGcScope,
// and defineAccessor rooting across forced minor/full collections under poison.

#include <string>
#include <string_view>

#include <doctest/doctest.h>

#include "abi/bronze_abi.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/property_key.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"

using namespace bronze;

TEST_CASE("GC Hardening: NoGcScope tracks nested scopes cleanly") {
    CHECK(!NoGcScope::active());
    {
        NoGcScope outer;
        CHECK(NoGcScope::active());
        {
            NoGcScope inner;
            CHECK(NoGcScope::active());
        }
        CHECK(NoGcScope::active());
    }
    CHECK(!NoGcScope::active());
}

TEST_CASE("GC Hardening: Rooted<PropertyKey> relocates heap-string and symbol keys across moving GC") {
    ShadowStackFrame frame;
    Heap& heap = runtime::rtHeap();
    const bool prevPoison = heap.gc_poison();
    heap.set_gc_poison(true);

    // Young heap string (non-arena, non-interned) wrapped in Rooted<PropertyKey>.
    const std::string_view expected = "dynamic_key_for_gc_root_test_12345";
    Value strVal = runtime::rtMakeString(expected);
    REQUIRE(strVal.isString());
    auto* beforePtr = strVal.asString<StringHeader>();
    REQUIRE(!beforePtr->isArena());

    Rooted<PropertyKey> rootedStr{PropertyKey::fromValue(strVal)};
    REQUIRE(rootedStr.get().isString());

    // Force multiple moving collections so the young string evacuates and old
    // nursery bytes are poisoned with 0xDB.
    heap.collect_minor();
    heap.collect();

    PropertyKey afterStr = rootedStr.get();
    REQUIRE(afterStr.valid());
    REQUIRE(afterStr.isString());
    CHECK(std::string_view(afterStr.string()->latin1Data(), afterStr.string()->length) == expected);

    // Symbol key wrapped in Rooted<PropertyKey>.
    Value symVal = runtime::rtMakeSymbol(Value::fromUndefined());
    REQUIRE(symVal.isSymbol());
    auto* sym = symVal.asSymbol<SymbolHeader>();
    Rooted<PropertyKey> rootedSym{PropertyKey::forSymbol(sym)};
    heap.collect_minor();
    CHECK(rootedSym.get().isSymbol());
    CHECK(rootedSym.get().symbol() == sym);

    heap.set_gc_poison(prevPoison);
}

TEST_CASE("GC Hardening: ObjectHeader::defineAccessor survives GC stress + poison with young string key") {
    ShadowStackFrame frame;
    Heap& heap = runtime::rtHeap();
    const bool prevStress = heap.gc_stress();
    const bool prevPoison = heap.gc_poison();
    heap.set_gc_stress(true);
    heap.set_gc_poison(true);

    Rooted<Value> obj{Value(bronze_create_object())};
    Rooted<Value> getter{Value::fromUndefined()};
    Rooted<Value> setter{Value::fromUndefined()};

    // Define enough accessors to force overflow SlotBlock allocations under
    // gc_stress + gc_poison using freshly allocated young string keys.
    for (int i = 0; i < 8; ++i) {
        std::string keyName = "young_accessor_key_" + std::to_string(i);
        Rooted<Value> key{runtime::rtMakeString(keyName)};
        ObjectHeader::defineAccessor(heap, runtime::rtArena(), obj, key, getter, setter,
                                     /*enumerable=*/true, /*configurable=*/true);
    }

    CHECK(obj.get().isObject());
    heap.set_gc_stress(prevStress);
    heap.set_gc_poison(prevPoison);
}

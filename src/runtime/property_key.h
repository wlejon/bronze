#pragma once

#include "runtime/heap.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze {

// A property key: ECMA-262 6.1.7's key type, which is a String or a Symbol and
// nothing else.
//
// One pointer wide, because both kinds begin with the same HeapObjectHeader and
// its `tag` already says which — so a shape node, a dictionary entry and an
// own-key vector are the size they always were. What this type buys is not
// storage. It is that the two MATCHING rules can no longer be applied to the
// wrong kind: a string key matches by CONTENT, which is what lets two objects
// with the same property names share a shape, and a symbol key matches by
// IDENTITY, because two symbols with the same description are two keys.
// `matches` below is the only place either rule is written.
//
// It is deliberately NOT implicitly convertible from a raw pointer in the
// storage direction: every site that used to say "the key" and mean "the
// interned string" has to say which it means now, and the sites that hand a key
// back to a PROGRAM — `Object.keys`, `for-in`, spread, JSON — have to decide
// what a symbol does there. Converting a `StringHeader*` for a LOOKUP is
// unambiguous and stays implicit, since asking for a string key can only ever
// mean one thing.
class PropertyKey {
public:
    constexpr PropertyKey() noexcept = default;

    // Looking a string key up is unambiguous, so this one direction converts
    // silently: `shape->lookupProperty(interned, info)` still reads as itself.
    PropertyKey(StringHeader* s) noexcept  // NOLINT(google-explicit-constructor)
        : ptr_(s ? &s->header : nullptr) {}

    static PropertyKey forString(StringHeader* s) noexcept { return PropertyKey(s); }

    static PropertyKey forSymbol(SymbolHeader* s) noexcept {
        return PropertyKey(s ? &s->header : nullptr);
    }

    // The result of ToPropertyKey (7.1.19), which is already a string or a
    // symbol. An invalid key for anything else — the caller has converted, or
    // has a bug.
    static PropertyKey fromValue(Value v) noexcept {
        if (v.isString()) return forString(v.asString<StringHeader>());
        if (v.isSymbol()) return forSymbol(v.asSymbol<SymbolHeader>());
        return PropertyKey();
    }

    bool valid() const noexcept { return ptr_ != nullptr; }

    bool isSymbol() const noexcept {
        return ptr_ && ptr_->tag == static_cast<uint16_t>(Tag::Symbol);
    }
    bool isString() const noexcept {
        return ptr_ && ptr_->tag == static_cast<uint16_t>(Tag::String);
    }

    // Null unless the key is of that kind, so a caller that forgot to ask
    // dereferences null rather than reading a symbol's fields as a string's.
    StringHeader* string() const noexcept {
        return isString() ? reinterpret_cast<StringHeader*>(ptr_) : nullptr;
    }
    SymbolHeader* symbol() const noexcept {
        return isSymbol() ? reinterpret_cast<SymbolHeader*>(ptr_) : nullptr;
    }

    // The key's address, and whether that address names it for good: a symbol
    // (always in the arena) or an arena string (StringHeader::kArenaFlag). An
    // immortal key's address can never come to name another key while the
    // thread's arena lives, so a cache may key on it; a heap string's can.
    const void* identity() const noexcept { return ptr_; }
    bool immortal() const noexcept {
        if (!ptr_) return false;
        if (ptr_->tag == static_cast<uint16_t>(Tag::Symbol)) return true;
        return ptr_->tag == static_cast<uint16_t>(Tag::String) &&
               reinterpret_cast<const StringHeader*>(ptr_)->isArena();
    }

    // The key's word as the collector's raw-address slot (Tracer::
    // visit_address): how a dictionary's full trace and an own-key snapshot
    // keep a heap-string key alive. Null and out-of-heap words are passed over.
    uintptr_t* traceSlot() noexcept { return reinterpret_cast<uintptr_t*>(&ptr_); }

    Value toValue() const noexcept {
        if (isSymbol()) return Value::fromSymbol(ptr_);
        if (isString()) return Value::fromString(ptr_);
        return Value::fromUndefined();
    }

    // THE rule, and the reason this type exists. Same pointer is always the
    // same key; past that, two strings compare by content and everything else
    // — including two distinct symbols with identical descriptions — is a
    // different key.
    bool matches(PropertyKey other) const noexcept {
        if (!ptr_ || !other.ptr_) return false;
        if (ptr_ == other.ptr_) return true;
        if (!isString() || !other.isString()) return false;
        const auto& a = *reinterpret_cast<const StringHeader*>(ptr_);
        const auto& b = *reinterpret_cast<const StringHeader*>(other.ptr_);
        // A shape's keys and a program's key constants have all been hashed
        // (the dictionary and the IC hash them), so on a transition scan the
        // cached hashes are there to disagree before the content is read.
        // Neither hash is COMPUTED here: an uncached one costs a pass over
        // the string, which is what the compare costs anyway.
        if ((a.flags & b.flags & StringHeader::kHasHashFlag) != 0 &&
            (a.flags & 0xFFFFFFFCU) != (b.flags & 0xFFFFFFFCU)) {
            return false;
        }
        return a.equals(b);
    }

private:
    explicit constexpr PropertyKey(HeapObjectHeader* p) noexcept : ptr_(p) {}

    HeapObjectHeader* ptr_{nullptr};
};
static_assert(sizeof(PropertyKey) == sizeof(uintptr_t), "a key is one pointer word");

// Specialization of RootedTraits<PropertyKey> (defined in runtime/gc.h) so
// `Rooted<PropertyKey>` roots heap-string property keys through the shadow
// stack and keeps them updated across moving collections.
template <typename T>
struct RootedTraits;

template <>
struct RootedTraits<PropertyKey> {
    static Value toValue(PropertyKey key) noexcept { return key.toValue(); }
    static PropertyKey fromValue(Value val) noexcept { return PropertyKey::fromValue(val); }
};

}  // namespace bronze

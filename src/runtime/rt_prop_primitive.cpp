// Property access on a PRIMITIVE receiver — a string, a number, a boolean, a
// symbol, a BigInt — in BOTH directions. Its own translation unit for the
// reason rt_prop.cpp is split by receiver kind at all: this is one kind, and it
// is the one whose answer does not come from the receiver. The read and the
// write are the same question asked twice, and both are answered by naming the
// box's prototype rather than by building the box, so they belong together
// rather than one to each of rt_prop.cpp and rt_prop_write.cpp.
//
// 7.3.2 GetV boxes a primitive and reads the box. bronze does not build the
// box, because for every member that exists it is unobservable — so what these
// branches decide is where the answer comes from instead, and the answer is now
// the same shape for every one of the four: a REAL intrinsic prototype object,
// walked by the ordinary prototype chain with the PRIMITIVE as the receiver.
//
// That uniformity is recent and it is the point. A string reaching
// `String.prototype` is what gives an index somewhere to fall through TO
// (10.4.3.5), and it is why `"abc"[0]` can answer at all. A number reaching
// `Number.prototype` is what makes `Object.getPrototypeOf(1)` an object a
// program can name, and what makes the `toFixed` it finds there the same
// function object `(1).toFixed` is — where a table consulted beside the value
// has no holder for either question to be about.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/bigint.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_state.h"
#include "runtime/ic_harvest.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

// The ordinary prototype walk, with the PRIMITIVE as the receiver: an accessor
// found on the chain runs against the value the program wrote, not against the
// intrinsic it was found on. No member of either intrinsic is one today, and
// passing the receiver anyway is what keeps that a fact about the intrinsics
// rather than something this walk assumes.
//
// The intrinsic arrives as a Value and the KEY as a root, which is not
// symmetry for its own sake: materialising either prototype the first time
// allocates a great deal — two wrapper objects, a shape, and every method on
// them — and the key `bronze_elem_get` hands down is an ordinary HEAP string.
// A raw `StringHeader*` across that build is a pointer into dead from-space,
// and the walk then looked up a garbage name and answered `undefined` for
// `"ab"["indexOf"]` on the first computed string member read of a program.
Value protoMember(Value intrinsic, Rooted<Value>& receiver, Rooted<Value>& key,
                  InlineCacheSite* ic) {
    Rooted<Value> proto{intrinsic};
    return proto.get().asObject<ObjectHeader>()->getProp(rtHeap(), key, ic, receiver.slot_ptr());
}

// The key's text, built only by the steps that read it as text: the
// diagnostics of a miss and a String's index and `length` keys. A method
// found on the intrinsic — `n.toString`, `s.trim` — never asks.
class KeyText {
public:
    KeyText(const std::string* given, Rooted<Value>& key) : given_(given), key_(key) {}
    const std::string& get() {
        if (given_ != nullptr) return *given_;
        if (!built_) {
            text_ = rtUtf8Chars(key_.get().asString<StringHeader>());
            built_ = true;
        }
        return text_;
    }
    // Can the key spell an array index or `length`? Decided on the header,
    // so every other name skips the text.
    bool mayBeIndexOrLength() const {
        if (given_ != nullptr) return true;
        const StringHeader* k = key_.get().asString<StringHeader>();
        const uint32_t len = k->getLength();
        if (len == 0) return false;
        const uint32_t first = k->charCodeAt(0);
        return (first >= '0' && first <= '9') || (len == 6 && first == 'l');
    }

private:
    const std::string* given_;
    Rooted<Value>& key_;
    std::string text_;
    bool built_ = false;
};

// Install a read result on `String.prototype` (or its absence on the whole
// prototype chain) into `ic` keyed on `rtStringPrimitiveIcShape()`, so both
// `build_prop_get_stub` and `propGetHelperBody` can hit inline for `Tag::String`
// without aliasing boxed `String` wrappers (whose own indices/length are exotic).
void installStringProtoIc(InlineCacheSite* ic, Value protoVal, StringHeader* keyHeader,
                          bool absentThroughChain, bool foundUndefined) {
    if (!ic || rtIcHarvestArmed() || !protoVal.isObject() || !keyHeader) return;
    Shape* strShape = rtStringPrimitiveIcShape();
    auto* protoObj = protoVal.asObject<ObjectHeader>();
    if (!strShape || !protoObj->chainIsCacheable()) return;

    if (foundUndefined) {
        if (!absentThroughChain) return;
        if (InlineCache* into = ic->slotForInstall(strShape)) {
            into->fillAbsent(strShape);
        }
        return;
    }

    const PropertyKey propKey = PropertyKey::forString(keyHeader);
    ObjectHeader* cur = protoObj;
    // Depth 1 is `String.prototype` itself (which is a String wrapper, so its
    // HeapKind is Plain and internalSlotCount() == 1); links above it must stay
    // Plain & readCacheable to match `walk_to_holder` in `il_prop_stubs.cpp`.
    for (uint32_t d = 0; d < ObjectHeader::kMaxPrototypeDepth; ++d) {
        if (!cur->shape || !cur->shape->readCacheable()) return;
        PropertyInfo info;
        if (cur->shape->lookupProperty(propKey, info)) {
            if (InlineCache* into = ic->slotForInstall(strShape)) {
                if (info.accessor) into->fillAccessor(strShape, info.slot, d + 1);
                else into->fill(strShape, info.slot, d + 1);
            }
            return;
        }
        const Value nextProto = cur->shape->prototypeValue();
        if (!nextProto.isObject()) return;
        auto* nextHdr = nextProto.asObject<HeapObjectHeader>();
        if (nextHdr->flags != HeapKind::Plain) return;
        cur = reinterpret_cast<ObjectHeader*>(nextHdr);
    }
}

Value stringMember(Value strVal, KeyText& keyText, Rooted<Value>& key, InlineCacheSite* ic) {
    // Rooted first: the single-code-unit string below allocates, and so can the
    // prototype walk's first touch of the lazily built intrinsic.
    Rooted<Value> self{strVal};

    // 10.4.3.5 StringGetOwnProperty, and it goes FIRST because that is the
    // order 10.4.3 states: a String's index properties are non-writable and
    // non-configurable, so nothing on the chain and nothing a program can
    // define shadows them. A canonical numeric string names one code unit; an
    // index past the end is `undefined` and not an error, because the search
    // simply has nothing more to find.
    if (keyText.mayBeIndexOrLength()) {
        const std::string& keyStr = keyText.get();
        uint32_t index = 0;
        if (rtIsIntegerLikeKey(keyStr, index)) {
            return rtStringCharAsString(self.get(), index);
        }
        // 10.4.3.4 StringCreate's own `length`, above the chain for the same
        // reason and below the indices only because a numeric key can never
        // spell it.
        if (keyStr == "length") {
            return Value::fromDouble(self.get().asString<StringHeader>()->getLength());
        }
    }
    bool absentThroughChain = false;
    Value found = Value::fromUndefined();
    {
        Rooted<Value> proto{rtStringPrototype()};
        if (proto.get().isObject()) {
            found = proto.get().asObject<ObjectHeader>()->getProp(
                rtHeap(), key, /*ic=*/nullptr, self.slot_ptr(), &absentThroughChain);
        }
    }
    if (!found.isUndefined()) {
        Rooted<Value> res{found};
        installStringProtoIc(ic, rtStringPrototype(), key.get().asString<StringHeader>(),
                             absentThroughChain, /*foundUndefined=*/false);
        return res.get();
    }
    const std::string& keyStr = keyText.get();
    // A full-chain miss, checked against the two holders that were on the chain
    // and in that order: `String.prototype` is the NEARER one, so a name 22.1.3
    // defines and bronze has not built is named as its member rather than as
    // `Object.prototype`'s.
    rtCheckStringMember(keyStr);
    rtObjectProtoCheckMissingMember(keyStr);
    installStringProtoIc(ic, rtStringPrototype(), key.get().asString<StringHeader>(),
                         absentThroughChain, /*foundUndefined=*/true);
    return Value::fromUndefined();
}

Value booleanMember(Value boolVal, KeyText& keyText, Rooted<Value>& key,
                    InlineCacheSite* ic) {
    Rooted<Value> self{boolVal};
    const Value found = protoMember(rtBooleanPrototype(), self, key, ic);
    if (!found.isUndefined()) return found;
    const std::string& keyStr = keyText.get();
    // No nearer table: `Boolean.prototype` is three names (20.3.3) and bronze
    // now answers all three, so the only unimplemented holder left on this
    // chain is `Object.prototype`.
    rtObjectProtoCheckMissingMember(keyStr);
    return Value::fromUndefined();
}

Value numberMember(Value numVal, KeyText& keyText, Rooted<Value>& key, InlineCacheSite* ic) {
    Rooted<Value> self{numVal};
    const Value found = protoMember(rtNumberPrototype(), self, key, ic);
    if (!found.isUndefined()) return found;
    const std::string& keyStr = keyText.get();
    // The two holders on this chain, nearest first: 21.1.3 has one name bronze
    // has not built, and then `Object.prototype` has its own. Answering
    // `undefined` without asking either is what made `(1.5).toFixed(2)` die as
    // "undefined is not a function" instead of naming the member.
    rtCheckNumberProtoMember(keyStr);
    rtObjectProtoCheckMissingMember(keyStr);
    return Value::fromUndefined();
}

Value bigintMember(Value bigVal, KeyText& keyText, Rooted<Value>& key, InlineCacheSite* ic) {
    Rooted<Value> self{bigVal};
    const Value found = protoMember(rtBigIntPrototype(), self, key, ic);
    if (!found.isUndefined()) return found;
    const std::string& keyStr = keyText.get();
    // The two holders on this chain, nearest first, exactly as a number's:
    // `BigInt.prototype` (21.2.3) and then `Object.prototype`. There is no
    // index or `length` step above the walk — a BigInt has no own properties
    // at all, which is what makes this the simplest of the five.
    rtCheckBigIntProtoMember(keyStr);
    rtObjectProtoCheckMissingMember(keyStr);
    return Value::fromUndefined();
}

Value symbolMember(Value symVal, KeyText& keyText, Rooted<Value>& key, InlineCacheSite* ic) {
    Rooted<Value> self{symVal};
    const Value found = protoMember(rtSymbolPrototype(), self, key, ic);
    // No nearer unimplemented holder to name: 20.4.3 defines `constructor`,
    // `description`, `toString`, `valueOf` and two SYMBOL-keyed members, and
    // bronze answers every string-keyed one of them. So an `undefined` here is
    // either 20.4.3.2's own answer for a symbol with no description — which is
    // why this does not treat `undefined` as a miss worth diagnosing — or a
    // genuine miss for `Object.prototype` to have the last word on.
    if (!found.isUndefined()) return found;
    const std::string& keyStr = keyText.get();
    rtObjectProtoCheckMissingMember(keyStr);
    return Value::fromUndefined();
}

}  // namespace

Value rtPrimitiveMember(Value objVal, const std::string* optKeyStr, StringHeader* keyHeader,
                        InlineCacheSite* ic) {
    // The key becomes a ROOT before anything below can allocate. `keyHeader` is
    // valid on entry and is a raw pointer for the rest of this call — the two
    // prototype walks below build their intrinsic on first use, and that build
    // moves a heap key out from under it.
    Rooted<Value> key{Value::fromString(keyHeader)};
    KeyText keyText(optKeyStr, key);
    if (objVal.isString()) return stringMember(objVal, keyText, key, ic);
    if (objVal.isBool()) return booleanMember(objVal, keyText, key, ic);
    if (objVal.isNumber()) return numberMember(objVal, keyText, key, ic);
    if (objVal.isSymbol()) return symbolMember(objVal, keyText, key, ic);
    if (objVal.isBigInt()) return bigintMember(objVal, keyText, key, ic);
    // Everything a program can name has a branch above; what is left is a tag
    // no program can hold — a hole sentinel that escaped an array. That is not
    // "a property that happens to be absent", so it may not answer `undefined`.
    fatal("unsupported: a property read on this value kind is not implemented "
          "(an array hole is not a value)");
}

// ---- the write half ---------------------------------------------------------

// The intrinsic prototype 7.1.18 ToObject's box would have — the same five the
// read side walks, asked as one question because the write has no per-kind
// step above the chain except a String's own keys. `undefined` for a value no
// program can hold.
static Value wrapperPrototype(Value v) {
    if (v.isString()) return rtStringPrototype();
    if (v.isNumber()) return rtNumberPrototype();
    if (v.isBool()) return rtBooleanPrototype();
    if (v.isSymbol()) return rtSymbolPrototype();
    if (v.isBigInt()) return rtBigIntPrototype();
    return Value::fromUndefined();
}

// The receiver's kind, for the message of a write that cannot be performed.
// Not `typeof`'s answer: this only ever names a primitive, and it is a
// diagnostic rather than an operator, so it does not want typeof's rooted
// string table.
static const char* primitiveTypeName(Value v) {
    if (v.isString()) return "a string";
    if (v.isNumber()) return "a number";
    if (v.isBool()) return "a boolean";
    return "this value";
}

// 13.15.2 PutValue steps 6-8: the base is boxed, [[Set]] runs on the box with
// the PRIMITIVE as the receiver, and only a STRICT reference turns a false
// answer into a TypeError. 10.1.9.2 step 2.b then answers false for every data
// write, because the receiver is not an object and a new own property has
// nowhere to go — so `"abc".x = 1` in sloppy code stores nothing and raises
// nothing, which is what the language says and what a `catch`-free program
// depends on. This is the one place bronze reports a refusal in strict code and
// not in sloppy, and it is not a silent discard: the box is unreachable the
// moment the statement ends, so nothing was ever storable and there is no state
// a later read could disagree with. A read of the same name afterwards is
// `undefined`, which is what the branches above answer.
//
// An ACCESSOR on the box's chain is a different step — 10.1.9.2 step 3 — and
// still runs, with the primitive as `this`. That is why this goes through the
// same OrdinarySet the receiver-distinct spellings use rather than answering
// from the receiver's kind alone: a setter inherited from `Number.prototype`
// is user code with a right to run, and skipping it would be the silent wrong
// answer this whole file exists to avoid.
void rtPrimitiveWrite(Rooted<Value>& recv, Rooted<Value>& key, const std::string& keyStr,
                      Rooted<Value>& val, bool strict) {
    // 10.4.3.4 and 10.4.3.5: a String box's own `length` and its indices are
    // non-writable own properties, and they are not on the chain the walk
    // below sees — the same step the read side takes before `protoMember`.
    if (recv.get().isString() && rtStringDataWriteRefused(recv.get(), keyStr, strict)) return;
    const Value proto = wrapperPrototype(recv.get());
    if (!proto.isObject()) {
        fatal("unsupported: a property write on this value kind is not implemented "
              "(an array hole is not a value)");
    }
    Rooted<Value> protoRoot{proto};
    const SetRefusal refusal = rtOrdinarySetWithReceiver(protoRoot, key, val, recv);
    if (refusal == SetRefusal::NotExtensible) {
        // Step 2.b's false, which for a primitive receiver is EVERY data write
        // — so the message names the receiver rather than repeating
        // `rtReportSetRefusal`'s sentence about extensibility, which would be
        // true of the unreachable box and not of what the program wrote.
        if (strict) {
            rtThrowTypeError("Cannot create property '" + keyStr + "' on " +
                             primitiveTypeName(recv.get()));
        }
        return;
    }
    rtReportSetRefusal(refusal, strict, keyStr);
}

}  // namespace bronze::runtime

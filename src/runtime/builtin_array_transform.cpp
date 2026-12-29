#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "runtime/native_base.h"
#include "runtime/builtin_array_internal.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/native_fast.h"
#include "runtime/number_format.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/tls_block.h"

namespace bronze::runtime {

namespace {

// 23.1.3.13.1 FlattenIntoArray; `at` is the target index the next element
// takes. A nested array is IsArray's to name (step 5.c.v), not
// @@isConcatSpreadable's.
void flattenIntoArray(Rooted<Value>& out, uint64_t& at, Rooted<Value>& source, uint64_t sourceLen,
                      double depth, Rooted<Value>& mapperFn, Rooted<Value>& thisArg,
                      Rooted<Value>& originalThis) {
    // One native frame a level, and `flat(Infinity)` of an array that holds
    // itself has no last level.
    rtCheckNativeStack();
    for (uint64_t k = 0; k < sourceLen; ++k) {
        if (!rtArrayLikeHasElement(source, k)) continue;
        Rooted<Value> elem{rtArrayLikeGetElement(source, k)};
        if (!mapperFn.get().isUndefined()) {
            elem.set(callBack(mapperFn, thisArg, elem, k, originalThis));
        }
        if (depth > 0.0 && rtIsArray(elem.get())) {
            const uint64_t elemLen = anyLengthOf(elem);
            Rooted<Value> noMapper{Value::fromUndefined()};
            flattenIntoArray(out, at, elem, elemLen, depth - 1.0, noMapper, thisArg, originalThis);
        } else {
            rtCreateDataPropertyOrThrow(out, at, elem);
            ++at;
        }
    }
}

}  // namespace

uint64_t arraySlice(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{toObject(Value(thisBits), "slice")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    const uint64_t len = anyLengthOf(self);
    uint64_t start = args.count() > 0 ? relativeIndex(toInteger(rtToNumber(args[0])), len) : 0;
    uint64_t end = args.count() > 1 && !args[1].isUndefined()
                       ? relativeIndex(toInteger(rtToNumber(args[1])), len)
                       : len;
    const uint64_t count = end > start ? end - start : 0;
    // A hole is copied as a hole unless the chain answers it (23.1.3.28 step
    // 15.b is HasProperty), which the generic walk asks. An argument's valueOf
    // may have shortened the array since `len` was read, and the run copied
    // must be elements it still has.
    if (isArray(self.get()) && self.get().asObject<ArrayHeader>()->isBare() &&
        end <= lengthOf(self.get()) && !rtArrayChainHoldsIndex(self.get())) {
        // At the bare array shape, so the species is %Array% (rtArraySpeciesCreate
        // says why) and the result is a plain array: made at its size and
        // filled by one copy.
        const auto n = static_cast<uint32_t>(count);
        Rooted<Value> plain{Value::fromObject(ArrayHeader::create(rtHeap(), n ? n : 4))};
        ArrayHeader::appendRange(rtHeap(), plain, self, static_cast<uint32_t>(start), n,
                                 /*holesAsUndefined=*/false);
        return plain.get().rawBits();
    }
    Rooted<Value> out{rtArraySpeciesCreate(self, count)};
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t srcIdx = start + i;
        if (!rtArrayLikeHasElement(self, srcIdx)) continue;
        Rooted<Value> elem{rtArrayLikeGetElement(self, srcIdx)};
        rtCreateDataPropertyOrThrow(out, i, elem);
    }
    rtArrayLikeSetLength(out, count);
    return out.get().rawBits();
}

uint64_t arrayConcat(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{toObject(Value(thisBits), "concat")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();

    // Single-allocation fast path when `this` and every item have no species/@@isConcatSpreadable
    // hooks or prototype chain holes to consult: compute total length upfront, allocate once with
    // zero hole fill, and bulk-copy young blocks with memcpy.
    if (isArray(self.get())) {
        const auto* selfArr = self.get().asObject<ArrayHeader>();
        if (selfArr->isBare() && (selfArr->reserved & ArrayHeader::kHasCustomPrototype) == 0 &&
            !rtArrayChainHoldsIndex(self.get())) {
            uint64_t totalLen = selfArr->length;
            bool allNumbers = selfArr->elementsAreNumbers();
            const Shape* const plainRoot = rtPlainObjectShape();
            bool fastOk = true;
            for (uint32_t a = 0; a < args.count(); ++a) {
                const Value v = args[a];
                if (!v.isObject()) {
                    totalLen += 1;
                    allNumbers = allNumbers && v.isNumber();
                } else {
                    const auto* hdr = v.asObject<HeapObjectHeader>();
                    if (hdr->flags == HeapKind::Array) {
                        const auto* arr = v.asObject<ArrayHeader>();
                        if (arr->isBare() && (arr->reserved & ArrayHeader::kHasCustomPrototype) == 0 &&
                            !rtArrayChainHoldsIndex(v)) {
                            totalLen += arr->length;
                            allNumbers = allNumbers && arr->elementsAreNumbers();
                        } else {
                            fastOk = false;
                            break;
                        }
                    } else if (hdr->flags == HeapKind::Plain) {
                        const Shape* sh = v.asObject<ObjectHeader>()->shape;
                        if (sh && !sh->isDictionary() && !sh->has_symbol_keys && sh->root == plainRoot) {
                            totalLen += 1;
                            allNumbers = false;
                        } else {
                            fastOk = false;
                            break;
                        }
                    } else {
                        fastOk = false;
                        break;
                    }
                }
            }
            if (fastOk && totalLen < 1000000000ULL) {
                Heap& heap = rtHeap();
                if (totalLen == 0) {
                    return Value::fromObject(ArrayHeader::create(heap, 0)).rawBits();
                }
                const auto len32 = static_cast<uint32_t>(totalLen);
                Rooted<Value> out{Value::fromObject(ArrayHeader::create(heap, 0))};
                HeapObjectHeader* block =
                    heap.allocate(static_cast<size_t>(len32) * sizeof(Value), Tag::Object);
                block->flags = allNumbers ? HeapKind::NumberBlock : HeapKind::ValueBlock;
                ArrayHeader* outArr = out.get().asObject<ArrayHeader>();
                HeapValue* dst = block->payload<HeapValue>();
                const bool fastCopy =
                    allNumbers || heap.gc().is_young(reinterpret_cast<uintptr_t>(block));
                uint32_t pos = 0;
                auto copyBare = [&](const ArrayHeader* src) {
                    const uint32_t n = src->length;
                    if (n == 0) return;
                    const Value* from = std::as_const(*src).elementsData();
                    if (fastCopy) {
                        std::memcpy(static_cast<void*>(dst + pos), from, static_cast<size_t>(n) * sizeof(Value));
                    } else {
                        gcCopyValues(block, dst + pos, from, n);
                    }
                    pos += n;
                };
                copyBare(self.get().asObject<ArrayHeader>());
                for (uint32_t a = 0; a < args.count(); ++a) {
                    const Value v = args[a];
                    if (isArray(v)) {
                        copyBare(v.asObject<ArrayHeader>());
                    } else if (fastCopy) {
                        reinterpret_cast<Value*>(dst)[pos++] = v;
                    } else {
                        dst[pos++] = v;
                    }
                }
                outArr->elements = Value::fromObject(block);
                outArr->capacity = len32;
                outArr->length = len32;
                outArr->head_offset = 0;
                if (allNumbers) {
                    outArr->reserved |= ArrayHeader::kElementsAreNumbers;
                    outArr->syncElementsKind();
                }
                return out.get().rawBits();
            }
        }
    }

    Rooted<Value> out{rtArraySpeciesCreate(self, 0)};

    // A receiver at the bare array shape has %Array% for its species
    // (rtArraySpeciesCreate says why), so `out` is a plain array, and an
    // array item whose holes the chain cannot answer is copied into it as
    // one run, holes as holes (23.1.3.2 step 5.c.iv skips an absent index
    // and still counts it).
    const bool plainOut = isArray(self.get()) && self.get().asObject<ArrayHeader>()->isBare() &&
                          isArray(out.get());
    uint64_t n = 0;
    const auto checkRoom = [&n](uint64_t more) {
        if (static_cast<double>(n + more) <= kMaxArrayLikeLength) return true;
        rtThrowTypeError("Array.prototype.concat: length exceeds maximum");
        return false;
    };
    auto appendItem = [&](Rooted<Value>& item) {
        if (rtIsConcatSpreadable(item)) {
            const uint64_t itemLen = anyLengthOf(item);
            if (!checkRoom(itemLen)) return;
            if (plainOut && isArray(item.get()) && item.get().asObject<ArrayHeader>()->isBare() &&
                !rtArrayChainHoldsIndex(item.get()) && lengthOf(out.get()) == n) {
                ArrayHeader::appendRange(rtHeap(), out, item, 0, static_cast<uint32_t>(itemLen),
                                         /*holesAsUndefined=*/false);
                n += itemLen;
                return;
            }
            for (uint64_t i = 0; i < itemLen; ++i) {
                if (rtArrayLikeHasElement(item, i)) {
                    Rooted<Value> elem{rtArrayLikeGetElement(item, i)};
                    rtCreateDataPropertyOrThrow(out, n, elem);
                }
                ++n;
            }
        } else {
            if (!checkRoom(1)) return;
            rtCreateDataPropertyOrThrow(out, n, item);
            ++n;
        }
    };

    appendItem(self);
    for (uint32_t a = 0; a < args.count(); ++a) {
        Rooted<Value> item{args[a]};
        appendItem(item);
    }
    rtArrayLikeSetLength(out, n);
    return out.get().rawBits();
}

namespace {

// The text a join is building, in the code units the result will hold: Latin-1
// until the first unit past 0xFF arrives, UTF-16 from then on. Each piece is
// copied straight out of its StringHeader (or a number's digits out of a stack
// buffer), so a join allocates its result and nothing else per element —
// `getTextureCacheKey` and `getProgramCacheKey` join a dozen numbers, booleans
// and strings per draw. The Latin-1 text starts in an inline buffer, so a join
// that short mallocs nothing; it is plain C++ memory, so appending never
// collects and an element read just before an append stays valid.
class JoinBuffer {
public:
    JoinBuffer() = default;
    JoinBuffer(const JoinBuffer&) = delete;
    JoinBuffer& operator=(const JoinBuffer&) = delete;
    ~JoinBuffer() {
        if (lat_ != inline_) std::free(lat_);
    }

    void appendAscii(const char* s, size_t n) {
        if (wide_) {
            for (size_t i = 0; i < n; ++i) u16_.push_back(static_cast<unsigned char>(s[i]));
            return;
        }
        if (n > latCap_ - latLen_) grow(n);
        std::memcpy(lat_ + latLen_, s, n);
        latLen_ += n;
    }
    void appendComma() {
        if (wide_) {
            u16_.push_back(u',');
            return;
        }
        if (latLen_ == latCap_) grow(1);
        lat_[latLen_++] = ',';
    }
    // ToString of an integral Number whose magnitude is below 2^53: its
    // decimal digits, with a sign for a negative one (no -0 reaches here: the
    // caller sends 0 for both zeros).
    void appendInteger(int64_t v) {
        char buf[24];
        char* end = buf + sizeof(buf);
        char* p = end;
        uint64_t u = v < 0 ? 0 - static_cast<uint64_t>(v) : static_cast<uint64_t>(v);
        do {
            *--p = static_cast<char>('0' + u % 10);
            u /= 10;
        } while (u != 0);
        if (v < 0) *--p = '-';
        appendAscii(p, static_cast<size_t>(end - p));
    }
    void append(const StringHeader* s) {
        const uint32_t n = s->getLength();
        if (s->isLatin1()) {
            appendAscii(s->latin1Data(), n);
            return;
        }
        const uint16_t* d = s->utf16Data();
        if (!wide_) {
            uint32_t i = 0;
            while (i < n && d[i] <= 0xFF) ++i;
            if (i == n) {
                if (n > latCap_ - latLen_) grow(n);
                for (uint32_t k = 0; k < n; ++k) lat_[latLen_++] = static_cast<char>(d[k]);
                return;
            }
            widen();
        }
        u16_.insert(u16_.end(), d, d + n);
    }
    Value finish() {
        if (wide_) {
            return Value::fromString(StringHeader::createUTF16(
                rtHeap(), u16_.data(), static_cast<uint32_t>(u16_.size())));
        }
        return Value::fromString(
            StringHeader::createLatin1(rtHeap(), lat_, static_cast<uint32_t>(latLen_)));
    }

private:
    void grow(size_t need) {
        size_t cap = latCap_ * 2;
        if (cap < latLen_ + need) cap = latLen_ + need;
        char* next = static_cast<char*>(std::malloc(cap));
        if (!next) rtThrowRangeError("Invalid string length");
        std::memcpy(next, lat_, latLen_);
        if (lat_ != inline_) std::free(lat_);
        lat_ = next;
        latCap_ = cap;
    }
    void widen() {
        wide_ = true;
        u16_.reserve(latLen_ * 2 + 16);
        for (size_t i = 0; i < latLen_; ++i) u16_.push_back(static_cast<unsigned char>(lat_[i]));
        latLen_ = 0;
    }
    bool wide_ = false;
    char inline_[256];
    char* lat_ = inline_;
    size_t latLen_ = 0;
    size_t latCap_ = sizeof(inline_);
    std::vector<uint16_t> u16_;
};

// Below 2^53 every integral double is exact, and its ToString is its decimal
// digits (number_format.cpp says why): the join writes those itself.
constexpr double kExactIntegerBound = 9007199254740992.0;

// One element's text, for the primitives without a heap string of their own
// to make: a number formats into a stack buffer, a boolean is its literal.
// Answers false for anything else, which takes ToString. Never allocates on
// the JS heap, so `v` may be an unrooted read.
bool appendPrimitive(JoinBuffer& out, Value v) {
    if (v.isString()) {
        out.append(v.asString<StringHeader>());
        return true;
    }
    if (v.isInt32()) {
        out.appendInteger(static_cast<int32_t>(v.payload()));
        return true;
    }
    if (v.isNumber()) {
        const double d = v.asNumber();
        // -0 is integral and compares equal to 0, so it joins as "0".
        if (d > -kExactIntegerBound && d < kExactIntegerBound) {
            const auto whole = static_cast<int64_t>(d);
            if (static_cast<double>(whole) == d) {
                out.appendInteger(whole);
                return true;
            }
        }
        char buf[64];
        out.appendAscii(buf, formatJsNumber(d, buf));
        return true;
    }
    if (v.isBool()) {
        if (v.asBool()) out.appendAscii("true", 4);
        else out.appendAscii("false", 5);
        return true;
    }
    return false;
}

// Zero-rooting single-allocation fast path for `Array.prototype.join` when
// `this` is a dense pristine Array of String/null/undefined/hole elements and
// the separator is absent, undefined, or a String. Returns true and writes
// `outBits` on hit; returns false without allocating or mutating anything.
bool tryFastStringArrayJoin(Value selfVal, uint32_t argc, const uint64_t* argv, uint64_t& outBits) {
    if (!isArray(selfVal)) return false;
    const bool comma = argc == 0 || Value(argv[0]).isUndefined();
    const StringHeader* sepHdr = nullptr;
    if (!comma) {
        const Value sepVal(argv[0]);
        if (!sepVal.isString()) return false;
        sepHdr = sepVal.asString<StringHeader>();
    }
    if (rtArrayChainHoldsIndex(selfVal)) return false;
    const auto* arr = selfVal.asObject<ArrayHeader>();
    const uint32_t len = arr->length;
    if (len == 0) {
        outBits = Value::fromString(StringHeader::emptyInArena(rtArena())).rawBits();
        return true;
    }
    if (len == 1) {
        const Value e0 = arr->getElem(0);
        if (e0.isString()) {
            outBits = e0.rawBits();
            return true;
        }
        if (e0.isNull() || e0.isUndefined() || e0.isHole()) {
            outBits = Value::fromString(StringHeader::emptyInArena(rtArena())).rawBits();
            return true;
        }
        return false;
    }

    const uint32_t sepLen = comma ? 1u : sepHdr->getLength();
    bool allLatin1 = comma || sepHdr->isLatin1();
    uint64_t totalLen = static_cast<uint64_t>(len - 1u) * sepLen;
    for (uint32_t i = 0; i < len; ++i) {
        const Value v = arr->getElem(i);
        if (v.isString()) {
            const auto* s = v.asString<StringHeader>();
            totalLen += s->getLength();
            if (allLatin1 && !s->isLatin1()) allLatin1 = false;
        } else if (v.isNull() || v.isUndefined() || v.isHole()) {
            // joins as empty string
        } else {
            return false;
        }
    }
    if (totalLen > 0x0FFFFFFFu) return false;
    if (totalLen == 0) {
        outBits = Value::fromString(StringHeader::emptyInArena(rtArena())).rawBits();
        return true;
    }

    const auto outLen = static_cast<uint32_t>(totalLen);
    if (allLatin1) {
        char stackBuf[1024];
        std::string heapBuf;
        char* dst = stackBuf;
        if (outLen > sizeof(stackBuf)) {
            heapBuf.resize(outLen);
            dst = heapBuf.data();
        }
        char* p = dst;
        const char* sepData = comma ? nullptr : sepHdr->latin1Data();
        for (uint32_t i = 0; i < len; ++i) {
            if (i > 0 && sepLen > 0) {
                if (comma) {
                    *p++ = ',';
                } else {
                    std::memcpy(p, sepData, sepLen);
                    p += sepLen;
                }
            }
            const Value v = arr->getElem(i);
            if (v.isString()) {
                const auto* s = v.asString<StringHeader>();
                const uint32_t sl = s->getLength();
                if (sl > 0) {
                    std::memcpy(p, s->latin1Data(), sl);
                    p += sl;
                }
            }
        }
        if (outLen == 1) {
            outBits = Value::fromString(StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(dst[0]))).rawBits();
        } else {
            outBits = Value::fromString(StringHeader::createLatin1(rtHeap(), dst, outLen)).rawBits();
        }
        return true;
    }

    uint16_t stackU16[512];
    std::vector<uint16_t> heapU16;
    uint16_t* dst = stackU16;
    if (outLen > 512) {
        heapU16.resize(outLen);
        dst = heapU16.data();
    }
    uint16_t* p = dst;
    auto copyStr = [&](const StringHeader* s) {
        const uint32_t sl = s->getLength();
        if (sl == 0) return;
        if (s->isLatin1()) {
            const char* d = s->latin1Data();
            for (uint32_t k = 0; k < sl; ++k) *p++ = static_cast<unsigned char>(d[k]);
        } else {
            std::memcpy(p, s->utf16Data(), static_cast<size_t>(sl) * 2);
            p += sl;
        }
    };
    for (uint32_t i = 0; i < len; ++i) {
        if (i > 0 && sepLen > 0) {
            if (comma) *p++ = u',';
            else copyStr(sepHdr);
        }
        const Value v = arr->getElem(i);
        if (v.isString()) copyStr(v.asString<StringHeader>());
    }
    outBits = Value::fromString(StringHeader::createUTF16(rtHeap(), dst, outLen)).rawBits();
    return true;
}

}  // namespace

uint64_t arrayJoin(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    if (uint64_t fastBits = 0; tryFastStringArrayJoin(Value(thisBits), argc, argv, fastBits)) {
        return fastBits;
    }
    RootedArgs args(argc, argv);
    Rooted<Value> self{toObject(Value(thisBits), "join")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    const uint64_t len = anyLengthOf(self);
    if (len == 0) return rtMakeString("").rawBits();

    // The default separator is appended as its byte, with no string made.
    const bool comma = args.count() == 0 || args[0].isUndefined();
    Rooted<Value> sep{Value::fromUndefined()};
    if (!comma) sep.set(rtValueToString(args[0]));

    // An array's own elements are read straight out of it while no prototype
    // holds an index (a hole then reads as undefined, which joins as ""). Only
    // script can change that answer — an element's toString or join, a getter
    // on the generic path — so it is asked again after each element that ran
    // one, and a primitive element costs no question and no root.
    const bool selfIsArray = isArray(self.get());
    bool direct = selfIsArray && !rtArrayChainHoldsIndex(self.get());
    JoinBuffer result;
    for (uint64_t i = 0; i < len; ++i) {
        if (i > 0) {
            if (comma) result.appendComma();
            else result.append(sep.get().asString<StringHeader>());
        }
        if (direct) {
            // getElem answers undefined past a length script has shortened.
            const Value raw = self.get().asObject<ArrayHeader>()->getElem(static_cast<uint32_t>(i));
            if (raw.isNull() || raw.isUndefined()) continue;
            if (appendPrimitive(result, raw)) continue;
        }
        Rooted<Value> elem{Value::fromUndefined()};
        if (direct) {
            elem.set(elemOf(self.get(), static_cast<uint32_t>(i)));
        } else {
            if (!rtArrayLikeHasElement(self, i)) continue;
            elem.set(rtArrayLikeGetElement(self, i));
            if (elem.get().isNull() || elem.get().isUndefined()) continue;
            if (appendPrimitive(result, elem.get())) continue;
        }
        if (isArray(elem.get())) {
            Rooted<Value> joinKey{rtMakeString("join")};
            Rooted<Value> joinMethod{Value(bronze_elem_get(elem.get().rawBits(), joinKey.get().rawBits()))};
            if (isCallable(joinMethod.get())) {
                uint64_t res = bronze_dynamic_call(joinMethod.get().rawBits(), elem.get().rawBits(), 0, nullptr);
                Rooted<Value> resStr{rtValueToString(Value(res))};
                result.append(resStr.get().asString<StringHeader>());
                direct = selfIsArray && !rtArrayChainHoldsIndex(self.get());
                continue;
            }
        }
        Rooted<Value> s{rtValueToString(elem.get())};
        result.append(s.get().asString<StringHeader>());
        direct = selfIsArray && !rtArrayChainHoldsIndex(self.get());
    }
    return result.finish().rawBits();
}

// The fast entry (native_fast.h): the door saves the site the method cache
// and the argument array; arrayJoin reads an undefined separator as absent.
extern "C" uint64_t bronze_fast_array_join(uint64_t thisBits, uint64_t sepBits) {
    return arrayJoin(0, thisBits, 1, &sepBits);
}

uint64_t arrayFlat(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{toObject(Value(thisBits), "flat")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    const uint64_t len = anyLengthOf(self);
    double depth = 1.0;
    if (args.count() > 0 && !args[0].isUndefined()) {
        depth = toInteger(rtToNumber(args[0]));
        if (depth < 0.0) depth = 0.0;
    }
    Rooted<Value> out{rtArraySpeciesCreate(self, 0)};
    Rooted<Value> noMapper{Value::fromUndefined()};
    Rooted<Value> thisArg{Value::fromUndefined()};
    uint64_t at = 0;
    flattenIntoArray(out, at, self, len, depth, noMapper, thisArg, self);
    return out.get().rawBits();
}

uint64_t arrayFlatMap(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{toObject(Value(thisBits), "flatMap")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    const uint64_t len = anyLengthOf(self);
    Rooted<Value> fn{args[0]};
    if (!requireCallable(fn.get(), "flatMap")) return Value::fromUndefined().rawBits();
    Rooted<Value> thisArg{args[1]};

    Rooted<Value> out{rtArraySpeciesCreate(self, 0)};
    uint64_t at = 0;
    flattenIntoArray(out, at, self, len, 1.0, fn, thisArg, self);
    return out.get().rawBits();
}

uint64_t arrayToSorted(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{toObject(Value(thisBits), "toSorted")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    Rooted<Value> compareFn{args[0]};
    if (!compareFn.get().isUndefined() && !isCallable(compareFn.get())) {
        return rtThrowTypeError("The comparison function must be either a function or undefined")
            .rawBits();
    }
    const uint64_t len = anyLengthOf(self);
    if (!rtCheckNewArrayLength(len)) return Value::fromUndefined().rawBits();
    Rooted<Value> out{newArray()};
    for (uint64_t i = 0; i < len; ++i) {
        Rooted<Value> elem{rtArrayLikeGetElement(self, i)};
        appendTo(out, elem);
    }
    uint64_t sortArg = compareFn.get().rawBits();
    rtArraySortBuiltin(env, out.get().rawBits(), 1, &sortArg);
    return out.get().rawBits();
}

uint64_t arrayToReversed(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{toObject(Value(thisBits), "toReversed")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    const uint64_t len = anyLengthOf(self);
    if (!rtCheckNewArrayLength(len)) return Value::fromUndefined().rawBits();
    Rooted<Value> out{newArray()};
    for (uint64_t i = 0; i < len; ++i) {
        Rooted<Value> elem{rtArrayLikeGetElement(self, len - 1 - i)};
        appendTo(out, elem);
    }
    return out.get().rawBits();
}

uint64_t arrayToSpliced(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{toObject(Value(thisBits), "toSpliced")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    const uint64_t len = anyLengthOf(self);
    const uint64_t start =
        args.count() > 0 ? relativeIndex(toInteger(rtToNumber(args[0])), len) : 0;
    uint64_t deleteCount = 0;
    if (args.count() == 1) {
        deleteCount = len - start;
    } else if (args.count() > 1) {
        double dc = toInteger(rtToNumber(args[1]));
        if (dc < 0) dc = 0;
        const double most = static_cast<double>(len - start);
        deleteCount = static_cast<uint64_t>(dc < most ? dc : most);
    }
    const uint32_t insertCount = args.count() > 2 ? args.count() - 2 : 0;
    const uint64_t newLen = len + insertCount - deleteCount;
    if (static_cast<double>(newLen) > kMaxArrayLikeLength) {
        return rtThrowTypeError("Array.prototype.toSpliced: length exceeds maximum").rawBits();
    }
    if (!rtCheckNewArrayLength(newLen)) return Value::fromUndefined().rawBits();

    Rooted<Value> out{newArray()};
    for (uint64_t i = 0; i < start; ++i) {
        Rooted<Value> elem{rtArrayLikeGetElement(self, i)};
        appendTo(out, elem);
    }
    for (uint32_t i = 0; i < insertCount; ++i) {
        Rooted<Value> elem{args[i + 2]};
        appendTo(out, elem);
    }
    for (uint64_t i = start + deleteCount; i < len; ++i) {
        Rooted<Value> elem{rtArrayLikeGetElement(self, i)};
        appendTo(out, elem);
    }
    return out.get().rawBits();
}

uint64_t arrayWith(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{toObject(Value(thisBits), "with")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    const uint64_t len = anyLengthOf(self);
    double rel = toInteger(rtToNumber(args[0]));
    double k = rel >= 0 ? rel : static_cast<double>(len) + rel;
    if (k < 0 || k >= static_cast<double>(len)) {
        return rtThrowRangeError("Invalid index").rawBits();
    }
    if (!rtCheckNewArrayLength(len)) return Value::fromUndefined().rawBits();
    const auto targetIdx = static_cast<uint64_t>(k);
    Rooted<Value> val{args[1]};
    Rooted<Value> out{newArray()};
    for (uint64_t i = 0; i < len; ++i) {
        if (i == targetIdx) {
            appendTo(out, val);
        } else {
            Rooted<Value> elem{rtArrayLikeGetElement(self, i)};
            appendTo(out, elem);
        }
    }
    return out.get().rawBits();
}

// 23.1.3.32 Array.prototype.toLocaleString: each element's own
// `toLocaleString`, joined with the list separator, which is a comma.
uint64_t rtArrayToLocaleStringBuiltin(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{toObject(Value(thisBits), "toLocaleString")};
    if (self.get().isUndefined()) return Value::fromUndefined().rawBits();
    const uint64_t len = anyLengthOf(self);
    Rooted<Value> key{rtMakeString("toLocaleString")};
    JoinBuffer result;
    for (uint64_t i = 0; i < len; ++i) {
        if (i > 0) result.appendComma();
        Rooted<Value> elem{rtArrayLikeGetElement(self, i)};
        if (elem.get().isNull() || elem.get().isUndefined()) continue;
        Rooted<Value> method{Value(bronze_elem_get(elem.get().rawBits(), key.get().rawBits()))};
        if (!isCallable(method.get())) {
            return rtThrowTypeError("toLocaleString is not a function").rawBits();
        }
        Rooted<Value> said{
            Value(bronze_dynamic_call(method.get().rawBits(), elem.get().rawBits(), 0, nullptr))};
        Rooted<Value> text{rtValueToString(said.get())};
        result.append(text.get().asString<StringHeader>());
    }
    return result.finish().rawBits();
}

uint64_t rtArrayToStringBuiltin(uint64_t, uint64_t thisBits, uint32_t argc,
                                const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (self.get().isNull() || self.get().isUndefined()) {
        return rtThrowTypeError("Cannot convert undefined or null to object").rawBits();
    }
    Rooted<Value> joinKey{rtMakeString("join")};
    Value joinMethod = Value::fromUndefined();
    if (isArray(self.get()) && self.get().asObject<ArrayHeader>()->isBare()) {
        joinMethod = rtNativeFunction(arrayJoin, 0, "join", 1);
    } else if (self.get().isObject()) {
        // 23.1.3.36 step 2 is Get(array, "join") — for a typed array that is
        // the ordinary walk to `%TypedArray%.prototype.join`, or to whatever a
        // subclass put in its way. Through the generic funnel, which knows
        // every receiver kind — a function, a proxy — where a direct shape read
        // would trust a header this call has not checked.
        joinMethod = Value(bronze_elem_get(self.get().rawBits(), joinKey.get().rawBits()));
    }
    if (isCallable(joinMethod)) {
        return bronze_dynamic_call(joinMethod.rawBits(), self.get().rawBits(), 0, nullptr);
    }
    return rtObjectProtoToString(0, self.get().rawBits(), 0, nullptr);
}

}  // namespace bronze::runtime

#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/iterator.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandUrlSearchParams = 9007199254740931.0;

namespace UspSlot {
// Pairs is a flat Array [k0, v0, k1, v1, ...]; UrlObj is linked URL or undefined.
enum : uint32_t { Brand, Pairs, UrlObj, kCount };
}

bool isUsp(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == UspSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandUrlSearchParams).rawBits();
}

inline Value getSlot(Rooted<Value>& o, uint32_t s) noexcept {
    return o.get().asObject<ObjectHeader>()->internalSlot(s);
}
inline void setSlot(Rooted<Value>& o, uint32_t s, Value v) noexcept {
    o.get().asObject<ObjectHeader>()->setInternalSlot(s, v);
}

std::string toStdString(Value v) {
    Rooted<Value> s{rtValueToString(v)};
    return rtUtf8Chars(s.get().asString<StringHeader>());
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string formDecode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '+') {
            out.push_back(' ');
        } else if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hexVal(in[i + 1]);
            const int lo = hexVal(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            out.push_back('%');
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string formEncode(std::string_view in) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (c == ' ') {
            out.push_back('+');
        } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '*' || c == '-' || c == '.' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0xFu]);
        }
    }
    return out;
}

void uspPushPair(Rooted<Value>& pairsArr, const std::string& k, const std::string& v) {
    Rooted<Value> kv{rtMakeString(k)};
    Rooted<Value> vv{rtMakeString(v)};
    const uint32_t idx = pairsArr.get().asObject<ArrayHeader>()->length;
    pairsArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, kv);
    pairsArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 1, vv);
}

void uspParseQueryInto(Rooted<Value>& pairsArr, std::string_view q) {
    if (!q.empty() && q[0] == '?') q = q.substr(1);
    size_t i = 0;
    while (i < q.size()) {
        size_t amp = q.find('&', i);
        std::string_view part =
            (amp == std::string_view::npos) ? q.substr(i) : q.substr(i, amp - i);
        if (!part.empty()) {
            size_t eq = part.find('=');
            if (eq == std::string_view::npos) {
                uspPushPair(pairsArr, formDecode(part), "");
            } else {
                uspPushPair(pairsArr, formDecode(part.substr(0, eq)),
                            formDecode(part.substr(eq + 1)));
            }
        }
        if (amp == std::string_view::npos) break;
        i = amp + 1;
    }
}

std::string uspSerialize(Rooted<Value>& usp) {
    Rooted<Value> pairs{getSlot(usp, UspSlot::Pairs)};
    const auto* arr = pairs.get().asObject<ArrayHeader>();
    std::string out;
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        if (i > 0) out.push_back('&');
        out += formEncode(rtUtf8Chars(arr->getElem(i).asString<StringHeader>()));
        out.push_back('=');
        out += formEncode(rtUtf8Chars(arr->getElem(i + 1).asString<StringHeader>()));
    }
    return out;
}

void uspSyncToUrl(Rooted<Value>& usp) {
    Rooted<Value> urlObj{getSlot(usp, UspSlot::UrlObj)};
    if (!urlObj.get().isObject()) return;
    syncUrlSearchFromParams(urlObj, uspSerialize(usp));
}

uint64_t uspCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> noUrl{Value::fromUndefined()};
    Rooted<Value> self{createLinkedUrlSearchParams(noUrl, "")};
    if (argc == 0 || args[0].isUndefined()) return self.get().rawBits();

    Rooted<Value> pairs{getSlot(self, UspSlot::Pairs)};
    Rooted<Value> init{args[0]};
    if (init.get().isString()) {
        uspParseQueryInto(pairs, rtUtf8Chars(init.get().asString<StringHeader>()));
        return self.get().rawBits();
    }
    if (isUsp(init.get())) {
        Rooted<Value> src{getSlot(init, UspSlot::Pairs)};
        const uint32_t len = src.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i + 1 < len; i += 2) {
            const uint32_t dst = pairs.get().asObject<ArrayHeader>()->length;
            Rooted<Value> k{src.get().asObject<ArrayHeader>()->getElem(i)};
            Rooted<Value> v{src.get().asObject<ArrayHeader>()->getElem(i + 1)};
            pairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
            pairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, v);
        }
        return self.get().rawBits();
    }
    if (init.get().isObject()) {
        Rooted<Value> symIt{Value::fromSymbol(rtSymbolIterator())};
        Rooted<Value> iterMethod{Value(bronze_elem_get(init.get().rawBits(), symIt.get().rawBits()))};
        if (rtIsCallableValue(iterMethod.get())) {
            Rooted<Value> rec{Value(bronze_iter_open(init.get().rawBits()))};
            rtCloseIteratorOnThrow(rec, [&] {
                while (bronze_iter_step(rec.get().rawBits())) {
                    Rooted<Value> entry{Value(bronze_iter_value(rec.get().rawBits()))};
                    if (!entry.get().isObject()) {
                        rtThrowTypeError("URLSearchParams pair must be iterable");
                    }
                    Rooted<Value> inner{Value(bronze_iter_open(entry.get().rawBits()))};
                    std::vector<std::string> kv;
                    rtCloseIteratorOnThrow(inner, [&] {
                        while (bronze_iter_step(inner.get().rawBits())) {
                            kv.push_back(toStdString(Value(bronze_iter_value(inner.get().rawBits()))));
                        }
                    });
                    if (kv.size() != 2) {
                        rtThrowTypeError("URLSearchParams pair must have exactly 2 elements");
                    }
                    uspPushPair(pairs, kv[0], kv[1]);
                }
            });
            return self.get().rawBits();
        }
        Rooted<Value> keysArr{Value(bronze_object_keys(init.get().rawBits()))};
        const uint32_t klen = keysArr.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i < klen; ++i) {
            Rooted<Value> k{keysArr.get().asObject<ArrayHeader>()->getElem(i)};
            Rooted<Value> v{Value(bronze_elem_get(init.get().rawBits(), k.get().rawBits()))};
            uspPushPair(pairs, toStdString(k.get()), toStdString(v.get()));
        }
        return self.get().rawBits();
    }
    uspParseQueryInto(pairs, toStdString(init.get()));
    return self.get().rawBits();
}

uint64_t uspAppend(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 2) return rtThrowTypeError("URLSearchParams.append requires 2 arguments").rawBits();
    Rooted<Value> pairs{getSlot(self, UspSlot::Pairs)};
    uspPushPair(pairs, toStdString(args[0]), toStdString(args[1]));
    uspSyncToUrl(self);
    return Value::fromUndefined().rawBits();
}

uint64_t uspDelete(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("URLSearchParams.delete requires 1 argument").rawBits();
    const std::string name = toStdString(args[0]);
    const bool hasVal = (argc >= 2 && !args[1].isUndefined());
    const std::string valFilter = hasVal ? toStdString(args[1]) : std::string();
    Rooted<Value> oldPairs{getSlot(self, UspSlot::Pairs)};
    Rooted<Value> newPairs{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    const uint32_t len = oldPairs.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{oldPairs.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{oldPairs.get().asObject<ArrayHeader>()->getElem(i + 1)};
        if (rtUtf8Chars(k.get().asString<StringHeader>()) == name &&
            (!hasVal || rtUtf8Chars(v.get().asString<StringHeader>()) == valFilter)) {
            continue;
        }
        const uint32_t dst = newPairs.get().asObject<ArrayHeader>()->length;
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, v);
    }
    setSlot(self, UspSlot::Pairs, newPairs.get());
    uspSyncToUrl(self);
    return Value::fromUndefined().rawBits();
}

uint64_t uspGet(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("URLSearchParams.get requires 1 argument").rawBits();
    const std::string name = toStdString(args[0]);
    const auto* arr = getSlot(self, UspSlot::Pairs).asObject<ArrayHeader>();
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        if (rtUtf8Chars(arr->getElem(i).asString<StringHeader>()) == name) {
            return arr->getElem(i + 1).rawBits();
        }
    }
    return Value::fromNull().rawBits();
}

uint64_t uspGetAll(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("URLSearchParams.getAll requires 1 argument").rawBits();
    const std::string name = toStdString(args[0]);
    Rooted<Value> pairs{getSlot(self, UspSlot::Pairs)};
    Rooted<Value> out{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    const uint32_t len = pairs.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{pairs.get().asObject<ArrayHeader>()->getElem(i)};
        if (rtUtf8Chars(k.get().asString<StringHeader>()) == name) {
            Rooted<Value> v{pairs.get().asObject<ArrayHeader>()->getElem(i + 1)};
            const uint32_t dst = out.get().asObject<ArrayHeader>()->length;
            out.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, v);
        }
    }
    return out.get().rawBits();
}

uint64_t uspHas(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("URLSearchParams.has requires 1 argument").rawBits();
    const std::string name = toStdString(args[0]);
    const bool hasVal = (argc >= 2 && !args[1].isUndefined());
    const std::string valFilter = hasVal ? toStdString(args[1]) : std::string();
    const auto* arr = getSlot(self, UspSlot::Pairs).asObject<ArrayHeader>();
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        if (rtUtf8Chars(arr->getElem(i).asString<StringHeader>()) == name &&
            (!hasVal || rtUtf8Chars(arr->getElem(i + 1).asString<StringHeader>()) == valFilter)) {
            return Value::fromBool(true).rawBits();
        }
    }
    return Value::fromBool(false).rawBits();
}

uint64_t uspSet(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 2) return rtThrowTypeError("URLSearchParams.set requires 2 arguments").rawBits();
    const std::string name = toStdString(args[0]);
    const std::string val = toStdString(args[1]);
    Rooted<Value> oldPairs{getSlot(self, UspSlot::Pairs)};
    Rooted<Value> newPairs{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    bool replaced = false;
    const uint32_t len = oldPairs.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{oldPairs.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{oldPairs.get().asObject<ArrayHeader>()->getElem(i + 1)};
        if (rtUtf8Chars(k.get().asString<StringHeader>()) == name) {
            if (!replaced) {
                uspPushPair(newPairs, name, val);
                replaced = true;
            }
            continue;
        }
        const uint32_t dst = newPairs.get().asObject<ArrayHeader>()->length;
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, v);
    }
    if (!replaced) uspPushPair(newPairs, name, val);
    setSlot(self, UspSlot::Pairs, newPairs.get());
    uspSyncToUrl(self);
    return Value::fromUndefined().rawBits();
}

uint64_t uspSort(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    Rooted<Value> pairs{getSlot(self, UspSlot::Pairs)};
    const auto* arr = pairs.get().asObject<ArrayHeader>();
    std::vector<std::pair<std::vector<uint16_t>, std::pair<std::string, std::string>>> items;
    items.reserve(arr->length / 2);
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        const auto* ks = arr->getElem(i).asString<StringHeader>();
        items.push_back(
            {rtStringUnits(ks),
             {rtUtf8Chars(ks), rtUtf8Chars(arr->getElem(i + 1).asString<StringHeader>())}});
    }
    std::stable_sort(items.begin(), items.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    Rooted<Value> sorted{
        Value::fromObject(ArrayHeader::create(rtHeap(), static_cast<uint32_t>(items.size() * 2)))};
    for (const auto& it : items) uspPushPair(sorted, it.second.first, it.second.second);
    setSlot(self, UspSlot::Pairs, sorted.get());
    uspSyncToUrl(self);
    return Value::fromUndefined().rawBits();
}

uint64_t uspToString(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    return rtMakeString(uspSerialize(self)).rawBits();
}

uint64_t uspSizeGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    const uint32_t len = getSlot(self, UspSlot::Pairs).asObject<ArrayHeader>()->length;
    return Value::fromDouble(static_cast<double>(len / 2)).rawBits();
}

uint64_t uspForEach(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!isUsp(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1 || !rtIsCallableValue(args[0])) {
        return rtThrowTypeError("URLSearchParams.forEach callback must be callable").rawBits();
    }
    Rooted<Value> cb{args[0]};
    Rooted<Value> thisArg{argc >= 2 ? args[1] : Value::fromUndefined()};
    for (uint32_t idx = 0;; idx += 2) {
        Rooted<Value> pairs{getSlot(self, UspSlot::Pairs)};
        if (idx + 1 >= pairs.get().asObject<ArrayHeader>()->length) break;
        Rooted<Value> k{pairs.get().asObject<ArrayHeader>()->getElem(idx)};
        Rooted<Value> v{pairs.get().asObject<ArrayHeader>()->getElem(idx + 1)};
        RootedBlock callArgs(3);
        callArgs.set(0, v.get());
        callArgs.set(1, k.get());
        callArgs.set(2, self.get());
        bronze_dynamic_call(cb.get().rawBits(), thisArg.get().rawBits(), 3, callArgs.data());
    }
    return Value::fromUndefined().rawBits();
}

Value uspMakeIter(Rooted<Value>& self, int mode) {
    Rooted<Value> pairs{getSlot(self, UspSlot::Pairs)};
    const uint32_t len = pairs.get().asObject<ArrayHeader>()->length;
    Rooted<Value> items{Value::fromObject(ArrayHeader::create(rtHeap(), len / 2))};
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{pairs.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{pairs.get().asObject<ArrayHeader>()->getElem(i + 1)};
        const uint32_t dst = items.get().asObject<ArrayHeader>()->length;
        if (mode == 0) {
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
        } else if (mode == 1) {
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, v);
        } else {
            Rooted<Value> pair{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
            pair.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, k);
            pair.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, v);
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, pair);
        }
    }
    return makeWebArrayIterator(items);
}

uint64_t uspKeys(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUsp(s.get()) ? uspMakeIter(s, 0).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t uspValues(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUsp(s.get()) ? uspMakeIter(s, 1).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t uspEntries(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isUsp(s.get()) ? uspMakeIter(s, 2).rawBits()
                          : rtThrowTypeError("Illegal invocation").rawBits();
}

}  // namespace

Value createLinkedUrlSearchParams(Rooted<Value>& linkedUrl, std::string_view initialQuery) {
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(),
        webBuiltins().urlSearchParamsCtor.asObject<FunctionHeader>()->instance_shape,
        UspSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> pairs{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    setSlot(self, UspSlot::Brand, Value::fromDouble(kBrandUrlSearchParams));
    setSlot(self, UspSlot::Pairs, pairs.get());
    setSlot(self, UspSlot::UrlObj, linkedUrl.get());
    if (!initialQuery.empty()) uspParseQueryInto(pairs, initialQuery);
    return self.get();
}

void resetLinkedUrlSearchParams(Rooted<Value>& usp, std::string_view query) {
    if (!isUsp(usp.get())) return;
    Rooted<Value> fresh{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    if (!query.empty()) uspParseQueryInto(fresh, query);
    setSlot(usp, UspSlot::Pairs, fresh.get());
}

void initUrlParamsBuiltin() {
    auto& w = webBuiltins();
    buildWebClass("URLSearchParams", webSubclassable<uspCtorImpl, &WebBuiltins::urlSearchParamsCtor>,
                  0, w.urlSearchParamsCtor, w.urlSearchParamsProto);
    Rooted<Value> proto{w.urlSearchParamsProto};
    setProtoMethod(proto, "append", uspAppend, 2, 2);
    setProtoMethod(proto, "delete", uspDelete, 2, 1);
    setProtoMethod(proto, "get", uspGet, 1, 1);
    setProtoMethod(proto, "getAll", uspGetAll, 1, 1);
    setProtoMethod(proto, "has", uspHas, 2, 1);
    setProtoMethod(proto, "set", uspSet, 2, 2);
    setProtoMethod(proto, "sort", uspSort, 0, 0);
    setProtoMethod(proto, "toString", uspToString, 0, 0);
    setProtoMethod(proto, "forEach", uspForEach, 2, 1);
    setProtoMethod(proto, "keys", uspKeys, 0, 0);
    setProtoMethod(proto, "values", uspValues, 0, 0);
    setProtoMethod(proto, "entries", uspEntries, 0, 0);
    setProtoSymbolMethod(proto, Value::fromSymbol(rtSymbolIterator()), uspEntries, 0, "entries", 0);
    setProtoGetter(proto, "size", uspSizeGetter);
    w.urlSearchParamsProto = proto.get();
}

}  // namespace bronze::runtime::web_detail

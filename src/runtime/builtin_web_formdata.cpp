#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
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
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandFormData = 9007199254740954.0;

namespace FdSlot {
enum : uint32_t { Brand = 0, Entries = 1, kCount = 2 };
}

std::string normalizeMimeType(const StringHeader* s) {
    const std::vector<uint16_t> units = rtStringUnits(s);
    std::string out;
    out.reserve(units.size());
    for (uint16_t u : units) {
        if (u < 0x20u || u > 0x7Eu) return "";
        char c = static_cast<char>(u);
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        out.push_back(c);
    }
    return out;
}

double nowEpochMs() {
    const auto now = std::chrono::system_clock::now();
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
}

Value createFileInstance(const std::vector<uint8_t>& bytes, const std::string& name,
                         const std::string& type, double lastModified, Shape* shape = nullptr) {
    Shape* s = shape ? shape : webBuiltins().fileCtor.asObject<FunctionHeader>()->instance_shape;
    ObjectHeader* inst = ObjectHeader::create(rtHeap(), rtArena(), s);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> backing{makeUint8Array(bytes.data(), bytes.size())};
    Rooted<Value> sizeVal{Value::fromDouble(static_cast<double>(bytes.size()))};
    Rooted<Value> typeVal{rtMakeString(type)};
    Rooted<Value> nameVal{rtMakeString(name)};
    Rooted<Value> lmVal{Value::fromDouble(lastModified)};
    setOwnProp(self, "__bronze_bytes", backing, /*enumerable=*/false);
    setOwnProp(self, "size", sizeVal, /*enumerable=*/true);
    setOwnProp(self, "type", typeVal, /*enumerable=*/true);
    setOwnProp(self, "name", nameVal, /*enumerable=*/true);
    setOwnProp(self, "lastModified", lmVal, /*enumerable=*/true);
    return self.get();
}

bool isFileObject(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    Rooted<Value> obj{v};
    std::vector<uint8_t> dummy;
    if (!readInternalBytes(obj, dummy)) return false;
    Rooted<Value> nk{rtMakeString("name")};
    auto* hdr = obj.get().asObject<ObjectHeader>();
    uint32_t slot = 0;
    return hdr->shape && hdr->shape->lookupProperty(PropertyKey::fromValue(nk.get()), slot);
}

bool isBlobLikeObject(Rooted<Value>& v, std::vector<uint8_t>& outBytes, std::string& outType) {
    if (!v.get().isObject()) return false;
    if (readInternalBytes(v, outBytes)) {
        Rooted<Value> tk{rtMakeString("type")};
        Value tv(bronze_elem_get(v.get().rawBits(), tk.get().rawBits()));
        if (tv.isString()) outType = rtUtf8Chars(tv.asString<StringHeader>());
        return true;
    }
    return false;
}

uint64_t fileCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 2) return rtThrowTypeError("File constructor requires 2 arguments").rawBits();
    std::vector<uint8_t> bytes;
    if (!args[0].isUndefined() && !args[0].isNull()) {
        Rooted<Value> parts{args[0]};
        Rooted<Value> rec{Value(bronze_iter_open(parts.get().rawBits()))};
        rtCloseIteratorOnThrow(rec, [&] {
            while (bronze_iter_step(rec.get().rawBits())) {
                Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
                if (readInternalBytes(item, bytes)) continue;
                if (appendBufferSource(item.get(), bytes)) continue;
                Rooted<Value> str{rtValueToString(item.get())};
                appendUtf8FromString(str.get().asString<StringHeader>(), bytes);
            }
        });
    }
    Rooted<Value> nameStr{rtValueToString(args[1])};
    const std::string fileName = rtUtf8Chars(nameStr.get().asString<StringHeader>());
    std::string type;
    double lastModified = nowEpochMs();
    if (argc >= 3 && args[2].isObject()) {
        Rooted<Value> opts{args[2]};
        Rooted<Value> tk{rtMakeString("type")};
        Rooted<Value> tv{Value(bronze_elem_get(opts.get().rawBits(), tk.get().rawBits()))};
        if (!tv.get().isUndefined()) {
            Rooted<Value> ts{rtValueToString(tv.get())};
            type = normalizeMimeType(ts.get().asString<StringHeader>());
        }
        Rooted<Value> lmk{rtMakeString("lastModified")};
        Rooted<Value> lmv{Value(bronze_elem_get(opts.get().rawBits(), lmk.get().rawBits()))};
        if (!lmv.get().isUndefined()) {
            const double d = rtToNumber(lmv.get());
            lastModified = std::isfinite(d) ? std::trunc(d) : 0.0;
        }
    }
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().fileCtor);
    return createFileInstance(bytes, fileName, type, lastModified, shape).rawBits();
}

// ---- FormData ---------------------------------------------------------------

bool isFormData(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == FdSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandFormData).rawBits();
}

Value normalizeFormDataEntryValue(Rooted<Value>& val, bool hasFilename, Rooted<Value>& filenameVal) {
    std::vector<uint8_t> bytes;
    std::string mime;
    if (isBlobLikeObject(val, bytes, mime)) {
        if (!hasFilename && isFileObject(val.get())) return val.get();
        std::string fname = "blob";
        if (hasFilename) {
            Rooted<Value> fs{rtValueToString(filenameVal.get())};
            fname = rtUtf8Chars(fs.get().asString<StringHeader>());
        } else if (isFileObject(val.get())) {
            Rooted<Value> nk{rtMakeString("name")};
            Value nv(bronze_elem_get(val.get().rawBits(), nk.get().rawBits()));
            if (nv.isString()) fname = rtUtf8Chars(nv.asString<StringHeader>());
        }
        return createFileInstance(bytes, fname, mime, nowEpochMs());
    }
    if (hasFilename) {
        return rtThrowTypeError("FormData: filename parameter is only valid for Blob/File values");
    }
    return rtValueToString(val.get());
}

void fdAppendPair(Rooted<Value>& self, Rooted<Value>& nameStr, Rooted<Value>& entryVal) {
    Rooted<Value> entries{self.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries)};
    const uint32_t idx = entries.get().asObject<ArrayHeader>()->length;
    entries.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, nameStr);
    entries.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 1, entryVal);
}

void populateFormDataFromDomForm(Rooted<Value>& self, Rooted<Value>& form,
                                 Rooted<Value>& submitter) {
    Rooted<Value> elemsKey{rtMakeString("elements")};
    Rooted<Value> elems{Value(bronze_elem_get(form.get().rawBits(), elemsKey.get().rawBits()))};
    if (!elems.get().isObject()) return;
    Rooted<Value> lenKey{rtMakeString("length")};
    const double lenD =
        rtToNumber(Value(bronze_elem_get(elems.get().rawBits(), lenKey.get().rawBits())));
    const uint32_t len = (std::isfinite(lenD) && lenD > 0.0) ? static_cast<uint32_t>(lenD) : 0;

    auto getStrProp = [](Rooted<Value>& obj, const char* k) -> std::string {
        Rooted<Value> pk{rtMakeString(k)};
        Value v(bronze_elem_get(obj.get().rawBits(), pk.get().rawBits()));
        if (v.isUndefined() || v.isNull()) return "";
        Rooted<Value> s{rtValueToString(v)};
        return rtUtf8Chars(s.get().asString<StringHeader>());
    };
    auto getBoolProp = [](Rooted<Value>& obj, const char* k) -> bool {
        Rooted<Value> pk{rtMakeString(k)};
        return bronze_truthy(bronze_elem_get(obj.get().rawBits(), pk.get().rawBits())) != 0;
    };

    for (uint32_t i = 0; i < len; ++i) {
        Rooted<Value> idxVal{Value::fromDouble(static_cast<double>(i))};
        Rooted<Value> el{Value(bronze_elem_get(elems.get().rawBits(), idxVal.get().rawBits()))};
        if (!el.get().isObject() || getBoolProp(el, "disabled")) continue;
        const std::string name = getStrProp(el, "name");
        if (name.empty()) continue;
        std::string tag = getStrProp(el, "tagName");
        for (char& c : tag) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
        }
        std::string type = getStrProp(el, "type");
        for (char& c : type) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        }
        if (tag == "BUTTON" || (tag == "INPUT" && (type == "submit" || type == "image" ||
                                                   type == "button" || type == "reset"))) {
            if (el.get().rawBits() != submitter.get().rawBits()) continue;
        }
        if (tag == "INPUT" && (type == "checkbox" || type == "radio")) {
            if (!getBoolProp(el, "checked")) continue;
            Rooted<Value> nk{rtMakeString(name)};
            std::string val = getStrProp(el, "value");
            if (val.empty()) val = "on";
            Rooted<Value> vv{rtMakeString(val)};
            fdAppendPair(self, nk, vv);
            continue;
        }
        if (tag == "SELECT") {
            Rooted<Value> optK{rtMakeString("options")};
            Rooted<Value> opts{Value(bronze_elem_get(el.get().rawBits(), optK.get().rawBits()))};
            if (opts.get().isObject()) {
                const double olD = rtToNumber(
                    Value(bronze_elem_get(opts.get().rawBits(), lenKey.get().rawBits())));
                const uint32_t olen =
                    (std::isfinite(olD) && olD > 0.0) ? static_cast<uint32_t>(olD) : 0;
                for (uint32_t j = 0; j < olen; ++j) {
                    Rooted<Value> jv{Value::fromDouble(static_cast<double>(j))};
                    Rooted<Value> opt{
                        Value(bronze_elem_get(opts.get().rawBits(), jv.get().rawBits()))};
                    if (opt.get().isObject() && getBoolProp(opt, "selected") &&
                        !getBoolProp(opt, "disabled")) {
                        Rooted<Value> nk{rtMakeString(name)};
                        Rooted<Value> vv{rtMakeString(getStrProp(opt, "value"))};
                        fdAppendPair(self, nk, vv);
                    }
                }
            }
            continue;
        }
        if (tag == "INPUT" || tag == "TEXTAREA" || tag == "BUTTON") {
            Rooted<Value> nk{rtMakeString(name)};
            Rooted<Value> vv{rtMakeString(getStrProp(el, "value"))};
            fdAppendPair(self, nk, vv);
        }
    }
}

Value createEmptyFormData(Shape* customShape = nullptr) {
    Shape* shape =
        customShape ? customShape : webBuiltins().formDataCtor.asObject<FunctionHeader>()->instance_shape;
    ObjectHeader* inst =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, FdSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> entries{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    self.get().asObject<ObjectHeader>()->setInternalSlot(FdSlot::Brand,
                                                         Value::fromDouble(kBrandFormData));
    self.get().asObject<ObjectHeader>()->setInternalSlot(FdSlot::Entries, entries.get());
    return self.get();
}

uint64_t formDataCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().formDataCtor);
    Rooted<Value> self{createEmptyFormData(shape)};
    if (argc >= 1 && !args[0].isUndefined()) {
        if (!args[0].isObject()) {
            return rtThrowTypeError("FormData constructor argument must be a form element")
                .rawBits();
        }
        Rooted<Value> form{args[0]};
        Rooted<Value> submitter{argc >= 2 ? args[1] : Value::fromUndefined()};
        populateFormDataFromDomForm(self, form, submitter);
    }
    return self.get().rawBits();
}

uint64_t fdAppend(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isFormData(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc < 2) return rtThrowTypeError("FormData.prototype.append requires 2 arguments").rawBits();
    Rooted<Value> nameStr{rtValueToString(args[0])};
    Rooted<Value> val{args[1]};
    Rooted<Value> fname{argc >= 3 ? args[2] : Value::fromUndefined()};
    Rooted<Value> norm{normalizeFormDataEntryValue(val, argc >= 3 && !args[2].isUndefined(), fname)};
    fdAppendPair(self, nameStr, norm);
    return Value::fromUndefined().rawBits();
}

uint64_t fdDelete(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isFormData(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc < 1) return rtThrowTypeError("FormData.prototype.delete requires 1 argument").rawBits();
    Rooted<Value> target{rtValueToString(args[0])};
    const std::string targetUtf8 = rtUtf8Chars(target.get().asString<StringHeader>());
    Rooted<Value> oldArr{self.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries)};
    Rooted<Value> newArr{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    const uint32_t len = oldArr.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{oldArr.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{oldArr.get().asObject<ArrayHeader>()->getElem(i + 1)};
        if (rtUtf8Chars(k.get().asString<StringHeader>()) == targetUtf8) continue;
        const uint32_t dst = newArr.get().asObject<ArrayHeader>()->length;
        newArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
        newArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, v);
    }
    self.get().asObject<ObjectHeader>()->setInternalSlot(FdSlot::Entries, newArr.get());
    return Value::fromUndefined().rawBits();
}

uint64_t fdGet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isFormData(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc < 1) return rtThrowTypeError("FormData.prototype.get requires 1 argument").rawBits();
    Rooted<Value> target{rtValueToString(args[0])};
    const std::string targetUtf8 = rtUtf8Chars(target.get().asString<StringHeader>());
    const auto* arr =
        self.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries).asObject<ArrayHeader>();
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        if (rtUtf8Chars(arr->getElem(i).asString<StringHeader>()) == targetUtf8) {
            return arr->getElem(i + 1).rawBits();
        }
    }
    return Value::fromNull().rawBits();
}

uint64_t fdGetAll(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isFormData(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc < 1) return rtThrowTypeError("FormData.prototype.getAll requires 1 argument").rawBits();
    Rooted<Value> target{rtValueToString(args[0])};
    const std::string targetUtf8 = rtUtf8Chars(target.get().asString<StringHeader>());
    Rooted<Value> src{self.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries)};
    Rooted<Value> out{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    const uint32_t len = src.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Value k = src.get().asObject<ArrayHeader>()->getElem(i);
        if (rtUtf8Chars(k.asString<StringHeader>()) == targetUtf8) {
            Rooted<Value> v{src.get().asObject<ArrayHeader>()->getElem(i + 1)};
            const uint32_t dst = out.get().asObject<ArrayHeader>()->length;
            out.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, v);
        }
    }
    return out.get().rawBits();
}

uint64_t fdHas(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isFormData(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc < 1) return rtThrowTypeError("FormData.prototype.has requires 1 argument").rawBits();
    Rooted<Value> target{rtValueToString(args[0])};
    const std::string targetUtf8 = rtUtf8Chars(target.get().asString<StringHeader>());
    const auto* arr =
        self.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries).asObject<ArrayHeader>();
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        if (rtUtf8Chars(arr->getElem(i).asString<StringHeader>()) == targetUtf8) {
            return Value::fromBool(true).rawBits();
        }
    }
    return Value::fromBool(false).rawBits();
}

uint64_t fdSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isFormData(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc < 2) return rtThrowTypeError("FormData.prototype.set requires 2 arguments").rawBits();
    Rooted<Value> nameStr{rtValueToString(args[0])};
    const std::string targetUtf8 = rtUtf8Chars(nameStr.get().asString<StringHeader>());
    Rooted<Value> val{args[1]};
    Rooted<Value> fname{argc >= 3 ? args[2] : Value::fromUndefined()};
    Rooted<Value> norm{normalizeFormDataEntryValue(val, argc >= 3 && !args[2].isUndefined(), fname)};

    Rooted<Value> oldArr{self.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries)};
    Rooted<Value> newArr{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    bool replaced = false;
    const uint32_t len = oldArr.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{oldArr.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{oldArr.get().asObject<ArrayHeader>()->getElem(i + 1)};
        if (rtUtf8Chars(k.get().asString<StringHeader>()) == targetUtf8) {
            if (!replaced) {
                const uint32_t dst = newArr.get().asObject<ArrayHeader>()->length;
                newArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, nameStr);
                newArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, norm);
                replaced = true;
            }
            continue;
        }
        const uint32_t dst = newArr.get().asObject<ArrayHeader>()->length;
        newArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
        newArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, v);
    }
    if (!replaced) {
        const uint32_t dst = newArr.get().asObject<ArrayHeader>()->length;
        newArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, nameStr);
        newArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, norm);
    }
    self.get().asObject<ObjectHeader>()->setInternalSlot(FdSlot::Entries, newArr.get());
    return Value::fromUndefined().rawBits();
}

uint64_t fdForEach(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    RootedArgs args{argc, argv};
    if (!isFormData(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    if (argc < 1 || !rtIsCallableValue(args[0])) {
        return rtThrowTypeError("FormData.prototype.forEach requires a callable callback").rawBits();
    }
    Rooted<Value> cb{args[0]};
    Rooted<Value> thisArg{argc >= 2 ? args[1] : Value::fromUndefined()};
    Rooted<Value> src{self.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries)};
    const uint32_t len = src.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        RootedBlock callArgs(3);
        callArgs.set(0, src.get().asObject<ArrayHeader>()->getElem(i + 1));
        callArgs.set(1, src.get().asObject<ArrayHeader>()->getElem(i));
        callArgs.set(2, self.get());
        bronze_dynamic_call(cb.get().rawBits(), thisArg.get().rawBits(), 3, callArgs.data());
    }
    return Value::fromUndefined().rawBits();
}

uint64_t fdIterHelper(uint64_t t, int mode) {
    Rooted<Value> self{Value(t)};
    if (!isFormData(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    Rooted<Value> src{self.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries)};
    const uint32_t len = src.get().asObject<ArrayHeader>()->length;
    Rooted<Value> items{Value::fromObject(ArrayHeader::create(rtHeap(), len / 2))};
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{src.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{src.get().asObject<ArrayHeader>()->getElem(i + 1)};
        const uint32_t dst = items.get().asObject<ArrayHeader>()->length;
        if (mode == 0) {
            Rooted<Value> pair{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
            pair.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, k);
            pair.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, v);
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, pair);
        } else if (mode == 1) {
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
        } else {
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, v);
        }
    }
    return makeWebArrayIterator(items).rawBits();
}

uint64_t fdEntries(uint64_t, uint64_t t, uint32_t, const uint64_t*) { return fdIterHelper(t, 0); }
uint64_t fdKeys(uint64_t, uint64_t t, uint32_t, const uint64_t*) { return fdIterHelper(t, 1); }
uint64_t fdValues(uint64_t, uint64_t t, uint32_t, const uint64_t*) { return fdIterHelper(t, 2); }

std::string escapeMultipartParam(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\r') out += "%0D";
        else if (c == '\n') out += "%0A";
        else if (c == '"') out += "%22";
        else out.push_back(c);
    }
    return out;
}

std::string urlDecodeComponent(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        return -1;
    };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out.push_back(' ');
        } else if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex(s[i + 1]);
            const int lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            out.push_back(s[i]);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string extractHeaderParam(std::string_view header, std::string_view paramName) {
    std::string needle = std::string(paramName) + "=";
    size_t pos = header.find(needle);
    if (pos == std::string_view::npos) return "";
    pos += needle.size();
    if (pos < header.size() && header[pos] == '"') {
        ++pos;
        const size_t end = header.find('"', pos);
        if (end == std::string_view::npos) return std::string(header.substr(pos));
        return std::string(header.substr(pos, end - pos));
    }
    size_t end = header.find_first_of("; \t\r\n", pos);
    return std::string(header.substr(pos, end == std::string_view::npos ? end : end - pos));
}

}  // namespace

bool isFormDataObject(Value v) noexcept { return isFormData(v); }

bool serializeFormDataBody(Rooted<Value>& fd, std::vector<uint8_t>& outBytes,
                           std::string& outContentType) {
    if (!isFormData(fd.get())) return false;
    static constexpr const char* kBoundary = "----BronzeFormBoundary7MA4YWxkTrZu0gW";
    outContentType = std::string("multipart/form-data; boundary=") + kBoundary;
    outBytes.clear();

    auto appendStr = [&](std::string_view s) {
        outBytes.insert(outBytes.end(), reinterpret_cast<const uint8_t*>(s.data()),
                        reinterpret_cast<const uint8_t*>(s.data()) + s.size());
    };

    Rooted<Value> entries{fd.get().asObject<ObjectHeader>()->internalSlot(FdSlot::Entries)};
    const uint32_t len = entries.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{entries.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{entries.get().asObject<ArrayHeader>()->getElem(i + 1)};
        const std::string name = escapeMultipartParam(rtUtf8Chars(k.get().asString<StringHeader>()));
        appendStr("--");
        appendStr(kBoundary);
        appendStr("\r\nContent-Disposition: form-data; name=\"");
        appendStr(name);
        appendStr("\"");

        std::vector<uint8_t> fbytes;
        std::string ftype;
        if (isBlobLikeObject(v, fbytes, ftype)) {
            std::string fname = "blob";
            Rooted<Value> nk{rtMakeString("name")};
            Value nv(bronze_elem_get(v.get().rawBits(), nk.get().rawBits()));
            if (nv.isString()) fname = rtUtf8Chars(nv.asString<StringHeader>());
            appendStr("; filename=\"");
            appendStr(escapeMultipartParam(fname));
            appendStr("\"\r\nContent-Type: ");
            appendStr(ftype.empty() ? "application/octet-stream" : ftype);
            appendStr("\r\n\r\n");
            outBytes.insert(outBytes.end(), fbytes.begin(), fbytes.end());
            appendStr("\r\n");
        } else {
            appendStr("\r\n\r\n");
            Rooted<Value> s{rtValueToString(v.get())};
            appendUtf8FromString(s.get().asString<StringHeader>(), outBytes);
            appendStr("\r\n");
        }
    }
    appendStr("--");
    appendStr(kBoundary);
    appendStr("--\r\n");
    return true;
}

bool parseFormDataBytes(const std::vector<uint8_t>& bytes, std::string_view contentType,
                        Rooted<Value>& outFd) {
    std::string lowerCt(contentType);
    for (char& c : lowerCt) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    Rooted<Value> fd{createEmptyFormData()};
    if (lowerCt.find("application/x-www-form-urlencoded") != std::string::npos) {
        std::string_view body(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        size_t pos = 0;
        while (pos < body.size()) {
            size_t amp = body.find('&', pos);
            std::string_view part =
                (amp == std::string_view::npos) ? body.substr(pos) : body.substr(pos, amp - pos);
            if (!part.empty()) {
                size_t eq = part.find('=');
                std::string k = urlDecodeComponent(eq == std::string_view::npos ? part : part.substr(0, eq));
                std::string v =
                    eq == std::string_view::npos ? "" : urlDecodeComponent(part.substr(eq + 1));
                Rooted<Value> kv{rtMakeString(k)};
                Rooted<Value> vv{rtMakeString(v)};
                fdAppendPair(fd, kv, vv);
            }
            if (amp == std::string_view::npos) break;
            pos = amp + 1;
        }
        outFd.set(fd.get());
        return true;
    }
    if (lowerCt.find("multipart/form-data") != std::string::npos) {
        const std::string boundary = extractHeaderParam(contentType, "boundary");
        if (boundary.empty()) return false;
        const std::string delim = "--" + boundary;
        std::string_view body(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        size_t pos = body.find(delim);
        if (pos == std::string_view::npos) return false;
        while (pos != std::string_view::npos) {
            pos += delim.size();
            if (pos + 2 <= body.size() && body.substr(pos, 2) == "--") break;
            if (pos + 2 <= body.size() && body.substr(pos, 2) == "\r\n") pos += 2;
            const size_t next = body.find("\r\n" + delim, pos);
            if (next == std::string_view::npos) break;
            const std::string_view part = body.substr(pos, next - pos);
            const size_t hdrEnd = part.find("\r\n\r\n");
            if (hdrEnd != std::string_view::npos) {
                const std::string_view hdrs = part.substr(0, hdrEnd);
                const std::string_view payload = part.substr(hdrEnd + 4);
                const std::string name = extractHeaderParam(hdrs, "name");
                const bool hasFilename = hdrs.find("filename=") != std::string_view::npos;
                if (!name.empty()) {
                    Rooted<Value> nk{rtMakeString(name)};
                    if (hasFilename) {
                        const std::string fname = extractHeaderParam(hdrs, "filename");
                        std::string mime = "application/octet-stream";
                        size_t ctPos = hdrs.find("Content-Type:");
                        if (ctPos == std::string_view::npos) ctPos = hdrs.find("content-type:");
                        if (ctPos != std::string_view::npos) {
                            ctPos += 13;
                            while (ctPos < hdrs.size() && hdrs[ctPos] == ' ') ++ctPos;
                            size_t lineEnd = hdrs.find("\r\n", ctPos);
                            mime = std::string(hdrs.substr(
                                ctPos, lineEnd == std::string_view::npos ? lineEnd : lineEnd - ctPos));
                        }
                        std::vector<uint8_t> fbytes(
                            reinterpret_cast<const uint8_t*>(payload.data()),
                            reinterpret_cast<const uint8_t*>(payload.data()) + payload.size());
                        Rooted<Value> fileObj{createFileInstance(fbytes, fname, mime, nowEpochMs())};
                        fdAppendPair(fd, nk, fileObj);
                    } else {
                        Rooted<Value> vv{decodeUtf8ToString(
                            reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), false,
                            true)};
                        fdAppendPair(fd, nk, vv);
                    }
                }
            }
            pos = next + 2;
        }
        outFd.set(fd.get());
        return true;
    }
    return false;
}

void initFileAndFormDataBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("File", fileCtorImpl, 2, w.fileCtor, w.fileProto, w.blobProto);

    buildWebClass("FormData", formDataCtorImpl, 0, w.formDataCtor, w.formDataProto);
    {
        Rooted<Value> ctor{w.formDataCtor};
        rtEnsureFunctionProperties(ctor);
        w.formDataCtor = ctor.get();
        Rooted<Value> proto{w.formDataProto};
        setProtoMethod(proto, "append", fdAppend, 3, 2);
        setProtoMethod(proto, "delete", fdDelete, 1, 1);
        setProtoMethod(proto, "get", fdGet, 1, 1);
        setProtoMethod(proto, "getAll", fdGetAll, 1, 1);
        setProtoMethod(proto, "has", fdHas, 1, 1);
        setProtoMethod(proto, "set", fdSet, 3, 2);
        setProtoMethod(proto, "forEach", fdForEach, 2, 1);
        setProtoMethod(proto, "entries", fdEntries, 0, 0);
        setProtoMethod(proto, "keys", fdKeys, 0, 0);
        setProtoMethod(proto, "values", fdValues, 0, 0);
        setProtoSymbolMethod(proto, Value::fromSymbol(rtSymbolIterator()), fdEntries, 0, "entries",
                             0);
        w.formDataProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail

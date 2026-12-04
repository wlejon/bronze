// The `performance` namespace (High Resolution Time W3C hr-time-3 & User Timing L3).

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

struct StoredPerformanceEntry {
    std::string name;
    std::string entryType;
    double startTime = 0.0;
    double duration = 0.0;
    Value detail = Value::fromNull();
};

thread_local std::vector<StoredPerformanceEntry> t_perfEntries;
thread_local bool t_perfRootsRegistered = false;

void ensurePerfRoots() {
    if (t_perfRootsRegistered) return;
    t_perfRootsRegistered = true;
    rtHeap().add_root_source([](const Heap::RootVisitor& visit) {
        for (StoredPerformanceEntry& e : t_perfEntries) visit(e.detail);
    });
}

std::chrono::steady_clock::time_point timeOrigin() {
    static const std::chrono::steady_clock::time_point origin =
        std::chrono::steady_clock::now();
    return origin;
}

double currentPerformanceTime() {
    const auto origin = timeOrigin();
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = now >= origin ? (now - origin) : std::chrono::nanoseconds::zero();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    return static_cast<double>(ns) / 1e6;
}

double systemTimeOriginMs() {
    static const double origin_ms = []() {
        const auto now = std::chrono::system_clock::now();
        return std::chrono::duration<double, std::milli>(now.time_since_epoch()).count();
    }();
    return origin_ms;
}

Value createPerformanceEntryObject(const StoredPerformanceEntry& entry) {
    Rooted<Value> detailVal{entry.detail};
    Rooted<Value> obj{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
    obj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;

    Rooted<Value> nameKey{rtMakeString("name")};
    Rooted<Value> nameVal{rtMakeString(entry.name)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), nameKey, nameVal);

    Rooted<Value> typeKey{rtMakeString("entryType")};
    Rooted<Value> typeVal{rtMakeString(entry.entryType)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), typeKey, typeVal);

    Rooted<Value> startKey{rtMakeString("startTime")};
    Rooted<Value> startVal{Value::fromDouble(entry.startTime)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), startKey, startVal);

    Rooted<Value> durKey{rtMakeString("duration")};
    Rooted<Value> durVal{Value::fromDouble(entry.duration)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), durKey, durVal);

    Rooted<Value> detailKey{rtMakeString("detail")};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), detailKey, detailVal);

    return obj.get();
}

Value createEntryArray(const std::vector<size_t>& indices) {
    const uint32_t count = static_cast<uint32_t>(indices.size());
    Rooted<Value> arr{Value::fromObject(ArrayHeader::create(rtHeap(), count))};
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> entryObj{createPerformanceEntryObject(t_perfEntries[indices[i]])};
        arr.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, entryObj);
    }
    return arr.get();
}

Value readOptionProp(Rooted<Value>& obj, const char* name) {
    Rooted<Value> key{rtMakeString(name)};
    return Value(bronze_elem_get(obj.get().rawBits(), key.get().rawBits()));
}

bool resolveMarkOrTimestamp(Value v, double& outTime, bool& foundMark) {
    foundMark = true;
    if (v.isNumber()) {
        const double d = v.asNumber();
        if (!std::isfinite(d) || d < 0.0) {
            rtThrowTypeError("Performance timestamp must be a non-negative finite number");
            return false;
        }
        outTime = d;
        return true;
    }
    Rooted<Value> sv{rtValueToString(v)};
    const std::string markName = rtUtf8Chars(sv.get().asString<StringHeader>());
    for (auto it = t_perfEntries.rbegin(); it != t_perfEntries.rend(); ++it) {
        if (it->name == markName && it->entryType == "mark") {
            outTime = it->startTime;
            return true;
        }
    }
    foundMark = false;
    return true;
}

uint64_t performanceNow(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return Value::fromDouble(currentPerformanceTime()).rawBits();
}

uint64_t performanceToJSON(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> obj{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
    obj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;
    Rooted<Value> key{rtMakeString("timeOrigin")};
    Rooted<Value> val{Value::fromDouble(systemTimeOriginMs())};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val);
    return obj.get().rawBits();
}

uint64_t performanceMark(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    ensurePerfRoots();
    RootedArgs args{argc, argv};
    Rooted<Value> nameStr{argc > 0 ? rtValueToString(args[0]) : rtMakeString("undefined")};
    const std::string name = rtUtf8Chars(nameStr.get().asString<StringHeader>());
    double startTime = currentPerformanceTime();
    Rooted<Value> detail{Value::fromNull()};

    if (argc > 1 && !args[1].isUndefined() && !args[1].isNull()) {
        if (!args[1].isObject()) {
            return rtThrowTypeError("performance.mark options must be an object").rawBits();
        }
        Rooted<Value> opts{args[1]};
        Rooted<Value> stVal{readOptionProp(opts, "startTime")};
        if (!stVal.get().isUndefined()) {
            const double st = rtToNumber(stVal.get());
            if (!std::isfinite(st) || st < 0.0) {
                return rtThrowTypeError("performance.mark startTime cannot be negative").rawBits();
            }
            startTime = st;
        }
        Rooted<Value> dVal{readOptionProp(opts, "detail")};
        if (!dVal.get().isUndefined()) detail.set(dVal.get());
    }

    t_perfEntries.push_back(StoredPerformanceEntry{name, "mark", startTime, 0.0, detail.get()});
    return createPerformanceEntryObject(t_perfEntries.back()).rawBits();
}

uint64_t performanceMeasure(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    ensurePerfRoots();
    RootedArgs args{argc, argv};
    Rooted<Value> nameStr{argc > 0 ? rtValueToString(args[0]) : rtMakeString("undefined")};
    const std::string name = rtUtf8Chars(nameStr.get().asString<StringHeader>());
    double startTime = 0.0;
    double endTime = currentPerformanceTime();
    Rooted<Value> detail{Value::fromNull()};

    const bool hasArg1 = argc > 1 && !args[1].isUndefined();
    const bool hasArg2 = argc > 2 && !args[2].isUndefined();
    const bool isOptsDict = hasArg1 && args[1].isObject();

    if (isOptsDict) {
        if (hasArg2) {
            return rtThrowTypeError("performance.measure: endMark cannot be provided with options object")
                .rawBits();
        }
        Rooted<Value> opts{args[1]};
        Rooted<Value> dVal{readOptionProp(opts, "detail")};
        if (!dVal.get().isUndefined()) detail.set(dVal.get());

        Rooted<Value> startVal{readOptionProp(opts, "start")};
        Rooted<Value> durVal{readOptionProp(opts, "duration")};
        Rooted<Value> endVal{readOptionProp(opts, "end")};
        const bool hasStart = !startVal.get().isUndefined();
        const bool hasDur = !durVal.get().isUndefined();
        const bool hasEnd = !endVal.get().isUndefined();

        if (!hasStart && !hasEnd) {
            if (hasDur) {
                return rtThrowTypeError("performance.measure: options with duration must specify start or end")
                    .rawBits();
            }
        } else if (hasStart && hasDur && hasEnd) {
            return rtThrowTypeError("performance.measure: cannot specify start, duration, and end together")
                .rawBits();
        } else {
            double dur = 0.0;
            if (hasDur) {
                dur = rtToNumber(durVal.get());
                if (!std::isfinite(dur)) {
                    return rtThrowTypeError("performance.measure: duration must be finite").rawBits();
                }
            }
            if (hasStart) {
                bool found = true;
                if (!resolveMarkOrTimestamp(startVal.get(), startTime, found)) {
                    return Value::fromUndefined().rawBits();
                }
                if (!found) {
                    return rtThrowError(ErrorKind::SyntaxError, "Unknown performance mark in start").rawBits();
                }
            }
            if (hasEnd) {
                bool found = true;
                if (!resolveMarkOrTimestamp(endVal.get(), endTime, found)) {
                    return Value::fromUndefined().rawBits();
                }
                if (!found) {
                    return rtThrowError(ErrorKind::SyntaxError, "Unknown performance mark in end").rawBits();
                }
                if (!hasStart && hasDur) startTime = endTime - dur;
            } else if (hasDur) {
                endTime = startTime + dur;
            }
        }
    } else {
        if (hasArg1) {
            bool found = true;
            if (!resolveMarkOrTimestamp(args[1], startTime, found)) {
                return Value::fromUndefined().rawBits();
            }
            if (!found) {
                return rtThrowError(ErrorKind::SyntaxError, "Unknown performance startMark").rawBits();
            }
        }
        if (hasArg2) {
            bool found = true;
            if (!resolveMarkOrTimestamp(args[2], endTime, found)) {
                return Value::fromUndefined().rawBits();
            }
            if (!found) {
                return rtThrowError(ErrorKind::SyntaxError, "Unknown performance endMark").rawBits();
            }
        }
    }

    const double duration = endTime - startTime;
    t_perfEntries.push_back(StoredPerformanceEntry{name, "measure", startTime, duration, detail.get()});
    return createPerformanceEntryObject(t_perfEntries.back()).rawBits();
}

uint64_t performanceClearMarks(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    ensurePerfRoots();
    RootedArgs args{argc, argv};
    if (argc > 0 && !args[0].isUndefined()) {
        Rooted<Value> sv{rtValueToString(args[0])};
        const std::string name = rtUtf8Chars(sv.get().asString<StringHeader>());
        t_perfEntries.erase(std::remove_if(t_perfEntries.begin(), t_perfEntries.end(),
                                           [&](const StoredPerformanceEntry& e) {
                                               return e.entryType == "mark" && e.name == name;
                                           }),
                            t_perfEntries.end());
    } else {
        t_perfEntries.erase(std::remove_if(t_perfEntries.begin(), t_perfEntries.end(),
                                           [](const StoredPerformanceEntry& e) {
                                               return e.entryType == "mark";
                                           }),
                            t_perfEntries.end());
    }
    return Value::fromUndefined().rawBits();
}

uint64_t performanceClearMeasures(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    ensurePerfRoots();
    RootedArgs args{argc, argv};
    if (argc > 0 && !args[0].isUndefined()) {
        Rooted<Value> sv{rtValueToString(args[0])};
        const std::string name = rtUtf8Chars(sv.get().asString<StringHeader>());
        t_perfEntries.erase(std::remove_if(t_perfEntries.begin(), t_perfEntries.end(),
                                           [&](const StoredPerformanceEntry& e) {
                                               return e.entryType == "measure" && e.name == name;
                                           }),
                            t_perfEntries.end());
    } else {
        t_perfEntries.erase(std::remove_if(t_perfEntries.begin(), t_perfEntries.end(),
                                           [](const StoredPerformanceEntry& e) {
                                               return e.entryType == "measure";
                                           }),
                            t_perfEntries.end());
    }
    return Value::fromUndefined().rawBits();
}

uint64_t performanceGetEntries(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    ensurePerfRoots();
    std::vector<size_t> indices(t_perfEntries.size());
    for (size_t i = 0; i < t_perfEntries.size(); ++i) indices[i] = i;
    return createEntryArray(indices).rawBits();
}

uint64_t performanceGetEntriesByName(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    ensurePerfRoots();
    RootedArgs args{argc, argv};
    std::string name;
    if (argc > 0) {
        Rooted<Value> sv{rtValueToString(args[0])};
        name = rtUtf8Chars(sv.get().asString<StringHeader>());
    }
    std::string type;
    if (argc > 1 && !args[1].isUndefined()) {
        Rooted<Value> tv{rtValueToString(args[1])};
        type = rtUtf8Chars(tv.get().asString<StringHeader>());
    }
    std::vector<size_t> indices;
    for (size_t i = 0; i < t_perfEntries.size(); ++i) {
        if (t_perfEntries[i].name == name && (type.empty() || t_perfEntries[i].entryType == type)) {
            indices.push_back(i);
        }
    }
    return createEntryArray(indices).rawBits();
}

uint64_t performanceGetEntriesByType(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    ensurePerfRoots();
    RootedArgs args{argc, argv};
    std::string type;
    if (argc > 0) {
        Rooted<Value> tv{rtValueToString(args[0])};
        type = rtUtf8Chars(tv.get().asString<StringHeader>());
    }
    std::vector<size_t> indices;
    for (size_t i = 0; i < t_perfEntries.size(); ++i) {
        if (t_perfEntries[i].entryType == type) indices.push_back(i);
    }
    return createEntryArray(indices).rawBits();
}

using PerformanceFn = NativeMethod;

const PerformanceFn kPerformanceFunctions[] = {
    {"now", performanceNow, 0, 0},
    {"mark", performanceMark, 0, 1},
    {"measure", performanceMeasure, 0, 1},
    {"clearMarks", performanceClearMarks, 0, 0},
    {"clearMeasures", performanceClearMeasures, 0, 0},
    {"getEntries", performanceGetEntries, 0, 0},
    {"getEntriesByName", performanceGetEntriesByName, 0, 1},
    {"getEntriesByType", performanceGetEntriesByType, 0, 1},
    {"toJSON", performanceToJSON, 0, 0},
};

const char* const kPerformanceUnimplemented[] = {
    "eventCounter",
};

thread_local Value g_performanceObject = Value::fromUndefined();

}  // namespace

Value rtPerformanceNamespace() {
    if (g_performanceObject.isObject()) return g_performanceObject;
    ensurePerfRoots();

    Rooted<Value> obj{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(rtObjectPrototype())))};
    obj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;

    for (const PerformanceFn& fn : kPerformanceFunctions) {
        profileNameNative(reinterpret_cast<const void*>(fn.code), "performance", fn.name);
        Rooted<Value> key{rtMakeString(fn.name)};
        Rooted<Value> val{rtNativeFunction(fn.code, fn.arity, fn.name, fn.length)};
        obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val);
    }

    Rooted<Value> toKey{rtMakeString("timeOrigin")};
    Rooted<Value> toVal{Value::fromDouble(systemTimeOriginMs())};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), toKey, toVal);

    rtDefineToStringTag(obj, "Performance");

    g_performanceObject = obj.get();
    rtHeap().add_permanent_root(&g_performanceObject);
    return g_performanceObject;
}

bool rtPerformanceCheckMissingMember(Value obj, const std::string& key) {
    if (!g_performanceObject.isObject() ||
        obj.rawBits() != g_performanceObject.rawBits()) {
        return false;
    }
    rtCheckUnimplementedMember("performance", kPerformanceUnimplemented,
                               std::size(kPerformanceUnimplemented), key);
    return true;
}

}  // namespace bronze::runtime

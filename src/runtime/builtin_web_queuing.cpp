#include "runtime/builtin_web_internal.h"

#include <cmath>
#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandNavigator = 9007199254740960.0;
constexpr double kBrandCountQS = 9007199254740961.0;
constexpr double kBrandByteLenQS = 9007199254740962.0;

namespace NavSlot {
enum : uint32_t { Brand = 0, kCount = 1 };
}

namespace QsSlot {
enum : uint32_t { Brand = 0, HighWaterMark = 1, kCount = 2 };
}

bool hasSlotBrand(Value v, uint32_t slots, double brand) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* obj = v.asObject<ObjectHeader>();
    return obj->internalSlotCount() == slots &&
           obj->internalSlot(0).rawBits() == Value::fromDouble(brand).rawBits();
}

uint64_t navigatorCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return webIllegalConstructor("Navigator");
}

uint64_t navigatorUserAgentGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    if (!hasSlotBrand(Value(thisBits), NavSlot::kCount, kBrandNavigator)) {
        return rtThrowTypeError("Illegal invocation").rawBits();
    }
    return rtMakeString("Bronze/1.0").rawBits();
}

double extractHighWaterMark(uint32_t argc, const uint64_t* argv, const char* ctorName) {
    RootedArgs args{argc, argv};
    if (argc == 0 || !args[0].isObject()) {
        rtThrowTypeError((std::string(ctorName) + " requires an init dictionary with highWaterMark").c_str());
        return 0.0;
    }
    Rooted<Value> init{args[0]};
    Rooted<Value> key{rtMakeString("highWaterMark")};
    Rooted<Value> hwmVal{Value(bronze_elem_get(init.get().rawBits(), key.get().rawBits()))};
    if (hwmVal.get().isUndefined()) {
        rtThrowTypeError((std::string(ctorName) + ": highWaterMark is required").c_str());
        return 0.0;
    }
    return rtToNumber(hwmVal.get());
}

uint64_t countQsCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    const double hwm = extractHighWaterMark(argc, argv, "CountQueuingStrategy");
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().countQueuingStrategyCtor);
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, QsSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    inst->setInternalSlot(QsSlot::Brand, Value::fromDouble(kBrandCountQS));
    inst->setInternalSlot(QsSlot::HighWaterMark, Value::fromDouble(hwm));
    return Value::fromObject(inst).rawBits();
}

uint64_t countQsHwmGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    if (!hasSlotBrand(Value(thisBits), QsSlot::kCount, kBrandCountQS)) {
        return rtThrowTypeError("Illegal invocation").rawBits();
    }
    return Value(thisBits).asObject<ObjectHeader>()->internalSlot(QsSlot::HighWaterMark).rawBits();
}

uint64_t countQsSizeMethod(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return Value::fromDouble(1.0).rawBits();
}

uint64_t byteLenQsCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    const double hwm = extractHighWaterMark(argc, argv, "ByteLengthQueuingStrategy");
    Shape* shape = subclassShapeOr(thisBits, webBuiltins().byteLengthQueuingStrategyCtor);
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, QsSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    inst->setInternalSlot(QsSlot::Brand, Value::fromDouble(kBrandByteLenQS));
    inst->setInternalSlot(QsSlot::HighWaterMark, Value::fromDouble(hwm));
    return Value::fromObject(inst).rawBits();
}

uint64_t byteLenQsHwmGetter(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    if (!hasSlotBrand(Value(thisBits), QsSlot::kCount, kBrandByteLenQS)) {
        return rtThrowTypeError("Illegal invocation").rawBits();
    }
    return Value(thisBits).asObject<ObjectHeader>()->internalSlot(QsSlot::HighWaterMark).rawBits();
}

uint64_t byteLenQsSizeMethod(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> chunk{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> key{rtMakeString("byteLength")};
    return bronze_elem_get(chunk.get().rawBits(), key.get().rawBits());
}

}  // namespace

void initQueuingAndNavigatorBuiltins() {
    auto& w = webBuiltins();

    buildWebClass("Navigator", navigatorCtorImpl, 0, w.navigatorCtor, w.navigatorProto);
    {
        Rooted<Value> proto{w.navigatorProto};
        setProtoGetter(proto, "userAgent", navigatorUserAgentGetter);
        w.navigatorProto = proto.get();
    }
    {
        ObjectHeader* nav = ObjectHeader::createWithInternalSlots(
            rtHeap(), rtArena(), w.navigatorCtor.asObject<FunctionHeader>()->instance_shape,
            NavSlot::kCount);
        nav->header.flags = HeapKind::Plain;
        nav->setInternalSlot(NavSlot::Brand, Value::fromDouble(kBrandNavigator));
        w.navigatorObj = Value::fromObject(nav);
    }

    buildWebClass("CountQueuingStrategy", countQsCtorImpl, 1, w.countQueuingStrategyCtor,
                  w.countQueuingStrategyProto);
    {
        Rooted<Value> proto{w.countQueuingStrategyProto};
        setProtoGetter(proto, "highWaterMark", countQsHwmGetter);
        setProtoMethod(proto, "size", countQsSizeMethod, 0, 0);
        w.countQueuingStrategyProto = proto.get();
    }

    buildWebClass("ByteLengthQueuingStrategy", byteLenQsCtorImpl, 1, w.byteLengthQueuingStrategyCtor,
                  w.byteLengthQueuingStrategyProto);
    {
        Rooted<Value> proto{w.byteLengthQueuingStrategyProto};
        setProtoGetter(proto, "highWaterMark", byteLenQsHwmGetter);
        setProtoMethod(proto, "size", byteLenQsSizeMethod, 1, 1);
        w.byteLengthQueuingStrategyProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail

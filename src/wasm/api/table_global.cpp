#include "wasm/api/internal.h"

#include "runtime/rt_convert.h"

// WebAssembly.Table and WebAssembly.Global.

namespace bronze::wasm::api {

using runtime::rtThrowRangeError;
using runtime::rtThrowTypeError;

namespace {

// An enumeration value of a descriptor as its type.
ValType typeProperty(Rooted<Value>& descriptor, const char* name, const std::string& where) {
    Rooted<Value> value{get(descriptor, name)};
    Rooted<Value> string{runtime::rtValueToString(value.get())};
    ValType type = ValType::Bottom;
    if (!parseValType(utf8(string.get()), type)) {
        rtThrowTypeError(where + ": Descriptor property '" + name + "' must be a WebAssembly type");
    }
    return type;
}

// An element from an optional argument.
Slot elementOr(Value given, ValType type) {
    if (given.isUndefined() && !isNonNull(type)) return defaultSlot(type);
    Rooted<Value> value{given};
    return toSlot(value, type);
}

// ---------------------------------------------------------------- Table

// As many elements as a table may have (runtime.h, TableObject::create).
constexpr uint64_t kMaxElements = 10'000'000;

uint64_t constructTable(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Table")};
    RootedArgs args{argc, argv};
    const std::string where = "WebAssembly.Table()";
    if (!args[0].isObject()) rtThrowTypeError(where + ": Argument 0 must be a table descriptor");
    Rooted<Value> descriptor{args[0]};
    const ValType element = typeProperty(descriptor, "element", where);
    if (!isRefType(element)) {
        rtThrowTypeError(where + ": Descriptor property 'element' must be a WebAssembly reference type");
    }
    const Limits limits = readLimits(descriptor, where);
    if (limits.min > kMaxElements) {
        rtThrowRangeError(where + ": Property 'initial': value " + std::to_string(limits.min) +
                          " is above the upper bound " + std::to_string(kMaxElements));
    }
    const Slot initial = elementOr(args[1], element);
    const Pinned<TableObject> table = TableObject::create(element, limits, initial.lo);
    if (!table) rtThrowRangeError(where + ": could not allocate table");
    return wrapNew(table.get(), ClassId::Table, prototype).rawBits();
}

TableObject* tableReceiver(uint64_t self, const char* where) {
    return receiver<TableObject>(self, ClassId::Table, where);
}

uint64_t indexIn(const TableObject* table, Value given, const std::string& where) {
    const uint64_t index = toAddress(given, table->limits().is64, where + ": Argument 0");
    if (index >= table->size()) {
        rtThrowRangeError(where + ": invalid address " + std::to_string(index) + " in " +
                          valTypeName(table->element()) + " table of size " + std::to_string(table->size()));
    }
    return index;
}

void requireJsElements(const TableObject* table, const std::string& where) {
    if (!crossesToJs(table->element())) rtThrowTypeError(where + ": a table of exnref is not reachable from JS");
}

uint64_t tableLength(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    const TableObject* table = tableReceiver(self, "Table.length");
    return fromAddress(table->size(), table->limits().is64).rawBits();
}

uint64_t tableGet(uint64_t, uint64_t self, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> object{Value(self)};
    RootedArgs args{argc, argv};
    TableObject* table = tableReceiver(self, "Table.get()");
    const std::string where = "WebAssembly.Table.get()";
    const uint64_t index = indexIn(table, args[0], where);
    requireJsElements(table, where);
    return fromSlot(Slot::fromBits(table->get(index)), table->element()).rawBits();
}

uint64_t tableSet(uint64_t, uint64_t self, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> object{Value(self)};
    RootedArgs args{argc, argv};
    TableObject* table = tableReceiver(self, "Table.set()");
    const std::string where = "WebAssembly.Table.set()";
    const uint64_t index = indexIn(table, args[0], where);
    requireJsElements(table, where);
    table->set(index, elementOr(args[1], table->element()).lo);
    return Value::fromUndefined().rawBits();
}

uint64_t tableGrow(uint64_t, uint64_t self, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> object{Value(self)};
    RootedArgs args{argc, argv};
    TableObject* table = tableReceiver(self, "Table.grow()");
    const std::string where = "WebAssembly.Table.grow()";
    const bool is64 = table->limits().is64;
    const uint64_t delta = toAddress(args[0], is64, where + ": Argument 0");
    requireJsElements(table, where);
    const int64_t before = table->grow(delta, elementOr(args[1], table->element()).lo);
    if (before < 0) rtThrowRangeError(where + ": failed to grow table by " + std::to_string(delta));
    return fromAddress(static_cast<uint64_t>(before), is64).rawBits();
}

uint64_t typeOfTable(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    const TableObject* table = tableReceiver(self, "Table.type()");
    Limits limits = table->limits();
    limits.min = table->size();
    return tableType(table->element(), limits).rawBits();
}

constexpr Method kTableMethods[] = {
    {"type", &typeOfTable, 0},
    {"grow", &tableGrow, 1},
    {"get", &tableGet, 1},
    {"set", &tableSet, 1},
};
constexpr Attribute kTableAttributes[] = {{"length", &tableLength, nullptr}};

// ---------------------------------------------------------------- Global

uint64_t constructGlobal(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Global")};
    RootedArgs args{argc, argv};
    const std::string where = "WebAssembly.Global()";
    if (!args[0].isObject()) rtThrowTypeError(where + ": Argument 0 must be a global descriptor");
    Rooted<Value> descriptor{args[0]};
    const Value mutableValue = get(descriptor, "mutable");
    const bool isMutable = bronze_truthy(mutableValue.rawBits());
    const ValType type = typeProperty(descriptor, "value", where);
    if (!crossesToJs(type)) {
        rtThrowTypeError(where + ": a global of type " + valTypeName(type) + " cannot be made from JS");
    }
    const Slot initial = elementOr(args[1], type);
    const Pinned<GlobalObject> global = GlobalObject::create(type, isMutable, initial);
    return wrapNew(global.get(), ClassId::Global, prototype).rawBits();
}

uint64_t globalValue(uint64_t self, const char* where) {
    Rooted<Value> object{Value(self)};
    const auto* global = receiver<GlobalObject>(self, ClassId::Global, where);
    return fromSlot(global->get(), global->type()).rawBits();
}

uint64_t globalValueGet(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    return globalValue(self, "Global.value");
}

uint64_t globalValueOf(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    return globalValue(self, "Global.valueOf()");
}

uint64_t globalValueSet(uint64_t, uint64_t self, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> object{Value(self)};
    RootedArgs args{argc, argv};
    auto* global = receiver<GlobalObject>(self, ClassId::Global, "Global.value");
    if (!global->isMutable()) {
        rtThrowTypeError("set WebAssembly.Global.value: Can't set the value of an immutable global.");
    }
    if (args.count() == 0) rtThrowTypeError("set WebAssembly.Global.value: Argument 0 is required");
    Rooted<Value> value{args[0]};
    global->set(toSlot(value, global->type()));
    return Value::fromUndefined().rawBits();
}

uint64_t typeOfGlobal(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    const auto* global = receiver<GlobalObject>(self, ClassId::Global, "Global.type()");
    return globalType(global->type(), global->isMutable()).rawBits();
}

constexpr Method kGlobalMethods[] = {{"valueOf", &globalValueOf, 0}, {"type", &typeOfGlobal, 0}};
constexpr Attribute kGlobalAttributes[] = {{"value", &globalValueGet, &globalValueSet}};

}  // namespace

const ClassSpec& tableClass() {
    static constexpr ClassSpec kSpec{"Table", &constructTable, 1, kTableMethods, kTableAttributes, {}};
    return kSpec;
}

const ClassSpec& globalClass() {
    static constexpr ClassSpec kSpec{"Global", &constructGlobal, 1, kGlobalMethods, kGlobalAttributes, {}};
    return kSpec;
}

}  // namespace bronze::wasm::api

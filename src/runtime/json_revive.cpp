// JSON.parse's reviver with the source text it is handed, and the raw JSON
// objects that carry such text back into JSON.stringify.

#include "runtime/json_revive.h"

#include "abi/bronze_abi.h"
#include "json/json.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/dictionary.h"
#include "runtime/exception.h"
#include "runtime/integrity.h"
#include "runtime/map.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"

namespace bronze::runtime {

JsonParseRecord::JsonParseRecord() : values_{Value(bronze_create_array(0))} {}

uint32_t JsonParseRecord::add(size_t start, size_t end, Rooted<Value>& value,
                              std::vector<uint32_t> elements, std::unique_ptr<Entries> entries) {
    const auto id = static_cast<uint32_t>(nodes_.size());
    nodes_.push_back(Node{start, end, std::move(elements), std::move(entries)});
    values_.get().asObject<ArrayHeader>()->setElem(rtHeap(), id, value);
    return id;
}

uint32_t JsonParseRecord::matching(uint32_t record, Value value) {
    if (record == kNone) return kNone;
    return sameValue(values_.get().asObject<ArrayHeader>()->getElem(record), value) ? record : kNone;
}

uint32_t JsonParseRecord::element(uint32_t record, uint64_t index) const {
    if (record == kNone || index >= nodes_[record].elements.size()) return kNone;
    return nodes_[record].elements[static_cast<size_t>(index)];
}

uint32_t JsonParseRecord::entry(uint32_t record, Value key) const {
    if (record == kNone || !nodes_[record].entries) return kNone;
    const std::vector<uint16_t> units = rtStringUnits(key.asString<StringHeader>());
    const auto it = nodes_[record].entries->find(std::u16string(units.begin(), units.end()));
    return it == nodes_[record].entries->end() ? kNone : it->second;
}

std::pair<size_t, size_t> JsonParseRecord::span(uint32_t record) const {
    return {nodes_[record].start, nodes_[record].end};
}

namespace {

struct Walk {
    Rooted<Value>& reviver;
    JsonParseRecord& records;
    std::vector<uint16_t> text;
};

// 7.3.6 CreateDataProperty, whose refusal a reviver's answer ignores.
void createDataProperty(Rooted<Value>& holder, Rooted<Value>& key, Rooted<Value>& value) {
    Rooted<Value> keyValue{rtPropertyKeyValue(key.get())};
    rtDefineDataPropertyComplete(holder, PropertyKey::fromValue(keyValue.get()), value,
                                 /*throwOnRefusal=*/false);
}

// 25.5.1.1 InternalizeJSONProperty: the reviver is called BOTTOM-UP, so a
// nested object has already been rewritten by the time its parent sees it,
// and a reviver that returns `undefined` DELETES the property rather than
// setting it to undefined.
Value internalize(Walk& walk, Rooted<Value>& holder, Rooted<Value>& key, uint32_t record) {
    rtCheckNativeStack();
    Rooted<Value> value{Value(bronze_elem_get(holder.get().rawBits(), key.get().rawBits()))};
    record = walk.records.matching(record, value.get());
    const auto child = [&](Rooted<Value>& childKey, uint32_t childRecord) {
        Rooted<Value> replaced{internalize(walk, value, childKey, childRecord)};
        if (replaced.get().isUndefined()) {
            bronze_elem_delete(value.get().rawBits(), childKey.get().rawBits(), /*strict=*/false);
        } else {
            createDataProperty(value, childKey, replaced);
        }
    };
    Rooted<Value> context{Value(bronze_create_object())};
    if (value.get().isObject()) {
        if (rtIsArray(value.get())) {
            const uint64_t length = rtLengthOfArrayLike(value);
            for (uint64_t i = 0; i < length; ++i) {
                Rooted<Value> childKey{rtMakeString(std::to_string(i))};
                child(childKey, walk.records.element(record, i));
            }
        } else {
            Rooted<Value> keys{Value(bronze_object_keys(value.get().rawBits()))};
            const uint32_t count = keys.get().asObject<ArrayHeader>()->length;
            for (uint32_t i = 0; i < count; ++i) {
                Rooted<Value> childKey{keys.get().asObject<ArrayHeader>()->getElem(i)};
                child(childKey, walk.records.entry(record, childKey.get()));
            }
        }
    } else if (record != JsonParseRecord::kNone) {
        const auto [start, end] = walk.records.span(record);
        Rooted<Value> source{rtStringFromUnits(walk.text.data() + start, end - start)};
        Rooted<Value> name{rtMakeString("source")};
        createDataProperty(context, name, source);
    }
    uint64_t args[3] = {key.get().rawBits(), value.get().rawBits(), context.get().rawBits()};
    return Value(bronze_dynamic_call(walk.reviver.get().rawBits(), holder.get().rawBits(), 3, args));
}

// The root every raw JSON object's shape grows from, theirs alone: a frozen
// layout is shared by the objects that came to it the same way, and the mark
// below is on the layout.
Shape* rawJsonRoot() {
    static thread_local NonMovingArena* arena = nullptr;
    static thread_local Shape* root = nullptr;
    if (arena != &rtArena()) {
        arena = &rtArena();
        root = rtNewRootShape(Value::fromNull());
    }
    return root;
}

}  // namespace

Value rtJsonRevive(Rooted<Value>& text, Rooted<Value>& parsed, Rooted<Value>& reviver,
                   JsonParseRecord& records, uint32_t root) {
    Walk walk{reviver, records, rtStringUnits(text.get().asString<StringHeader>())};
    // The walk starts from a wrapper holding the whole document under the
    // empty key, so the root itself can be replaced.
    Rooted<Value> wrapper{Value(bronze_create_object())};
    Rooted<Value> emptyKey{rtMakeString("")};
    createDataProperty(wrapper, emptyKey, parsed);
    return internalize(walk, wrapper, emptyKey, root);
}

uint64_t rtJsonRawJSON(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> text{rtValueToString(args[0])};
    const std::vector<uint16_t> units = rtStringUnits(text.get().asString<StringHeader>());
    const auto space = [](uint16_t c) { return c == '\t' || c == '\n' || c == '\r' || c == ' '; };
    if (units.empty() || space(units.front()) || space(units.back())) {
        rtThrowSyntaxError("JSON.rawJSON: the text must be one JSON value with nothing around it");
    }
    std::string error;
    const json::ValuePtr tree = json::parse(json::Units(units.begin(), units.end()), error);
    if (!tree) rtThrowSyntaxError(error);
    if (tree->kind == json::Value::Kind::Array || tree->kind == json::Value::Kind::Object) {
        rtThrowSyntaxError("JSON.rawJSON: the text must be a primitive, not an object or an array");
    }

    Rooted<Value> obj{Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rawJsonRoot()))};
    obj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;
    Rooted<Value> key{rtMakeString("rawJSON")};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, text, nullptr,
                                                /*enumerable=*/true, /*defineOwn=*/true);
    rtFreezeObject(obj.get());
    rtIntegrityTable(obj.get())->raw_json = true;
    return obj.get().rawBits();
}

bool rtIsRawJson(Value v) {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const Dictionary* table = rtIntegrityTable(v);
    return table && table->raw_json;
}

uint64_t rtJsonIsRawJSON(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    return Value::fromBool(rtIsRawJson(args[0])).rawBits();
}

}  // namespace bronze::runtime

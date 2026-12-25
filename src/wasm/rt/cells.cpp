#include "wasm/rt/cells.h"

#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/rt_state.h"
#include "wasm/rt/runtime.h"
#include "wasm/rt/store.h"

#include <cstring>

namespace bronze::wasm {

namespace {

bool fits(uint64_t at, uint64_t count, uint64_t size) { return at <= size && count <= size - at; }

uint8_t* bytesOf(uint64_t cell) { return Value(cell).asObject<uint8_t>(); }

uint32_t load32(const uint8_t* at) {
    uint32_t v = 0;
    std::memcpy(&v, at, sizeof(v));
    return v;
}
void store32(uint8_t* at, uint32_t v) { std::memcpy(at, &v, sizeof(v)); }
void store64(uint8_t* at, uint64_t v) { std::memcpy(at, &v, sizeof(v)); }

HeapObjectHeader* allocateCell(const TypeInfo& info, size_t bytes, uint32_t length) {
    HeapObjectHeader* cell = runtime::rtHeap().allocate(bytes, bronze::Tag::Object,
                                                        info.traced ? GcLayout::Cell : GcLayout::Leaf);
    cell->flags = info.traced ? HeapKind::ValueBlock : HeapKind::NumberBlock;
    auto* data = reinterpret_cast<uint8_t*>(cell);
    store32(data + kCellTypeOffset, info.id);
    store32(data + kCellLengthOffset, length);
    return cell;
}

void storeReference(uint64_t cell, uint64_t offset, ValType type, uint64_t bits) {
    if (isFuncFamily(type)) {
        storeFunc(cell, offset, reinterpret_cast<const Func*>(static_cast<uintptr_t>(bits)));
    } else {
        storeRef(cell, offset, bits);
    }
}

// An array that is not null, its elements' type and its length.
struct ArrayView {
    explicit ArrayView(uint64_t array) : cell(array) {
        if (Value(array).isNull()) raiseTrap(Trap::NullReference);
        const uint8_t* data = bytesOf(array);
        info = &typeInfo(load32(data + kCellTypeOffset));
        length = load32(data + kCellLengthOffset);
    }
    void check(uint32_t at, uint32_t count) const {
        if (!fits(at, count, length)) raiseTrap(Trap::ArrayOutOfBounds);
    }
    uint64_t offsetOf(uint64_t index) const { return kCellDataOffset + index * info->stride; }
    ValType element() const { return info->fields[0].type; }

    uint64_t cell;
    const TypeInfo* info = nullptr;
    uint32_t length = 0;
};

// The part of a data segment that holds `count` elements.
const uint8_t* segmentBytes(const InstanceData* instance, uint32_t segment, uint32_t from, uint64_t size) {
    const std::span<const uint8_t> bytes = instance->self->dataSegment(segment);
    if (!fits(from, size, bytes.size())) raiseTrap(Trap::DataSegmentOutOfBounds);
    return bytes.data() + from;
}

void checkElements(const InstanceData* instance, uint32_t segment, uint32_t from, uint32_t count) {
    if (!fits(from, count, instance->self->elementSegment(segment).size())) {
        raiseTrap(Trap::ElementSegmentOutOfBounds);
    }
}

void writeElements(const InstanceData* instance, const ArrayView& array, uint32_t at, uint32_t segment,
                   uint32_t from, uint32_t count) {
    const std::span<const uint64_t> elements = instance->self->elementSegment(segment);
    for (uint32_t i = 0; i < count; ++i) {
        storeReference(array.cell, array.offsetOf(uint64_t{at} + i), array.element(), elements[size_t{from} + i]);
    }
}

}  // namespace

bool isCell(Value value) {
    if (!value.isObject()) return false;
    const uint16_t flags = value.asObject<HeapObjectHeader>()->flags;
    return flags == HeapKind::ValueBlock || flags == HeapKind::NumberBlock;
}

uint32_t cellType(Value cell) { return load32(cell.asObject<uint8_t>() + kCellTypeOffset); }

Value i31Value(int32_t number) {
    // The low 31 bits, sign-extended.
    const auto bits = static_cast<uint32_t>(number) << 1;
    return Value::fromDouble(static_cast<int32_t>(bits) >> 1);
}

bool isI31(Value value, int32_t& number) {
    if (!value.isNumber()) return false;
    const double d = value.asNumber();
    if (!(d >= -1073741824.0 && d < 1073741824.0)) return false;
    number = static_cast<int32_t>(d);
    return static_cast<double>(number) == d;
}

uint64_t newStruct(uint32_t typeId) {
    const TypeInfo& info = typeInfo(typeId);
    HeapObjectHeader* cell = allocateCell(info, info.cellBytes, 0);
    if (info.traced) {
        auto* data = reinterpret_cast<uint8_t*>(cell);
        for (size_t i = 0; i < info.fields.size(); ++i) {
            const ValType type = info.fields[i].type;
            if (isTaggedType(type)) store64(data + info.offsets[i], nullRefBits(type));
        }
    }
    return Value::fromObject(cell).rawBits();
}

uint64_t newArray(uint32_t typeId, uint32_t length) {
    const TypeInfo& info = typeInfo(typeId);
    const uint64_t bytes = (kCellDataOffset - kCellTypeOffset) + uint64_t{length} * info.stride;
    if (bytes > Heap::kMaxObjectBytes - 64) raiseTrap(Trap::ArrayTooLarge);
    HeapObjectHeader* cell = allocateCell(info, static_cast<size_t>(bytes), length);
    if (isTaggedType(info.fields[0].type)) {
        const uint64_t null = nullRefBits(info.fields[0].type);
        uint8_t* data = reinterpret_cast<uint8_t*>(cell) + kCellDataOffset;
        for (uint32_t i = 0; i < length; ++i) store64(data + size_t{8} * i, null);
    }
    return Value::fromObject(cell).rawBits();
}

uint64_t newArrayData(InstanceData* instance, uint32_t typeId, uint32_t segment, uint32_t from, uint32_t count) {
    const uint64_t size = uint64_t{count} * typeInfo(typeId).stride;
    const uint8_t* bytes = segmentBytes(instance, segment, from, size);
    const uint64_t cell = newArray(typeId, count);
    if (size != 0) std::memcpy(bytesOf(cell) + kCellDataOffset, bytes, static_cast<size_t>(size));
    return cell;
}

uint64_t newArrayElem(InstanceData* instance, uint32_t typeId, uint32_t segment, uint32_t from, uint32_t count) {
    checkElements(instance, segment, from, count);
    const uint64_t cell = newArray(typeId, count);
    // The segment's values are read now, after what may have moved them.
    writeElements(instance, ArrayView(cell), 0, segment, from, count);
    return cell;
}

void storeRef(uint64_t cell, uint64_t offset, uint64_t value) {
    *reinterpret_cast<HeapValue*>(bytesOf(cell) + offset) = Value(value);
}

void storeFunc(uint64_t cell, uint64_t offset, const Func* func) {
    auto* words = reinterpret_cast<HeapValue*>(bytesOf(cell) + offset);
    words[0] = Value(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(func)));
    words[1] = func ? func->owner->anchor() : Value::fromUndefined();
}

void arrayFill(uint64_t array, uint32_t at, uint64_t low, uint64_t high, uint32_t count) {
    const ArrayView view(array);
    view.check(at, count);
    if (view.info->traced) {
        for (uint32_t i = 0; i < count; ++i) {
            storeReference(array, view.offsetOf(uint64_t{at} + i), view.element(), low);
        }
        return;
    }
    const uint64_t value[2] = {low, high};
    uint8_t* data = bytesOf(array) + view.offsetOf(at);
    const uint32_t stride = view.info->stride;
    if (stride == 1) {
        std::memset(data, static_cast<int>(low & 0xFF), count);
        return;
    }
    for (uint32_t i = 0; i < count; ++i) std::memcpy(data + size_t{i} * stride, value, stride);
}

void arrayCopy(uint64_t target, uint32_t to, uint64_t source, uint32_t from, uint32_t count) {
    const ArrayView into(target);
    const ArrayView out(source);
    into.check(to, count);
    out.check(from, count);
    if (count == 0) return;
    uint8_t* data = bytesOf(target) + into.offsetOf(to);
    const uint8_t* given = bytesOf(source) + out.offsetOf(from);
    const size_t size = size_t{count} * into.info->stride;
    if (into.info->traced) {
        gcCopyValues(bytesOf(target), reinterpret_cast<HeapValue*>(data), reinterpret_cast<const HeapValue*>(given),
                     size / sizeof(Value));
    } else {
        std::memmove(data, given, size);
    }
}

void arrayInitData(InstanceData* instance, uint64_t array, uint32_t at, uint32_t segment, uint32_t from,
                   uint32_t count) {
    const ArrayView view(array);
    view.check(at, count);
    const uint64_t size = uint64_t{count} * view.info->stride;
    const uint8_t* bytes = segmentBytes(instance, segment, from, size);
    if (size != 0) std::memcpy(bytesOf(array) + view.offsetOf(at), bytes, static_cast<size_t>(size));
}

void arrayInitElem(InstanceData* instance, uint64_t array, uint32_t at, uint32_t segment, uint32_t from,
                   uint32_t count) {
    const ArrayView view(array);
    view.check(at, count);
    checkElements(instance, segment, from, count);
    writeElements(instance, view, at, segment, from, count);
}

uint32_t refTest(uint64_t reference, uint32_t target) {
    const auto type = static_cast<ValType>(target);
    if (reference == nullRefBits(type)) return isNonNull(type) ? 0 : 1;
    const ValType heap = asNullable(type);
    if (familyOf(type) != RefFamily::Any) return heap == ValType::ExternRef || heap == ValType::ExnRef ? 1 : 0;
    if (heap == ValType::AnyRef) return 1;
    const Value value(reference);
    if (isCell(value)) {
        const TypeInfo& info = typeInfo(cellType(value));
        return isSubtype(refTo(info.kind, info.id, false), type) ? 1 : 0;
    }
    int32_t number = 0;
    return (heap == ValType::I31Ref || heap == ValType::EqRef) && isI31(value, number) ? 1 : 0;
}

uint32_t funcTest(const Func* func, uint32_t target) {
    const auto type = static_cast<ValType>(target);
    if (!func) return isNonNull(type) ? 0 : 1;
    return isSubtype(refTo(TypeKind::Func, func->typeId, false), type) ? 1 : 0;
}

uint32_t typeTest(uint32_t sub, uint32_t super) { return isSubtypeId(sub, super) ? 1 : 0; }

uint64_t externalize(uint64_t reference) {
    const Value value(reference);
    return isCell(value) ? Store::current().objectForCell(value).rawBits() : reference;
}

uint64_t internalize(uint64_t given) {
    const Value value(given);
    int32_t number = 0;
    // -0 too, which has other bits than the i31.
    if (isI31(value, number)) return i31Value(number).rawBits();
    const Value cell = Store::cellOfObject(value);
    return cell.isUndefined() ? given : cell.rawBits();
}

void setField(Value cell, uint32_t field, const Slot& value) {
    const TypeInfo& info = typeInfo(cellType(cell));
    const FieldType& declared = info.fields[field];
    if (isRefType(declared.type)) return storeReference(cell.rawBits(), info.offsets[field], declared.type, value.lo);
    uint8_t* at = cell.asObject<uint8_t>() + info.offsets[field];
    uint8_t bytes[16];
    std::memcpy(bytes, &value.lo, 8);
    std::memcpy(bytes + 8, &value.hi, 8);
    const uint32_t size = storageBytes(declared, false);
    if (!info.traced) {
        std::memcpy(at, bytes, size);
        return;
    }
    for (uint32_t i = 0; i < size; i += 4) {
        uint32_t word = 0;
        std::memcpy(&word, bytes + i, size < 4 ? size : 4);
        store32(at + size_t{2} * i, word);
    }
}

}  // namespace bronze::wasm

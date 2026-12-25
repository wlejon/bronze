#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/rt_roots.h"
#include "wasm/rt/cells.h"
#include "wasm/rt/runtime.h"
#include "wasm/rt/store.h"
#include "wasm/type_registry.h"

#include <algorithm>
#include <cstring>
#include <new>

namespace bronze::wasm {

namespace {

constexpr uint32_t align16(uint32_t n) { return (n + 15u) & ~15u; }

std::string importName(const Module& module, uint32_t index) {
    const Import& import = module.imports[index];
    return "WebAssembly.Instance(): Import #" + std::to_string(index) + " \"" +
           std::string(module.text(import.module)) + "\" \"" + std::string(module.text(import.name)) + "\": ";
}

const char* kindError(ExternKind kind) {
    switch (kind) {
        case ExternKind::Function: return "function import requires a callable";
        case ExternKind::Table: return "table import requires a WebAssembly.Table";
        case ExternKind::Memory: return "memory import must be a WebAssembly.Memory object";
        case ExternKind::Global: return "global import must be a number, valid Wasm reference, or WebAssembly.Global object";
        case ExternKind::Tag: return "tag import requires a WebAssembly.Tag";
    }
    return "";
}

// Why an object of `size` and `actual` limits does not serve as an import
// declared with `declared`; empty when it does. `unit` is "pages" or "elements".
std::string limitsError(const Limits& declared, const Limits& actual, uint64_t size, const char* what,
                        const char* unit) {
    if (declared.is64 != actual.is64) {
        return std::string("cannot import ") + (actual.is64 ? "i64 " : "i32 ") + what + " as " +
               (declared.is64 ? "i64" : "i32");
    }
    if (size < declared.min) {
        return std::string(what) + " import has " + std::to_string(size) + " " + unit +
               " which is smaller than the declared initial of " + std::to_string(declared.min);
    }
    if (declared.hasMax) {
        if (!actual.hasMax) return std::string(what) + " import has no maximum limit, expected at most " + std::to_string(declared.max);
        if (actual.max > declared.max) {
            return std::string(what) + " import has a larger maximum size " + std::to_string(actual.max) +
                   " than the module's declared maximum " + std::to_string(declared.max);
        }
    }
    return {};
}

}  // namespace

InstanceLayout InstanceLayout::of(const Module& module) {
    InstanceLayout out;
    uint32_t at = sizeof(InstanceData);
    auto pointers = [&at](size_t count) {
        const uint32_t start = at;
        at += static_cast<uint32_t>(count * sizeof(void*));
        return start;
    };
    out.memories = pointers(module.memories.size());
    out.tables = pointers(module.tables.size());
    out.tags = pointers(module.tags.size());
    out.importedGlobals = pointers(module.importedGlobals);
    // The most often read last, so that what precedes it stays within a short
    // displacement.
    at = align16(at);
    out.globals = at;
    at += static_cast<uint32_t>((module.globals.size() - module.importedGlobals) * sizeof(Slot));
    out.functions = pointers(module.functions.size());
    out.size = align16(at);
    return out;
}

const Signature* signatureOf(const Module& module, uint32_t type) {
    return internSignature(module.params(type), module.results(type));
}

Instance::Instance(std::shared_ptr<const CompiledModule> module)
    : Entity(Kind::Instance), module_(std::move(module)) {
    const uint32_t size = module_->layout().size;
    void* memory = ::operator new(size, std::align_val_t{16});
    std::memset(memory, 0, size);
    data_ = new (memory) InstanceData();
    data_->ctx = Store::current().context();
    data_->self = this;
}

Instance::~Instance() { ::operator delete(data_, std::align_val_t{16}); }

void Instance::visitEdges(EdgeVisitor& visitor) {
    for (Entity* held : held_) visitor.entity(held);
    for (TableObject* table : tables_) visitor.entity(table);
    for (TagObject* tag : tags_) visitor.entity(tag);
    for (GlobalObject* global : globals_) visitor.entity(global);
    for (MemoryObject* memory : memories_) visitor.entity(memory);

    const Module& module = module_->module();
    for (uint32_t index : refGlobals_) {
        uint64_t* bits = &globalCell(index)->lo;
        if (isTaggedType(module.globals[index].type)) {
            visitor.value(bits);
        } else if (*bits != 0) {
            visitor.entity(reinterpret_cast<const Func*>(*bits)->owner);
        }
    }
    // The functions a segment names are this instance's, imports of it, or the
    // values of immutable globals it holds.
    for (size_t i = 0; i < elements_.size(); ++i) {
        if (!isTaggedType(module.elements[i].type)) continue;
        for (uint64_t& bits : elements_[i]) visitor.value(&bits);
    }
    for (const Func* func : wrapped_) visitor.wrapper(&func->wrapper);
}

Slot* Instance::globalCell(uint32_t index) const {
    const Module& module = module_->module();
    const InstanceLayout& layout = module_->layout();
    if (index < module.importedGlobals) return array<Slot*>(layout.importedGlobals)[index];
    return array<Slot>(layout.globals) + (index - module.importedGlobals);
}

std::span<const uint8_t> Instance::dataSegment(uint32_t i) const {
    if (droppedData_[i]) return {};
    const Module& module = module_->module();
    return module.range(module.data[i].bytes);
}

std::span<const uint64_t> Instance::elementSegment(uint32_t i) const { return elements_[i]; }

Pinned<Instance> Instance::instantiate(std::shared_ptr<const CompiledModule> module,
                                       std::span<const Extern> imports) {
    ShadowStackFrame frame;
    Store& store = Store::current();
    // Imported functions and values stay reachable while the pieces are made.
    Store::Activation active(store);
    Pinned<Instance> instance = store.adopt(new Instance(std::move(module)));
    instance->link(imports);
    instance->define();
    instance->initialize();
    const Module& source = instance->module_->module();
    if (source.startFunction != kNoIndex) {
        callFunc(instance->array<const Func*>(instance->module_->layout().functions)[source.startFunction], {},
                 {});
    }
    return instance;
}

void Instance::link(std::span<const Extern> imports) {
    const Module& module = module_->module();
    const InstanceLayout& layout = module_->layout();
    for (uint32_t i = 0; i < module.imports.size(); ++i) {
        const Import& import = module.imports[i];
        const Extern& given = imports[i];
        auto refuse = [&](const std::string& why) { throwError(ErrorClass::LinkError, importName(module, i) + why); };
        if (given.kind != import.kind) refuse(kindError(import.kind));
        switch (import.kind) {
            case ExternKind::Function: {
                if (!isSubtypeId(given.func->typeId, module.types[module.functions[import.index].type].id)) {
                    refuse("imported function does not match the expected type");
                }
                held_.push_back(given.func->owner);
                array<const Func*>(layout.functions)[import.index] = given.func;
                break;
            }
            case ExternKind::Table: {
                auto* table = static_cast<TableObject*>(given.entity);
                const Table& declared = module.tables[import.index];
                if (table->element() != declared.element) refuse("imported table does not match the expected type");
                const std::string why =
                    limitsError(declared.limits, table->limits(), table->size(), "table", "elements");
                if (!why.empty()) refuse(why);
                tables_.push_back(table);
                break;
            }
            case ExternKind::Memory: {
                auto* memory = static_cast<MemoryObject*>(given.entity);
                const Limits& declared = module.memories[import.index].limits;
                if (declared.shared != memory->limits().shared) {
                    refuse(std::string("mismatch in shared state of memory, declared = ") +
                           (declared.shared ? "1" : "0") + ", imported = " + (declared.shared ? "0" : "1"));
                }
                const std::string why =
                    limitsError(declared, memory->limits(), memory->pages(), "memory", "pages");
                if (!why.empty()) refuse(why);
                memories_.push_back(memory);
                break;
            }
            case ExternKind::Global: {
                auto* global = static_cast<GlobalObject*>(given.entity);
                const Global& declared = module.globals[import.index];
                if (global->isMutable() != declared.isMutable) {
                    refuse("imported global does not match the expected mutability");
                }
                const bool fits = declared.isMutable ? global->type() == declared.type
                                                     : isSubtype(global->type(), declared.type);
                if (!fits) refuse("imported global does not match the expected type");
                globals_.push_back(global);
                array<Slot*>(layout.importedGlobals)[import.index] = global->cell();
                break;
            }
            case ExternKind::Tag: {
                auto* tag = static_cast<TagObject*>(given.entity);
                if (tag->typeId() != module.types[module.tags[import.index].type].id) {
                    refuse("imported tag does not match the expected type");
                }
                tags_.push_back(tag);
                break;
            }
        }
    }
}

void Instance::define() {
    const Module& module = module_->module();
    const InstanceLayout& layout = module_->layout();

    size_t named = 0;
    auto needsFunc = [&module](uint32_t i) {
        return module.functions[i].referenced || i == module.startFunction;
    };
    const auto functionCount = static_cast<uint32_t>(module.functions.size());
    for (uint32_t i = module.importedFunctions; i < functionCount; ++i) named += needsFunc(i) ? 1 : 0;
    funcs_.reserve(named);
    const Func** functions = array<const Func*>(layout.functions);
    for (uint32_t i = module.importedFunctions; i < functionCount; ++i) {
        if (!needsFunc(i)) continue;
        Func& func = funcs_.emplace_back();
        func.signature = module_->functionSignature(i);
        func.typeId = module.types[module.functions[i].type].id;
        func.index = i;
        func.instance = data_;
        func.code = module_->code(i);
        func.tailCode = module_->tailCode(i);
        func.owner = this;
        functions[i] = &func;
    }

    for (uint32_t i = module.importedTags; i < module.tags.size(); ++i) {
        const uint32_t type = module.tags[i].type;
        tags_.push_back(TagObject::create(module_->signature(type), module.types[type].id).get());
    }
    for (uint32_t i = 0; i < tags_.size(); ++i) array<TagObject*>(layout.tags)[i] = tags_[i];

    for (uint32_t i = module.importedMemories; i < module.memories.size(); ++i) {
        const Pinned<MemoryObject> memory = MemoryObject::create(module.memories[i].limits);
        if (!memory) runtime::rtThrowRangeError("WebAssembly.Instance(): Out of memory: Cannot allocate Wasm memory for new instance");
        memories_.push_back(memory.get());
    }
    for (uint32_t i = 0; i < memories_.size(); ++i) array<MemoryData*>(layout.memories)[i] = &memories_[i]->data_;
    if (!memories_.empty()) {
        data_->memory = &memories_[0]->data_;
        data_->memoryBase = memories_[0]->data_.base;
    }

    globals_.resize(module.globals.size(), nullptr);
    for (uint32_t i = module.importedGlobals; i < module.globals.size(); ++i) {
        const Global& global = module.globals[i];
        if (isRefType(global.type)) {
            globalCell(i)->lo = nullRefBits(global.type);
            refGlobals_.push_back(i);
        }
        *globalCell(i) = evaluate(global.init);
    }

    for (uint32_t i = module.importedTables; i < module.tables.size(); ++i) {
        const Table& table = module.tables[i];
        const uint64_t initial = table.hasInit ? evaluate(table.init).lo : nullRefBits(table.element);
        const Pinned<TableObject> made = TableObject::create(table.element, table.limits, initial);
        if (!made) runtime::rtThrowRangeError("WebAssembly.Instance(): Out of memory: Cannot allocate Wasm table for new instance");
        tables_.push_back(made.get());
    }
    for (uint32_t i = 0; i < tables_.size(); ++i) array<TableData*>(layout.tables)[i] = tables_[i]->data();
}

// The values of a constant expression, its references kept over allocations.
// `most` is as many as there can be.
class Instance::ConstStack {
public:
    explicit ConstStack(uint32_t most) : references_(most) { slots_.reserve(most); }

    void push(const Slot& value) { slots_.push_back({value, false}); }
    void pushRef(ValType type, uint64_t bits) {
        const bool tagged = isTaggedType(type);
        if (tagged) references_.set(static_cast<uint32_t>(slots_.size()), Value(bits));
        slots_.push_back({Slot::fromBits(bits), tagged});
    }
    size_t size() const { return slots_.size(); }
    Slot at(size_t i) {
        Slot value = slots_[i].value;
        if (slots_[i].tagged) value.lo = references_.slots()[i].rawBits();
        return value;
    }
    Slot top() { return at(slots_.size() - 1); }
    void drop(size_t count) { slots_.resize(slots_.size() - count); }

private:
    struct Entry {
        Slot value;
        bool tagged;
    };
    std::vector<Entry> slots_;
    runtime::RootedBlock references_;
};

void Instance::evaluateAggregate(const Instr& in, ConstStack& stack) const {
    const FuncType& type = module_->module().types[in.index];
    const ValType result = refTo(type.kind, type.id, false);
    if (type.kind == TypeKind::Struct) {
        const uint64_t cell = newStruct(type.id);
        if (in.op == Op::StructNew) {
            const auto count = static_cast<uint32_t>(typeInfo(type.id).fields.size());
            const size_t first = stack.size() - count;
            for (uint32_t i = 0; i < count; ++i) setField(Value(cell), i, stack.at(first + i));
            stack.drop(count);
        }
        return stack.pushRef(result, cell);
    }
    const bool fixed = in.op == Op::ArrayNewFixed;
    const uint32_t length = fixed ? static_cast<uint32_t>(in.value) : static_cast<uint32_t>(stack.top().lo);
    if (!fixed) stack.drop(1);
    const uint64_t cell = newArray(type.id, length);
    if (fixed) {
        const size_t first = stack.size() - length;
        for (uint32_t i = 0; i < length; ++i) {
            const Slot value = stack.at(first + i);
            arrayFill(cell, i, value.lo, value.hi, 1);
        }
        stack.drop(length);
    } else if (in.op == Op::ArrayNew) {
        const Slot value = stack.top();
        arrayFill(cell, 0, value.lo, value.hi, length);
        stack.drop(1);
    }
    stack.pushRef(result, cell);
}

// The result's reference is good until the next allocation.
Slot Instance::evaluate(const ConstExpr& expression) const {
    const Module& module = module_->module();
    ShadowStackFrame frame;
    ConstStack stack(expression.count);
    auto binary = [&stack](auto apply) {
        const uint64_t right = stack.top().lo;
        stack.drop(1);
        const uint64_t left = stack.top().lo;
        stack.drop(1);
        stack.push(Slot::fromBits(apply(left, right)));
    };
    auto wrapped = [](uint64_t v) { return v & 0xFFFFFFFFu; };
    for (const Instr& in : module.code(expression)) {
        switch (in.op) {
            case Op::I32Const: stack.push(Slot::fromI32(static_cast<int32_t>(in.value))); break;
            case Op::I64Const:
            case Op::F32Const:
            case Op::F64Const: stack.push(Slot::fromBits(in.value)); break;
            case Op::V128Const: stack.push(Slot::fromV128(module.constV128s[in.index])); break;
            case Op::GlobalGet:
                if (isRefType(in.type())) {
                    stack.pushRef(in.type(), globalCell(in.index)->lo);
                } else {
                    stack.push(*globalCell(in.index));
                }
                break;
            case Op::RefNull: stack.pushRef(in.type(), nullRefBits(in.type())); break;
            case Op::RefFunc:
                stack.push(Slot::fromBits(reinterpret_cast<uint64_t>(
                    array<const Func*>(module_->layout().functions)[in.index])));
                break;
            case Op::StructNew:
            case Op::StructNewDefault:
            case Op::ArrayNew:
            case Op::ArrayNewDefault:
            case Op::ArrayNewFixed: evaluateAggregate(in, stack); break;
            case Op::RefI31: {
                const Value number = i31Value(stack.top().i32());
                stack.drop(1);
                stack.pushRef(ValType::I31Ref, number.rawBits());
                break;
            }
            case Op::AnyConvertExtern: {
                const uint64_t bits = internalize(stack.top().lo);
                stack.drop(1);
                stack.pushRef(ValType::AnyRef, bits);
                break;
            }
            case Op::ExternConvertAny: {
                const uint64_t bits = externalize(stack.top().lo);
                stack.drop(1);
                stack.pushRef(ValType::ExternRef, bits);
                break;
            }
            case Op::I32Add: binary([&](uint64_t a, uint64_t b) { return wrapped(a + b); }); break;
            case Op::I32Sub: binary([&](uint64_t a, uint64_t b) { return wrapped(a - b); }); break;
            case Op::I32Mul: binary([&](uint64_t a, uint64_t b) { return wrapped(a * b); }); break;
            case Op::I64Add: binary([](uint64_t a, uint64_t b) { return a + b; }); break;
            case Op::I64Sub: binary([](uint64_t a, uint64_t b) { return a - b; }); break;
            case Op::I64Mul: binary([](uint64_t a, uint64_t b) { return a * b; }); break;
            default: break;  // End; the validator admits nothing else
        }
    }
    return stack.top();
}

void Instance::initialize() {
    const Module& module = module_->module();
    const Func* const* functions = array<const Func*>(module_->layout().functions);
    elements_.resize(module.elements.size());
    droppedData_.assign(module.data.size(), false);

    for (uint32_t i = 0; i < module.elements.size(); ++i) {
        const ElementSegment& segment = module.elements[i];
        if (segment.mode == SegmentMode::Declarative) continue;
        std::vector<uint64_t>& entries = elements_[i];
        entries.reserve(segment.count);
        for (uint32_t j = segment.first; j < segment.first + segment.count; ++j) {
            entries.push_back(segment.usesExprs
                                  ? evaluate(module.elementExprs[j]).lo
                                  : reinterpret_cast<uint64_t>(functions[module.elementFunctions[j]]));
        }
    }

    for (uint32_t i = 0; i < module.elements.size(); ++i) {
        const ElementSegment& segment = module.elements[i];
        if (segment.mode != SegmentMode::Active) continue;
        const std::vector<uint64_t> entries = std::move(elements_[i]);
        elements_[i].clear();
        const uint64_t offset = evaluate(segment.offset).lo;
        const TableData& table = *tables_[segment.table]->data();
        if (offset > table.size || entries.size() > table.size - offset) {
            throwError(ErrorClass::RuntimeError,
                       "WebAssembly.Instance(): " + std::string(trapMessage(Trap::TableOutOfBounds)));
        }
        std::copy(entries.begin(), entries.end(), table.elements + offset);
    }

    for (uint32_t i = 0; i < module.data.size(); ++i) {
        const DataSegment& segment = module.data[i];
        if (segment.mode != SegmentMode::Active) continue;
        const uint64_t offset = evaluate(segment.offset).lo;
        const MemoryObject& memory = *memories_[segment.memory];
        const uint64_t size = memory.byteLength();
        if (offset > size || segment.bytes.size > size - offset) {
            throwError(ErrorClass::RuntimeError,
                       "WebAssembly.Instance(): data segment " + std::to_string(i) +
                           " is out of bounds (offset " + std::to_string(offset) + ", length " +
                           std::to_string(segment.bytes.size) + ", memory size " + std::to_string(size) + ")");
        }
        if (segment.bytes.size != 0) {
            std::memcpy(memory.base() + offset, module.range(segment.bytes).data(), segment.bytes.size);
        }
        droppedData_[i] = true;
    }
}

Extern Instance::exportAt(uint32_t i) {
    const Module& module = module_->module();
    const Export& item = module.exports[i];
    switch (item.kind) {
        case ExternKind::Function:
            return Extern::of(array<const Func*>(module_->layout().functions)[item.index]);
        case ExternKind::Table: return Extern::of(tables_[item.index]);
        case ExternKind::Memory: return Extern::of(memories_[item.index]);
        case ExternKind::Tag: return Extern::of(tags_[item.index]);
        case ExternKind::Global: break;
    }
    GlobalObject*& global = globals_[item.index];
    if (!global) {
        const Global& declared = module.globals[item.index];
        const Pinned<Instance> self(this);
        const Pinned<GlobalObject> made = GlobalObject::create(declared.type, declared.isMutable, Slot{});
        made->cell_ = globalCell(item.index);
        made->home_ = this;
        global = made.get();
    }
    return Extern::of(global);
}

}  // namespace bronze::wasm

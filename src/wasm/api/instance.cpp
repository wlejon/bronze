#include "wasm/api/internal.h"

#include "runtime/heap.h"
#include "runtime/integrity.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"

// WebAssembly.Instance: reading the imports of a module out of JS objects, and
// the exports object.

namespace bronze::wasm::api {

using runtime::rtMakeString;
using runtime::rtThrowTypeError;

namespace {

// The imports of one instantiation. What they need of the JS heap is rooted by
// `values_`; the objects made for them are pinned.
class ImportReader {
public:
    ImportReader(const ModuleData& data, const char* api)
        : data_(data),
          module_(data.compiled->module()),
          api_(api),
          values_(static_cast<uint32_t>(module_.imports.size())) {}

    std::span<const Extern> read(Rooted<Value>& imports) {
        externs_.reserve(module_.imports.size());
        for (uint32_t i = 0; i < module_.imports.size(); ++i) {
            const Import& import = module_.imports[i];
            if (data_.builtins.supplies(module_, import)) {
                externs_.push_back(builtin(import));
                continue;
            }
            Rooted<Value> value{lookUp(imports, i)};
            values_.set(i, value.get());
            externs_.push_back(convert(i, value));
        }
        return externs_;
    }

private:
    std::string where(uint32_t i, bool withName) const {
        const Import& import = module_.imports[i];
        std::string text = std::string(api_) + ": Import #" + std::to_string(i) + " \"" +
                           std::string(module_.text(import.module)) + "\"";
        if (withName) text += " \"" + std::string(module_.text(import.name)) + "\"";
        return text + ": ";
    }

    [[noreturn]] void refuse(uint32_t i, const std::string& why) const {
        throwError(ErrorClass::LinkError, where(i, true) + why);
    }

    Value lookUp(Rooted<Value>& imports, uint32_t i) const {
        const Import& import = module_.imports[i];
        const Value moduleName = rtMakeString(module_.text(import.module));
        Rooted<Value> from{Value(bronze_elem_get(imports.get().rawBits(), moduleName.rawBits()))};
        if (!from.get().isObject()) rtThrowTypeError(where(i, false) + "module is not an object or function");
        const Value name = rtMakeString(module_.text(import.name));
        return Value(bronze_elem_get(from.get().rawBits(), name.rawBits()));
    }

    Extern builtin(const Import& import) {
        if (import.kind == ExternKind::Global) {
            const Value text = rtMakeString(module_.text(import.name));
            const ValType type = module_.globals[import.index].type;
            return keep(GlobalObject::create(type, false, Slot::fromBits(text.rawBits())));
        }
        const Pinned<HostFunction> function = jsStringBuiltin(*data_.compiled, import);
        made_.emplace_back(function.get());
        return Extern::of(function->func());
    }

    Extern keep(const Pinned<GlobalObject>& global) {
        made_.emplace_back(global.get());
        return Extern::of(global.get());
    }

    Extern convert(uint32_t i, Rooted<Value>& value) {
        const Import& import = module_.imports[i];
        switch (import.kind) {
            case ExternKind::Function: {
                if (const Func* func = functionOf(value.get())) return Extern::of(func);
                const Signature* signature = data_.compiled->functionSignature(import.index);
                const uint32_t typeId = module_.types[module_.functions[import.index].type].id;
                Rooted<Value> suspending{suspendingTarget(value.get())};
                const bool suspends = !suspending.get().isUndefined();
                if (!suspends && !runtime::rtIsCallableValue(value.get())) {
                    refuse(i, "function import requires a callable");
                }
                const Pinned<HostFunction> function = suspends ? importSuspending(signature, suspending, typeId)
                                                               : importFunction(signature, value, typeId);
                made_.emplace_back(function.get());
                return Extern::of(function->func());
            }
            case ExternKind::Table: {
                auto* table = objectOf<TableObject>(value.get(), ClassId::Table);
                if (!table) refuse(i, "table import requires a WebAssembly.Table");
                return Extern::of(table);
            }
            case ExternKind::Memory: {
                auto* memory = objectOf<MemoryObject>(value.get(), ClassId::Memory);
                if (!memory) refuse(i, "memory import must be a WebAssembly.Memory object");
                return Extern::of(memory);
            }
            case ExternKind::Global: return convertGlobal(i, value);
            case ExternKind::Tag: break;
        }
        auto* tag = objectOf<TagObject>(value.get(), ClassId::Tag);
        if (!tag) refuse(i, "tag import requires a WebAssembly.Tag");
        return Extern::of(tag);
    }

    Extern convertGlobal(uint32_t i, Rooted<Value>& value) {
        if (auto* global = objectOf<GlobalObject>(value.get(), ClassId::Global)) return Extern::of(global);
        const wasm::Global& declared = module_.globals[module_.imports[i].index];
        if (declared.isMutable) refuse(i, "imported mutable global must be a WebAssembly.Global object");
        if (declared.type == ValType::I64) {
            if (!value.get().isBigInt()) refuse(i, "global import must be a BigInt");
        } else if (!crossesToJs(declared.type)) {
            refuse(i, std::string("global import of type ") + valTypeName(declared.type) +
                          " must be a WebAssembly.Global object");
        } else if (!isRefType(declared.type)) {
            if (!value.get().isNumber()) {
                refuse(i, "global import must be a number, valid Wasm reference, or WebAssembly.Global object");
            }
        } else if (Slot slot; !toReference(value.get(), declared.type, slot)) {
            if (declared.type == ValType::FuncRef) {
                refuse(i, "imported funcref global must be null or WebAssembly function (type 'funcref') object");
            }
            refuse(i, std::string("global import must be a value of type ") + valTypeName(declared.type));
        }
        return keep(GlobalObject::create(declared.type, false, toSlot(value, declared.type)));
    }

    const ModuleData& data_;
    const wasm::Module& module_;
    const char* api_;
    RootedBlock values_;
    std::vector<Pinned<Entity>> made_;
    std::vector<Extern> externs_;
};

bool needsImports(const ModuleData& data) {
    const wasm::Module& module = data.compiled->module();
    for (const Import& import : module.imports) {
        if (!data.builtins.supplies(module, import)) return true;
    }
    return false;
}

Value makeExports(Instance* instance) {
    ObjectHeader* made = ObjectHeader::create(runtime::rtHeap(), runtime::rtArena(),
                                              runtime::rtRootShapeForPrototype(Value::fromNull()));
    made->header.flags = HeapKind::Plain;
    Rooted<Value> exports{Value::fromObject(made)};
    const wasm::Module& module = instance->compiled().module();
    for (uint32_t i = 0; i < module.exports.size(); ++i) {
        const Extern item = instance->exportAt(i);
        Rooted<Value> value{item.kind == ExternKind::Function ? functionObject(item.func, module.exports[i].index)
                                                              : wrapperOf(item.entity)};
        const Value name = rtMakeString(module.text(module.exports[i].name));
        bronze_elem_set(exports.get().rawBits(), name.rawBits(), value.get().rawBits(), true);
    }
    runtime::rtFreezeObject(exports.get());
    return exports.get();
}

uint64_t construct(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Instance")};
    RootedArgs args{argc, argv};
    const char* api = "WebAssembly.Instance()";
    const ModuleData* module = moduleOf(args[0]);
    if (!module) rtThrowTypeError(std::string(api) + ": Argument 0 must be a WebAssembly.Module");
    Rooted<Value> imports{args[1]};
    return instantiate(*module, imports, prototype, api).rawBits();
}

uint64_t exportsGet(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    receiver<Instance>(self, ClassId::Instance, "Instance.exports");
    return weakGet(threadState().exportsOf, Value(self)).rawBits();
}

constexpr Attribute kAttributes[] = {{"exports", &exportsGet, nullptr}};

}  // namespace

Value instantiate(const ModuleData& data, Rooted<Value>& imports, Rooted<Value>& prototype, const char* api) {
    if (!imports.get().isUndefined() && !imports.get().isObject()) {
        rtThrowTypeError(std::string(api) + ": Argument 1 must be an object");
    }
    if (imports.get().isUndefined() && needsImports(data)) {
        rtThrowTypeError(std::string(api) + ": Imports argument must be present and must be an object");
    }
    // A copy: the caller's Module may die while an import's getter runs.
    const ModuleData module = data;
    ImportReader reader(module, api);
    const std::span<const Extern> externs = reader.read(imports);
    Pinned<Instance> instance;
    callWasm([&] { instance = Instance::instantiate(module.compiled, externs); });
    Rooted<Value> object{wrapNew(instance.get(), ClassId::Instance, prototype)};
    Rooted<Value> exports{makeExports(instance.get())};
    weakSet(threadState().exportsOf, object, exports);
    return object.get();
}

const ClassSpec& instanceClass() {
    static constexpr ClassSpec kSpec{"Instance", &construct, 1, {}, kAttributes, {}};
    return kSpec;
}

}  // namespace bronze::wasm::api

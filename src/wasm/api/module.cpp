#include "wasm/api/internal.h"

#include "runtime/builtin_web_internal.h"
#include "runtime/rt_convert.h"

// WebAssembly.Module.

namespace bronze::wasm::api {

using runtime::rtThrowTypeError;

namespace {

uint64_t construct(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Module")};
    RootedArgs args{argc, argv};
    const char* api = "WebAssembly.Module()";
    std::vector<uint8_t> bytes = readBytes(args[0], api);
    ModuleData data;
    data.builtins = readCompileOptions(args[1], api);
    CompileResult result = compileBytes(std::move(bytes), data.builtins, api);
    if (!result.compiled) throwError(ErrorClass::CompileError, result.error);
    data.compiled = std::move(result.compiled);
    return makeModule(data, prototype).rawBits();
}

// The module of a static method's argument. The caller keeps the argument.
const ModuleData& moduleArgument(Value value, const char* where) {
    const ModuleData* data = moduleOf(value);
    if (!data) {
        rtThrowTypeError(std::string("WebAssembly.Module.") + where +
                         ": Argument 0 must be a WebAssembly.Module");
    }
    return *data;
}

void addText(Rooted<Value>& descriptor, const char* name, std::string_view text) {
    Rooted<Value> value{runtime::rtMakeString(text)};
    define(descriptor, name, value);
}

uint64_t exports(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    const wasm::Module& module = moduleArgument(args[0], "exports()").compiled->module();
    Rooted<Value> list{Value(bronze_create_array(0))};
    for (const Export& item : module.exports) {
        Rooted<Value> descriptor{plainObject()};
        addText(descriptor, "name", module.text(item.name));
        addText(descriptor, "kind", externKindName(item.kind));
        bronze_array_append(list.get().rawBits(), descriptor.get().rawBits());
    }
    return list.get().rawBits();
}

uint64_t imports(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    const ModuleData& data = moduleArgument(args[0], "imports()");
    const wasm::Module& module = data.compiled->module();
    Rooted<Value> list{Value(bronze_create_array(0))};
    for (const Import& item : module.imports) {
        if (data.builtins.supplies(module, item)) continue;
        Rooted<Value> descriptor{plainObject()};
        addText(descriptor, "module", module.text(item.module));
        addText(descriptor, "name", module.text(item.name));
        addText(descriptor, "kind", externKindName(item.kind));
        bronze_array_append(list.get().rawBits(), descriptor.get().rawBits());
    }
    return list.get().rawBits();
}

uint64_t customSections(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    const wasm::Module& module = moduleArgument(args[0], "customSections()").compiled->module();
    if (args.count() < 2) {
        rtThrowTypeError("WebAssembly.Module.customSections(): Argument 1 is required");
    }
    Rooted<Value> string{runtime::rtValueToString(args[1])};
    const std::string wanted = utf8(string.get());
    Rooted<Value> list{Value(bronze_create_array(0))};
    for (const CustomSection& section : module.customSections) {
        if (module.text(section.name) != wanted) continue;
        const std::span<const uint8_t> payload = module.range(section.payload);
        const Value buffer = runtime::web_detail::makeArrayBuffer(payload.data(), payload.size());
        bronze_array_append(list.get().rawBits(), buffer.rawBits());
    }
    return list.get().rawBits();
}

constexpr Method kStatics[] = {
    {"exports", &exports, 1},
    {"imports", &imports, 1},
    {"customSections", &customSections, 2},
};

}  // namespace

const ClassSpec& moduleClass() {
    static constexpr ClassSpec kSpec{"Module", &construct, 1, {}, {}, kStatics};
    return kSpec;
}

}  // namespace bronze::wasm::api

bronze_add_module(wasm
    SOURCES
        opcodes.cpp
        reader.cpp
        type_registry.cpp
        module.cpp
        module_decoder.cpp
        module_types.cpp
        module_segments.cpp
        names.cpp
        function_decoder.cpp
        function_ops.cpp
        function_gc.cpp
        function_legacy.cpp
    TEST_SOURCES
        wasm_tests.cpp
)

# The text format, to the binary one and back.
bronze_add_module(wasm_text
    SOURCES
        text/code_writer.cpp
        text/module_writer.cpp
        text/numbers.cpp
        text/printer.cpp
        text/sexpr.cpp
        text/type_printer.cpp
        text/type_writer.cpp
    DEPS
        wasm
    TEST_SOURCES
        text/text_tests.cpp
)

# The compiler of decoded modules (compile/) and the runtime under it (rt/).
bronze_add_module(wasm_rt
    SOURCES
        rt/signature.cpp
        rt/cells.cpp
        rt/store.cpp
        rt/memory.cpp
        rt/objects.cpp
        rt/instance.cpp
        rt/helpers.cpp
        compile/lower.cpp
        compile/lower_control.cpp
        compile/lower_calls.cpp
        compile/lower_gc.cpp
        compile/lower_scalar.cpp
        compile/lower_memory.cpp
        compile/lower_simd.cpp
        compile/lower_simd_int.cpp
        compile/frames.cpp
        compile/jit.cpp
        compile/thunks.cpp
        compile/compile.cpp
    DEPS
        abi
        wasm
    TEST_SOURCES
        wasm_rt_tests.cpp
    TEST_DEPS
        runtime
)
# As in codegen-brass: the runtime's headers without the runtime, since whoever
# links this supplies exactly one. The brass target is made later, by
# codegen-brass, and brings its own include directory.
target_include_directories(bronze_wasm_rt PUBLIC
    $<TARGET_PROPERTY:bronze_runtime,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(bronze_wasm_rt PUBLIC brass Threads::Threads)

# The specification's test scripts, for the CLI.
bronze_add_module(wasm_wast
    SOURCES
        text/wast.cpp
    DEPS
        wasm_text
        wasm_rt
)

# WASI preview 1, for the CLI: no realm has it, since it reaches files.
bronze_add_module(wasm_wasi
    SOURCES
        wasi/files.cpp
        wasi/host_files.cpp
        wasi/host_paths.cpp
        wasi/paths.cpp
        wasi/wasi.cpp
    DEPS
        wasm_rt
    TEST_SOURCES
        wasi/wasi_tests.cpp
    TEST_DEPS
        runtime
)

# The `WebAssembly` namespace. bronze::eval brings it to an executable of the
# static libraries; the shared runtime compiles these sources into itself.
bronze_add_module(wasm_api
    SOURCES
        api/clone.cpp
        api/compile.cpp
        api/functions.cpp
        api/instance.cpp
        api/js_string.cpp
        api/memory.cpp
        api/module.cpp
        api/objects.cpp
        api/promising.cpp
        api/realm.cpp
        api/table_global.cpp
        api/tag_exception.cpp
        api/types.cpp
        api/values.cpp
    DEPS
        wasm
        wasm_rt
        runtime
        embed
)

# Node's `WASI` class over wasm_wasi, for a host to hand to code it trusts.
bronze_add_module(wasm_wasi_class
    SOURCES
        wasi/wasi_class.cpp
    DEPS
        wasm_wasi
        wasm_api
        runtime
        embed
)

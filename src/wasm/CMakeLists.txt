bronze_add_module(wasm
    SOURCES
        opcodes.cpp
        reader.cpp
        module.cpp
        module_decoder.cpp
        module_segments.cpp
        names.cpp
        function_decoder.cpp
        function_ops.cpp
    TEST_SOURCES
        wasm_tests.cpp
)

# The compiler of decoded modules (compile/) and the runtime under it (rt/).
bronze_add_module(wasm_rt
    SOURCES
        rt/signature.cpp
        rt/store.cpp
        rt/memory.cpp
        rt/objects.cpp
        rt/instance.cpp
        rt/helpers.cpp
        compile/lower.cpp
        compile/lower_control.cpp
        compile/lower_calls.cpp
        compile/lower_scalar.cpp
        compile/lower_memory.cpp
        compile/lower_simd.cpp
        compile/lower_simd_int.cpp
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

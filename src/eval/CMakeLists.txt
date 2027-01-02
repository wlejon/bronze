bronze_add_module(eval
    SOURCES
        eval.cpp
        eval_front.cpp
        import_call.cpp
        module_steps.cpp
        classic_script.cpp
        script_scope.cpp
        aot_module.cpp
        jit_tier2_specializer.cpp
        jit_tier2_snapshot.cpp
        jit_osr_entry.cpp
        code_cache.cpp
        code_cache_build.cpp
        code_cache_trim.cpp
        code_cache_native.cpp
        native_build_process.cpp
        code_cache_optimized.cpp
        bronze_c_api.cpp
        debug_eval.cpp
        scoped_function.cpp
    DEPS
        lex
        parse
        ast
        types
        lower
        il
        opt_pipeline
        codegen_brass
        wasm_api
        runtime
        embed
        support
        modules
        selfhost_il
    TEST_SOURCES
        eval_custom_mir_tests.cpp
        bronze_c_api_tests.cpp
        bridge_verifier_tests.cpp
        gc_rooting_tests.cpp
        profiler_loader_tests.cpp
        threads_ending_tests.cpp
        large_function_tests.cpp
        empty_handle_tests.cpp
        realm_end_tests.cpp
        selfhosted_objects_tests.cpp
        debug_tests.cpp
        debug_report_tests.cpp
        named_global_tests.cpp
        scoped_function_tests.cpp
        script_scope_tests.cpp
        native_build_tests.cpp
    TEST_DEPS
        codegen_brass
)
target_include_directories(bronze_eval PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
)
# Pure-C11 compilation guard for the public C embedding header.
add_library(bronze_c_headers_check OBJECT "${CMAKE_CURRENT_SOURCE_DIR}/c_api_pure_c_check.c")
set_target_properties(bronze_c_headers_check PROPERTIES COMPILE_OPTIONS "")
target_include_directories(bronze_c_headers_check PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_compile_features(bronze_c_headers_check PRIVATE c_std_11)
if(MSVC)
    target_compile_options(bronze_c_headers_check PRIVATE /W4 /WX)
else()
    target_compile_options(bronze_c_headers_check PRIVATE
        -Wall -Wextra -Wpedantic -Wstrict-prototypes -Werror)
endif()
if(TARGET bronze_eval_tests)
    add_dependencies(bronze_eval_tests bronze_c_headers_check)
endif()
# The code cache identifies its own binary with dladdr.
if(NOT WIN32)
    target_link_libraries(bronze_eval PUBLIC ${CMAKE_DL_LIBS})
endif()

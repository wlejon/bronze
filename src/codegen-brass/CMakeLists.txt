# brass, through cmake/bro_deps.cmake: an outer project's brass target, else
# the ../brass working tree beside the top-level project, else the head of
# brass's main, fetched. A BRASS_ROOT environment
# variable or -DBRASS_ROOT names another tree to build it from. BRASS_ROOT in
# the cache then reports the tree chosen (the runtimes read brass's headers
# from it). brass is always compiled in this build tree, never linked prebuilt:
# the backend and the runtime cross a C++ boundary that needs one compiler and
# one CRT on both sides, which a library built elsewhere cannot promise.
if(NOT TARGET brass)
    if(DEFINED ENV{BRASS_ROOT} AND NOT "$ENV{BRASS_ROOT}" STREQUAL "")
        set(FETCHCONTENT_SOURCE_DIR_BRASS "$ENV{BRASS_ROOT}")
    elseif(BRASS_ROOT AND NOT BRASS_ROOT STREQUAL _BRONZE_BRASS_ROOT_CHOSEN)
        set(FETCHCONTENT_SOURCE_DIR_BRASS "${BRASS_ROOT}")
    endif()
    bro_dependency(brass)
    set(BRASS_ROOT "${brass_SOURCE_DIR}" CACHE PATH "brass source tree" FORCE)
    set(_BRONZE_BRASS_ROOT_CHOSEN "${brass_SOURCE_DIR}" CACHE INTERNAL "")
elseif(DEFINED brass_SOURCE_DIR AND NOT BRASS_ROOT)
    set(BRASS_ROOT "${brass_SOURCE_DIR}" CACHE PATH "brass source tree" FORCE)
endif()

add_library(bronze_codegen_brass STATIC
    brass_backend.cpp
    brass_backend_bcr1.cpp
    brass_backend_chunks.cpp
    brass_backend_debug.cpp
    brass_backend_sections.cpp
    brass_fn_cache.cpp
    codegen_report.cpp
    mir_extract.cpp
    size_report.cpp
    tier_functions.cpp
    brass_symbol_registration.cpp
    brass_tiered_engine.cpp
    brass_tiered_image.cpp
    cold_companion.cpp
    cold_companion_build.cpp
    deopt_sites.cpp
    il_to_brass_ast.cpp
    module_image.cpp
    host_fast_thunks.cpp
    native_mir_fusion.cpp
    js_autodiff.cpp
    js_autodiff_lower.cpp
    # il2mir: the bronze IL → brass MIR translator.
    il2mir/il_alloc_lowering.cpp
    il2mir/il_bridge_verifier.cpp
    il2mir/il_elem_lowering.cpp
    il2mir/il_elem_view_fast.cpp
    il2mir/il_has_lowering.cpp
    il2mir/il_iter_lowering.cpp
    il2mir/il_env_lowering.cpp
    il2mir/il_ic_lowering.cpp
    il2mir/il_lowering.cpp
    il2mir/il_lowering_calls.cpp
    il2mir/il_call_entry.cpp
    il2mir/il_prop_stubs.cpp
    il2mir/il_method_stub.cpp
    il2mir/il_special_stubs.cpp
    il2mir/il_fast_stubs.cpp
    il2mir/il_view_stubs.cpp
    il2mir/il_lowering_coro.cpp
    il2mir/il_lowering_eh.cpp
    il2mir/il_lowering_bool.cpp
    il2mir/il_lowering_hoist.cpp
    il2mir/il_lowering_types.cpp
    il2mir/il_lowering_loc.cpp
    il2mir/il_lowering_inst.cpp
    il2mir/il_lowering_lazy.cpp
    il2mir/il_lowering_shared.cpp
    il2mir/il_lowering_cold.cpp
    il2mir/il_lowering_ops.cpp
    il2mir/il_lowering_dynamic.cpp
    il2mir/il_lowering_numeric.cpp
    il2mir/il_lowering_wrapper.cpp
    il2mir/il_module_symbols.cpp
    il2mir/il_pipeline.cpp
    il2mir/il_property_lowering.cpp
    il2mir/il_lowering_resume.cpp
    il2mir/il_lowering_exit.cpp
    il2mir/il_lowering_module.cpp
    il2mir/il_lowering_parallel.cpp
    il2mir/il_lowering_spec.cpp
    il2mir/il_lowering_spec_shape.cpp
    il2mir/il_lowering_literal.cpp
    il2mir/il_translator.cpp
)
add_library(bronze::codegen_brass ALIAS bronze_codegen_brass)

target_include_directories(bronze_codegen_brass PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
if(DEFINED BRASS_ROOT AND EXISTS "${BRASS_ROOT}/include")
    target_include_directories(bronze_codegen_brass PUBLIC "${BRASS_ROOT}/include")
endif()

find_package(Threads REQUIRED)

set(BRASS_LIB brass)
set(PLATFORM_LIBS)
if(NOT MSVC)
    set(PLATFORM_LIBS ${CMAKE_DL_LIBS} m)
endif()

# bronze::runtime is deliberately NOT linked here, although the tiered engine
# and the symbol registration include runtime headers and call into it. This
# library reaches a host through bronze::cli, and a host that loads compiled
# modules links bronze::runtime_shared instead: naming the static runtime here
# would put a second runtime (second heap, key registry, shadow stack) into that
# process — bro aborts at boot with "Rooted<> with no ShadowStackFrame open".
# Whoever links this library supplies exactly one runtime: bronze::eval and the
# tests link the static one, runtime_shared compiles its own.
target_include_directories(bronze_codegen_brass PUBLIC
    $<TARGET_PROPERTY:bronze_runtime,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(bronze_codegen_brass PUBLIC
    bronze::abi
    bronze::ast
    bronze::codegen
    bronze::il
    bronze::lex
    bronze::lower
    bronze::parse
    bronze::support
    bronze::types
    ${BRASS_LIB}
    Threads::Threads
    ${PLATFORM_LIBS}
)

# brass_tiered_engine.cpp jitVerifiesMir: verify in-process MIR in Debug and in
# bronze's own test builds, not in a host's release build.
if(BRONZE_BUILD_TESTS)
    target_compile_definitions(bronze_codegen_brass PRIVATE BRONZE_VERIFY_MIR_DEFAULT=1)
else()
    target_compile_definitions(bronze_codegen_brass PRIVATE
        BRONZE_VERIFY_MIR_DEFAULT=$<IF:$<CONFIG:Debug>,1,0>)
endif()

if(MSVC)
    target_compile_options(bronze_codegen_brass PRIVATE /W4 /WX /permissive- /wd4324 /wd4702)
    target_compile_definitions(bronze_codegen_brass PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(bronze_codegen_brass PRIVATE
        -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-trigraphs
        $<$<COMPILE_LANGUAGE:CXX>:-Wno-invalid-offsetof>)
    # GCC 12's -Wrestrict false positive inside std::string's char_traits,
    # as for every bronze_module (cmake/bronze_module.cmake).
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(bronze_codegen_brass PRIVATE -Wno-restrict -Wno-error=array-bounds -Wno-error=stringop-overflow)
    endif()
endif()

if(BRONZE_BUILD_TESTS)
    add_executable(bronze_il_mir_tv_tests
        il_mir_tv_tests.cpp
        il_mir_tv_math_calls_tests.cpp
        il_mir_tv_rich_tests.cpp
        operator_proof_tests.cpp
        property_proof_tests.cpp
        define_proof_tests.cpp
        element_proof_tests.cpp
        super_proof_tests.cpp
        upkeep_proof_tests.cpp
        conversion_proof_tests.cpp
        method_proof_tests.cpp
        to_primitive_proof_tests.cpp
        typed_array_tv_tests.cpp
    )
    target_link_libraries(bronze_il_mir_tv_tests PRIVATE
        bronze::check
        bronze::codegen_brass
        bronze::runtime
        doctest::doctest
    )
    if(MSVC)
        target_compile_options(bronze_il_mir_tv_tests PRIVATE /W4 /WX /permissive- /wd4324 /wd4702)
    else()
        target_compile_options(bronze_il_mir_tv_tests PRIVATE
            -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-trigraphs
            $<$<COMPILE_LANGUAGE:CXX>:-Wno-invalid-offsetof>)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(bronze_il_mir_tv_tests PRIVATE -Wno-restrict -Wno-error=array-bounds -Wno-error=stringop-overflow)
        endif()
    endif()
    add_test(NAME bronze_il_mir_tv_tests COMMAND bronze_il_mir_tv_tests)
endif()

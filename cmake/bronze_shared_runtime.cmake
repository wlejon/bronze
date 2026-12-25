# bronze's runtime as a DLL/.so/.dylib, for a host that LOADS compiled modules
# instead of linking them.
#
# The static path is the one a standalone `bronze build` takes and it is not
# touched here: `bronze_runtime`, `bronze_rt` and every module that links them
# are exactly what they were. This target is an ADDITION — a second image built
# from the same sources — and the reason it exists is the one thing a static
# runtime cannot do: a host process that dlopen's two compiled modules must
# have ONE runtime in it. Two static copies means two heaps, two exception
# cells and two key registries, and a value handed from one module to the other
# is an address in a semispace the other collector is free to reuse.
#
# Which is why the sources are COMPILED AGAIN rather than pulled out of the
# static archives. Reusing the archives would need whole-archive tricks on
# Windows and -fPIC archives on ELF, and the second of those changes the code
# generated for the static build to serve the shared one. A separate
# compilation costs build time and nothing else.
#
# What is in the image: the runtime, the two libraries it owns (json, regex),
# the ABI translation unit, the `WebAssembly` namespace (over the static
# archives of its compiler and runtime) and the embed API. embed belongs here because the
# host↔runtime boundary is a C++ one — embed calls the runtime through C++
# types (ObjectHeader, Rooted, Heap&) that no export list can carry across a
# library boundary. Inside the DLL those calls are ordinary internal calls, and
# what the host sees is embed's own annotated surface.
#
# src/rt is NOT here: it defines `main`.

option(BRONZE_BUILD_SHARED_RUNTIME
       "Build bronze's runtime as a shared library (the loadable-module host path)"
       ${BRONZE_IS_TOP_LEVEL})
option(BRONZE_SHARED_INITIAL_EXEC_TLS
       "Use initial-exec TLS model for bronze_runtime_shared on Linux (faster, but disables dlopen)"
       ON)

if(NOT BRONZE_BUILD_SHARED_RUNTIME)
    return()
endif()

find_package(Threads REQUIRED)

include(${CMAKE_CURRENT_LIST_DIR}/bronze_abi_exports.cmake)

# Everything the shared runtime is built from, read off the static targets
# rather than relisted. A source added to src/runtime/CMakeLists.txt is in this
# image the moment it is in that one — the same "one list, two consumers"
# discipline the ABI registry follows.
#
# One source is left out, and it is left out for the same reason it exists:
# src/embed/embed_run.cpp is the translation unit that NAMES `bronze_main` and
# `bronze_object_abi_fingerprint`, quarantined there so that only a host with a
# statically linked module ever pulls it in. A shared runtime has no linked
# module by definition — its modules arrive at run time, under whatever names
# `--entry-symbol` gave them — so the two symbols would be unresolved externals
# in a library that can never define them. `runMain` and `runProgram` are
# therefore absent from the shared runtime; `runEntry` (embed_module.cpp) is
# the same sequence with the entry passed in, which is what a loading host has.
set(_bronze_shared_sources "")
set(_bronze_shared_excluded embed_run.cpp)
foreach(_mod IN ITEMS abi json regex runtime embed eval wasm_api)
    get_target_property(_mod_dir bronze_${_mod} SOURCE_DIR)
    get_target_property(_mod_srcs bronze_${_mod} SOURCES)
    foreach(_src IN LISTS _mod_srcs)
        if(NOT _src IN_LIST _bronze_shared_excluded)
            list(APPEND _bronze_shared_sources "${_mod_dir}/${_src}")
        endif()
    endforeach()
endforeach()

set(BRONZE_SHARED_RUNTIME_DIR "${CMAKE_BINARY_DIR}/shared" CACHE INTERNAL
    "Where the shared runtime, its import library and anything that loads it live")

bronze_abi_export_files("${CMAKE_CURRENT_SOURCE_DIR}/src/abi/bronze_abi.h"
                        "${CMAKE_CURRENT_BINARY_DIR}"
                        _bronze_abi_def _bronze_abi_ver _bronze_abi_exp)

add_library(bronze_runtime_shared SHARED ${_bronze_shared_sources})
add_library(bronze::runtime_shared ALIAS bronze_runtime_shared)

# The self-hosted builtins (src/selfhost), which the static runtime takes
# through its link interface.
set_source_files_properties(${BRONZE_SELFHOST_OBJECTS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
target_sources(bronze_runtime_shared PRIVATE ${BRONZE_SELFHOST_OBJECTS})
add_dependencies(bronze_runtime_shared bronze_selfhost)

target_include_directories(bronze_runtime_shared
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
if(DEFINED BRASS_ROOT AND EXISTS "${BRASS_ROOT}/include")
    target_include_directories(bronze_runtime_shared PUBLIC $<BUILD_INTERFACE:${BRASS_ROOT}/include>)
elseif(TARGET brass)
    target_include_directories(bronze_runtime_shared PUBLIC
        $<BUILD_INTERFACE:$<TARGET_PROPERTY:brass,INTERFACE_INCLUDE_DIRECTORIES>>)
endif()

target_link_libraries(bronze_runtime_shared PRIVATE
    bronze::lex
    bronze::parse
    bronze::ast
    bronze::types
    bronze::lower
    bronze::il
    bronze::opt_pipeline
    bronze::codegen_brass
    bronze::wasm_rt
    bronze::wasm
    bronze::support
    bronze::modules
    bronze::selfhost_il
    Threads::Threads
)
if(UNIX)
    target_link_libraries(bronze_runtime_shared PRIVATE ${CMAKE_DL_LIBS})
endif()

# BRONZE_ABI_FINGERPRINT, copied off the target that computes it rather than
# recomputed: two hashes of one header are two chances to disagree.
get_target_property(_bronze_abi_defs bronze_abi INTERFACE_COMPILE_DEFINITIONS)
# Its C++ interface hands strings and vectors over, so what links it deletes
# blocks made here: they share one operator new.
target_link_libraries(bronze_runtime_shared PUBLIC "$<BUILD_INTERFACE:brass::fast_new>")

target_compile_definitions(bronze_runtime_shared PUBLIC ${_bronze_abi_defs})

# The export macro's two states (src/embed/embed.h has the contract): the
# library is BUILDING the boundary, anything that links this target is USING
# it. Neither is defined for the static libraries, where the macro expands to
# nothing and the static path stays byte-identical.
target_compile_definitions(bronze_runtime_shared PRIVATE BRONZE_EMBED_SHARED_BUILD)

# The runtime's thread-locals as the executable's own: the library is always
# loaded at startup (a built program's DT_NEEDED, or libbro's), never
# dlopen'd, so its TLS block sits at a fixed offset from the thread pointer and
# a read is one instruction. Under the default model for a shared object every
# read called __tls_get_addr, 8-10% of an AOT program's time in object_graph
# and mesh_churn_2k. Compiled modules are dlopen'd but reach thread state
# through the pinned TLS register, not C++ thread_local.
if(BRONZE_SHARED_INITIAL_EXEC_TLS AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT APPLE AND NOT WIN32)
    target_compile_options(bronze_runtime_shared PRIVATE -ftls-model=initial-exec)
    # brass's own thread-locals (the generated-code entry scopes, the GC's
    # thread state, exception state) are linked into this library from the
    # static brass archive, compiled as PIC: without the same model every
    # call into generated code from the runtime (a sort comparator, a host
    # callback) paid __tls_get_addr for each. Executables relax the access at
    # link time anyway, so the archive's other users lose nothing.
    if(TARGET brass)
        target_compile_options(brass PRIVATE -ftls-model=initial-exec)
    endif()
endif()
target_compile_definitions(bronze_runtime_shared INTERFACE BRONZE_EMBED_SHARED)

set_target_properties(bronze_runtime_shared PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    EXPORT_NAME runtime_shared
    MACOSX_RPATH ON
    # CMake's "export everything" convenience is exactly what this target must
    # not do: the surface is the generated list plus the annotated C++ API.
    WINDOWS_EXPORT_ALL_SYMBOLS OFF
    RUNTIME_OUTPUT_DIRECTORY "${BRONZE_SHARED_RUNTIME_DIR}"
    LIBRARY_OUTPUT_DIRECTORY "${BRONZE_SHARED_RUNTIME_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${BRONZE_SHARED_RUNTIME_DIR}")

if(MSVC)
    # C4702 (unreachable code) off: `return rtThrowTypeError(...).rawBits();`
    # is the runtime's raising idiom (exception.h), and the code after a
    # [[noreturn]] call is unreachable on purpose. MSVC only reports it in an
    # unoptimised build, so without this a Debug build of the runtime (every
    # sibling's windows-msvc-debug CI job) fails under /WX while Release is clean.
    target_compile_options(bronze_runtime_shared PRIVATE
        $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /permissive- /utf-8 /wd4324 /wd4702>)
    target_compile_definitions(bronze_runtime_shared PRIVATE _CRT_SECURE_NO_WARNINGS)
    # A .def source is how CMake spells /DEF: for the MSVC-family linkers.
    target_sources(bronze_runtime_shared PRIVATE ${_bronze_abi_def})
    set_source_files_properties(${_bronze_abi_def} PROPERTIES GENERATED TRUE)
    # A shipped Release runtime that cannot be symbolized is a runtime whose
    # cost can only ever be attributed to "the nearest export before here",
    # and the exports are the API surface, not the helpers that do the work.
    # /Zi is a debug-INFORMATION switch: it does not change what the optimizer
    # emits. /DEBUG does change the LINKER's defaults, silently turning off
    # /OPT:REF, so it is named back on. Identical-code folding stays off in
    # every configuration (bronze_module.cmake says why): natives are
    # interned by code pointer, and a fold makes two builtins one object.
    target_compile_options(bronze_runtime_shared PRIVATE
        $<$<CONFIG:Release,MinSizeRel>:/Z7>)
    target_link_options(bronze_runtime_shared PRIVATE
        /FORCE:MULTIPLE
        /OPT:NOICF
        $<$<CONFIG:Release,MinSizeRel>:/DEBUG>
        $<$<CONFIG:Release,MinSizeRel>:/OPT:REF>)
else()
    target_compile_options(bronze_runtime_shared PRIVATE
        -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-trigraphs
        $<$<COMPILE_LANGUAGE:CXX>:-Wno-invalid-offsetof>)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(bronze_runtime_shared PRIVATE -Wno-restrict -Wno-error=array-bounds -Wno-error=stringop-overflow)
    endif()
    # brass's throw and personality routines are defined as brass_default_*;
    # the canonical names generated code binds are aliases only this image
    # defines (brass/runtime/exception.hpp).
    foreach(_name IN LISTS BRONZE_ABI_BRASS_SYSV_ALIASES)
        string(REGEX REPLACE "^brass_" "brass_default_" _internal "${_name}")
        if(APPLE)
            target_link_options(bronze_runtime_shared PRIVATE
                "LINKER:-alias,_${_internal},_${_name}")
        else()
            target_link_options(bronze_runtime_shared PRIVATE
                "LINKER:--defsym=${_name}=${_internal}")
        endif()
    endforeach()
    foreach(_name IN LISTS BRONZE_ABI_BRASS_PLAIN)
        if(APPLE)
            target_link_options(bronze_runtime_shared PRIVATE "LINKER:-u,_${_name}")
        else()
            target_link_options(bronze_runtime_shared PRIVATE "LINKER:--undefined=${_name}")
        endif()
    endforeach()
    if(APPLE)
        target_link_options(bronze_runtime_shared PRIVATE
            "LINKER:-exported_symbols_list,${_bronze_abi_exp}")
        set_property(TARGET bronze_runtime_shared APPEND
                     PROPERTY LINK_DEPENDS ${_bronze_abi_exp})
    else()
        target_link_options(bronze_runtime_shared PRIVATE
            "LINKER:--version-script,${_bronze_abi_ver}"
            "LINKER:-Bsymbolic-functions")
        set_property(TARGET bronze_runtime_shared APPEND
                     PROPERTY LINK_DEPENDS ${_bronze_abi_ver})
    endif()
endif()

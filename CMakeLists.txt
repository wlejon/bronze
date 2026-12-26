cmake_minimum_required(VERSION 3.24)

# Is bronze the build, or a piece of someone else's? bro consumes it with
# add_subdirectory, and the two things a subproject must not do are decide the
# toolchain (the outer project already did) and register tests into the outer
# project's ctest. `PROJECT_IS_TOP_LEVEL` cannot answer this: it is set by
# project(), and the toolchain block below has to run before that call.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(BRONZE_IS_TOP_LEVEL ON)
else()
    set(BRONZE_IS_TOP_LEVEL OFF)
endif()

# vcpkg toolchain. Resolution order (same pattern as bro):
#   1. -DCMAKE_TOOLCHAIN_FILE=... on the command line (respected as-is)
#   2. $VCPKG_ROOT environment variable
#   3. Known machine locations (D:/vcpkg is where bro builds from)
#
# Skipped entirely for a subproject: a toolchain file takes effect at the
# top-level project() call and nowhere else, so setting one here would either
# be ignored or — worse, on a fresh cache — fight the host's own choice.
if(BRONZE_IS_TOP_LEVEL AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VCPKG_ROOT})
        set(_bronze_vcpkg_root "$ENV{VCPKG_ROOT}")
    else()
        foreach(_candidate "D:/vcpkg" "$ENV{HOME}/vcpkg" "${CMAKE_CURRENT_SOURCE_DIR}/../vcpkg")
            if(EXISTS "${_candidate}/scripts/buildsystems/vcpkg.cmake")
                set(_bronze_vcpkg_root "${_candidate}")
                message(STATUS "vcpkg: auto-detected at ${_bronze_vcpkg_root}")
                break()
            endif()
        endforeach()
    endif()
    if(DEFINED _bronze_vcpkg_root)
        set(CMAKE_TOOLCHAIN_FILE "${_bronze_vcpkg_root}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
    endif()
endif()


# brass generates code for x86_64 and AArch64 alike, so bronze builds for
# the host's own architecture on macOS too - native arm64 on Apple Silicon.
# -DCMAKE_OSX_ARCHITECTURES=x86_64 still builds (and, under Rosetta, tests)
# the x86_64 flavour there.

# C is enabled solely for src/abi/abi_check.c, which compiles the
# generated-code ABI header as pure C to keep C++ types out of it.
project(bronze VERSION 0.1.0 LANGUAGES C CXX)

# Dependencies (cmake/bro_deps.cmake): the ../brass working tree beside the
# top-level project, else the head of brass's main, fetched (a release tag's
# cmake/bro_lock.cmake fixes the commit). A project embedding bronze (bro)
# resolves brass first, and its choice wins.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/bro_deps.cmake)
bro_dependency(brass GITHUB wlejon/brass PIN_ONLY)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)

# The runtime's C++ -> compiled-code trampoline is assembly
# (src/runtime/enter_js*.{asm,S}). Enabled here rather than in src/runtime
# because the shared runtime (cmake/bronze_shared_runtime.cmake) compiles the
# same source from this directory's scope, and a language enabled in a
# subdirectory is not known to its parent.
if(MSVC)
    enable_language(ASM_MASM)
    # A JS throw is a C++ exception that leaves the runtime's extern "C"
    # entry points (runtime/exception.h), so the compiler must not assume
    # those never throw: /EHs, not CMake's default /EHsc, whose `c` would let
    # a caller of one drop the destructors (Rooted) an unwind has to run.
    string(REPLACE "/EHsc" "/EHs" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    # The VS generator's MSBuild runs projects in parallel but cl compiles a
    # project's sources one at a time unless /MP is given.
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/MP>)
else()
    enable_language(ASM)
endif()

include(cmake/bronze_module.cmake)

# Every doctest binary, every add_test, and the oracle suite hang off this one
# switch. Default is "am I the build" — a host embedding bronze wants the
# libraries and neither the test executables nor doctest as a dependency, and
# a bronze developer must never have to remember to turn its own ratchets on.
option(BRONZE_BUILD_TESTS "Build bronze's test binaries and register its ctest tests" OFF)
option(BRONZE_BUILD_CLI "Build bronze CLI executable and driver" ${BRONZE_IS_TOP_LEVEL})
option(BRONZE_INSTALL "Generate CMake install rules for bronze" ${BRONZE_IS_TOP_LEVEL})

if(BRONZE_BUILD_TESTS)
    enable_testing()
    find_package(doctest CONFIG REQUIRED)
    # doctest before 2.4.12 prints a C-string message as its address; see the
    # header for why every bronze test message is one.
    if(doctest_VERSION VERSION_LESS 2.4.12 AND NOT MSVC)
        set_property(TARGET doctest::doctest APPEND PROPERTY INTERFACE_COMPILE_OPTIONS
            "$<$<COMPILE_LANGUAGE:CXX>:-include>"
            "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/tests/doctest_cstr_messages.h>")
    endif()
endif()

add_subdirectory(src/abi)
add_subdirectory(src/support)
add_subdirectory(src/lex)
add_subdirectory(src/ast)
add_subdirectory(src/parse)
add_subdirectory(src/il)
add_subdirectory(src/json)
add_subdirectory(src/regex)
add_subdirectory(src/wasm)
add_subdirectory(src/modules)
add_subdirectory(src/types)
add_subdirectory(src/lower)
add_subdirectory(src/opt/core)
add_subdirectory(src/opt/spec)
add_subdirectory(src/opt/speculate)
add_subdirectory(src/opt/inline)
add_subdirectory(src/opt/redundancy)
add_subdirectory(src/opt/repr)
add_subdirectory(src/opt/pipeline)
add_subdirectory(src/check)
add_subdirectory(src/codegen)
add_subdirectory(src/codegen-brass)
add_subdirectory(src/rt)
add_subdirectory(src/runtime)
add_subdirectory(src/embed)
add_subdirectory(src/eval)
if(BRONZE_BUILD_CLI OR BRONZE_BUILD_TESTS OR BRONZE_IS_TOP_LEVEL)
    add_subdirectory(src/cli)
endif()
add_subdirectory(src/selfhost)
# The runtime again, as a DLL/.so/.dylib. After every module it is built from,
# because it reads their source lists off the targets rather than relisting
# them. It needs no backend: the backend is what EMITS a loadable module, the
# runtime is only what one links against.
include(cmake/bronze_shared_runtime.cmake)
add_subdirectory(src/host)

if(BRONZE_INSTALL)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/bronze"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_access.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_bind.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_bind_codec.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_bind_watch.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_clone.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_debug.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_coverage.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_heap_report.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_fast_call.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_gc.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_handle.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_host_class.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_native.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_object_builder.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_options.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_profiler.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_typed_array.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_value.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/embed/embed_wasm.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/embed")
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/support/debug_script.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/support")
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/compartment.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/host_globals.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/host_interrupt.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/interpreted_frames.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/native_handle.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/profiler.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/value.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/runtime")
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/bronze_abi.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/bronze_abi_functions.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/bronze_abi_handle.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/bronze_abi_layout.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/bronze_abi_tls.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/bronze_host_fast.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/bronze_native_type.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/abi")

    if(TARGET bronze)
        install(TARGETS bronze
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    endif()
    if(TARGET bronze_host)
        if(WIN32)
            install(TARGETS bronze_host
                RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
        else()
            install(TARGETS bronze_host
                RUNTIME DESTINATION "${CMAKE_INSTALL_LIBDIR}")
        endif()
    endif()
    if(TARGET bronze_runtime_shared)
        install(TARGETS bronze_runtime_shared
            EXPORT bronzeTargets
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

        install(EXPORT bronzeTargets
            FILE bronzeTargets.cmake
            NAMESPACE bronze::
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/bronze")

        configure_package_config_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/bronzeConfig.cmake.in"
            "${CMAKE_CURRENT_BINARY_DIR}/bronzeConfig.cmake"
            INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/bronze")

        write_basic_package_version_file(
            "${CMAKE_CURRENT_BINARY_DIR}/bronzeConfigVersion.cmake"
            VERSION ${PROJECT_VERSION}
            COMPATIBILITY SameMajorVersion)

        install(FILES
            "${CMAKE_CURRENT_BINARY_DIR}/bronzeConfig.cmake"
            "${CMAKE_CURRENT_BINARY_DIR}/bronzeConfigVersion.cmake"
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/bronze")

        if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
            set(BRONZE_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
            set(BRONZE_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
        else()
            # Any absolute root works for the relative walk ("/" is not one on Windows).
            set(_bronze_pc_root "${PROJECT_BINARY_DIR}/pc-root")
            file(RELATIVE_PATH _bronze_pc_rel "${_bronze_pc_root}/${CMAKE_INSTALL_LIBDIR}/pkgconfig" "${_bronze_pc_root}")
            string(REGEX REPLACE "/$" "" _bronze_pc_rel "${_bronze_pc_rel}")
            set(BRONZE_PC_PREFIX "\${pcfiledir}/${_bronze_pc_rel}")
            set(BRONZE_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
        endif()
        if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
            set(BRONZE_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
        else()
            set(BRONZE_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
        endif()
        set(BRONZE_PC_CFLAGS "")
        if(WIN32)
            set(BRONZE_PC_CFLAGS " -DBRONZE_EMBED_SHARED")
        endif()
        set(BRONZE_PC_LIBS_PRIVATE "")
        if(APPLE)
            set(BRONZE_PC_LIBS_PRIVATE "-lpthread -lc++")
        elseif(UNIX)
            set(BRONZE_PC_LIBS_PRIVATE "-lpthread -ldl -lm -lstdc++")
        endif()
        configure_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/bronze.pc.in"
            "${CMAKE_CURRENT_BINARY_DIR}/bronze.pc"
            @ONLY)
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/bronze.pc"
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
    endif()
endif()

if(BRONZE_IS_TOP_LEVEL)
    add_subdirectory(tools)

    # Self-compiled oracle runner: bronze compiles tests/oracle/run.js into a
    # native executable (`bronze-oracle`) and CTest executes it across all
    # modes (plus the three.js and pixi.js milestones) with zero Python.
    enable_testing()
    if(CMAKE_CONFIGURATION_TYPES)
        set(_bronze_oracle_dir "${CMAKE_BINARY_DIR}/oracle/$<CONFIG>")
    else()
        set(_bronze_oracle_dir "${CMAKE_BINARY_DIR}/oracle")
    endif()
    set(_bronze_oracle_exe "${_bronze_oracle_dir}/bronze-oracle${CMAKE_EXECUTABLE_SUFFIX}")
    add_custom_command(
        OUTPUT "${_bronze_oracle_exe}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_bronze_oracle_dir}"
        COMMAND $<TARGET_FILE:bronze> build "${CMAKE_CURRENT_SOURCE_DIR}/tests/oracle/run.js" -o "${_bronze_oracle_exe}"
        DEPENDS bronze bronze_host
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/oracle/run.js"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/oracle/adversarial.js"
        COMMENT "Building self-compiled bronze-oracle executable"
        VERBATIM)
    add_custom_target(bronze_oracle ALL DEPENDS "${_bronze_oracle_exe}")

    add_test(NAME oracle
        COMMAND "${_bronze_oracle_exe}"
                --bronze $<TARGET_FILE:bronze>
                --cases-dir "${CMAKE_CURRENT_SOURCE_DIR}/tests/oracle"
                --modes run,aot,profile,switch,adversarial,threejs)
    add_test(NAME oracle_pixi
        COMMAND "${_bronze_oracle_exe}"
                --bronze $<TARGET_FILE:bronze>
                --cases-dir "${CMAKE_CURRENT_SOURCE_DIR}/tests/oracle"
                --modes pixi)
    set_tests_properties(oracle_pixi PROPERTIES LABELS "pixi")

    add_test(NAME oracle_fast
        COMMAND "${_bronze_oracle_exe}"
                --bronze $<TARGET_FILE:bronze>
                --cases-dir "${CMAKE_CURRENT_SOURCE_DIR}/tests/oracle"
                --modes run,aot,profile,switch
                --manifest "${CMAKE_CURRENT_SOURCE_DIR}/tests/oracle/fast_manifest.txt"
                --work "${CMAKE_BINARY_DIR}/oracle/work-fast")
    set_tests_properties(oracle_fast PROPERTIES LABELS "fast")
endif()




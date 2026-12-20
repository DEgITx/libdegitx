# Helpers that declare components, tests, benchmarks and fuzz targets in one consistent way.

include_guard(GLOBAL)

# degitx_add_component(<name>
#     SOURCES <files...>                      # portable headers and sources
#     [WINDOWS_SOURCES <files...>]            # platform/*_windows.cpp
#     [POSIX_SOURCES <files...>]              # every non-Windows target
#     [LINUX_SOURCES <files...>]              # Linux and Android (shared kernel APIs)
#     [ANDROID_SOURCES <files...>]
#     [APPLE_SOURCES <files...>]              # macOS and iOS
#     [PRIVATE_HEADERS <files...>]            # included only by the component's own sources
#     [PUBLIC_DEPS <targets...>]
#     [PRIVATE_DEPS <targets...>])
#
# Creates the static library degitx_<name> with alias degitx::<name>. The include root is
# src/ (plus the generated-header directory), so code includes <degitx/<name>/<file>.hpp>.
#
# With DEGITX_SHARED (ADR 0020), degitx_<name> is an object library instead: src/CMakeLists.txt
# links every component's objects into the one shared library degitx_shared, and degitx::<name>
# is an interface target that links it, so tests and consumers use the library's exports, never
# a second copy of its objects. Inside src/, components therefore refer to each other as
# degitx_<name> (the object library), not degitx::<name>: dependencies given as degitx::<name>
# here are mapped to it.
#
# The public headers (every *.hpp of the lists except platform/ and PRIVATE_HEADERS) form the
# target's HEADERS file set, which is what install() copies (ADR 0019). PRIVATE_HEADERS is for a
# header outside platform/ that a public one must never reach, such as one that includes a
# third-party library's headers.
function(degitx_add_component name)
    cmake_parse_arguments(PARSE_ARGV 1 ARG ""
        ""
        "SOURCES;WINDOWS_SOURCES;POSIX_SOURCES;LINUX_SOURCES;ANDROID_SOURCES;APPLE_SOURCES;PRIVATE_HEADERS;PUBLIC_DEPS;PRIVATE_DEPS")
    if(ARG_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "degitx_add_component(${name}): unknown arguments ${ARG_UNPARSED_ARGUMENTS}")
    endif()

    set(sources ${ARG_SOURCES})
    if(DEGITX_SYSTEM STREQUAL "windows")
        list(APPEND sources ${ARG_WINDOWS_SOURCES})
    else()
        list(APPEND sources ${ARG_POSIX_SOURCES})
    endif()
    if(DEGITX_SYSTEM STREQUAL "linux" OR DEGITX_SYSTEM STREQUAL "android")
        list(APPEND sources ${ARG_LINUX_SOURCES})
    endif()
    if(DEGITX_SYSTEM STREQUAL "android")
        list(APPEND sources ${ARG_ANDROID_SOURCES})
    endif()
    if(DEGITX_SYSTEM STREQUAL "macos" OR DEGITX_SYSTEM STREQUAL "ios")
        list(APPEND sources ${ARG_APPLE_SOURCES})
    endif()

    list(APPEND sources ${ARG_PRIVATE_HEADERS})

    set(public_headers)
    set(other_sources)
    foreach(source IN LISTS sources)
        if(source MATCHES "\\.hpp$" AND NOT source MATCHES "(^|/)platform/"
           AND NOT source IN_LIST ARG_PRIVATE_HEADERS)
            list(APPEND public_headers ${source})
        else()
            list(APPEND other_sources ${source})
        endif()
    endforeach()

    set(target degitx_${name})
    if(DEGITX_SHARED)
        add_library(${target} OBJECT ${other_sources})
        # <degitx/core/export.hpp>: export, not import, while compiling the library itself. On
        # ELF and Mach-O only what is marked DEGITX_API is visible, as on Windows.
        target_compile_definitions(${target} PRIVATE DEGITX_BUILDING_LIBRARY)
        set_target_properties(${target} PROPERTIES
            POSITION_INDEPENDENT_CODE ON
            CXX_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON)
        add_library(${target}_interface INTERFACE)
        target_link_libraries(${target}_interface INTERFACE degitx_shared)
        add_library(degitx::${name} ALIAS ${target}_interface)
    else()
        add_library(${target} STATIC ${other_sources})
        add_library(degitx::${name} ALIAS ${target})
        set_target_properties(${target} PROPERTIES EXPORT_NAME ${name})
        # A static library ends up in shared ones too: a plugin, a language binding, a library
        # built on this one. Without PIC that fails to link (ELF: the thread-locals' relocations).
        if(NOT DEFINED CMAKE_POSITION_INDEPENDENT_CODE)
            set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
        endif()
    endif()
    # The base directories are the include root in the build tree, privately and for consumers;
    # the installed package puts the file set under <prefix>/include instead.
    target_sources(${target} PUBLIC
        FILE_SET HEADERS
        BASE_DIRS "${PROJECT_SOURCE_DIR}/src" "${DEGITX_GENERATED_DIR}"
        FILES ${public_headers})
    list(TRANSFORM ARG_PUBLIC_DEPS REPLACE "^degitx::" "degitx_")
    list(TRANSFORM ARG_PRIVATE_DEPS REPLACE "^degitx::" "degitx_")
    target_link_libraries(${target} PUBLIC ${ARG_PUBLIC_DEPS} PRIVATE ${ARG_PRIVATE_DEPS})
    degitx_target_options(${target} LIBRARY)

    # Header check (own builds only): every public header compiles on its own, as the only
    # include of a translation unit. This proves headers are self-contained and puts header-only
    # code (templates) under the library's warnings and clang-tidy.
    if(DEGITX_BUILD_TESTS)
        set(header_units)
        foreach(source IN LISTS sources)
            if(source MATCHES "\\.hpp$" AND NOT source MATCHES "(^|/)platform/")
                set(unit "${CMAKE_CURRENT_BINARY_DIR}/header_check/${source}.cpp")
                file(CONFIGURE OUTPUT "${unit}" CONTENT "#include <degitx/${name}/${source}>\n")
                list(APPEND header_units "${unit}")
            endif()
        endforeach()
        if(header_units)
            add_library(${target}_header_check OBJECT ${header_units})
            target_link_libraries(${target}_header_check PRIVATE ${target})
            degitx_target_options(${target}_header_check LIBRARY)
        endif()
    endif()

    set_property(GLOBAL APPEND PROPERTY DEGITX_COMPONENTS ${name})
endfunction()

# degitx_add_test(<component> SOURCES <files...> [DEPS <targets...>])
#
# One GTest executable per component: degitx_test_<component>. Tests are discovered at ctest
# time (PRE_TEST), which keeps building independent of running. Cross-compiled test binaries
# (Android, iOS) are not registered with ctest; tools/android-test.ps1 runs them on a device.
function(degitx_add_test component)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "SOURCES;DEPS")
    set(target degitx_test_${component})
    add_executable(${target} ${ARG_SOURCES})
    target_link_libraries(${target} PRIVATE degitx::${component} ${ARG_DEPS}
                                            GTest::gtest GTest::gmock GTest::gtest_main)
    # Shared test helpers: #include <support/...>.
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/tests")
    degitx_target_options(${target} TEST)
    if(NOT CMAKE_CROSSCOMPILING)
        gtest_discover_tests(${target} DISCOVERY_MODE PRE_TEST TEST_PREFIX "${component}.")
    endif()
endfunction()

# degitx_add_bench(<component> SOURCES <files...> [DEPS <targets...>])
#
# One Google Benchmark executable per component: degitx_bench_<component>. A smoke test that
# runs every benchmark for a single iteration is registered, so benchmarks cannot rot.
function(degitx_add_bench component)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "SOURCES;DEPS")
    set(target degitx_bench_${component})
    add_executable(${target} ${ARG_SOURCES})
    target_link_libraries(${target} PRIVATE degitx::${component} ${ARG_DEPS}
                                            benchmark::benchmark benchmark::benchmark_main)
    degitx_target_options(${target} BENCH)
    if(NOT CMAKE_CROSSCOMPILING)
        add_test(NAME bench_smoke.${component}
                 COMMAND ${target} --benchmark_min_time=1x)
        set_tests_properties(bench_smoke.${component} PROPERTIES LABELS bench)
    endif()
endfunction()

# degitx_add_fuzz(<name> SOURCES <files...> [DEPS <targets...>])
#
# The source defines LLVMFuzzerTestOneInput. The seed corpus lives in fuzz/corpus/<name>/.
#  - DEGITX_BUILD_FUZZ=ON: builds the libFuzzer executable degitx_fuzz_<name> and registers a
#    ctest that fuzzes for DEGITX_FUZZ_SECONDS, writing new inputs to the build tree only.
#  - otherwise, with tests on: builds degitx_fuzz_replay_<name>, which runs every corpus file
#    once, so crash reproducers stay regression tests on every platform and compiler.
function(degitx_add_fuzz name)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "SOURCES;DEPS")
    set(corpus "${PROJECT_SOURCE_DIR}/fuzz/corpus/${name}")
    if(NOT IS_DIRECTORY "${corpus}")
        message(FATAL_ERROR "degitx_add_fuzz(${name}): missing seed corpus ${corpus}")
    endif()

    if(DEGITX_BUILD_FUZZ)
        set(target degitx_fuzz_${name})
        add_executable(${target} ${ARG_SOURCES})
        target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/fuzz")
        target_link_libraries(${target} PRIVATE ${ARG_DEPS})
        degitx_target_options(${target} FUZZ)
        set(work "${CMAKE_CURRENT_BINARY_DIR}/corpus/${name}")
        file(MAKE_DIRECTORY "${work}")
        # -timeout: an input that runs this long is a hang; libFuzzer reports it with the input
        # (its default, 20 min, lets ctest kill the run first and the input is lost).
        add_test(NAME fuzz.${name}
                 COMMAND ${target} -max_total_time=${DEGITX_FUZZ_SECONDS} -timeout=25
                         -print_final_stats=1 "${work}" "${corpus}"
                 WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
        set_tests_properties(fuzz.${name} PROPERTIES LABELS fuzz)
    elseif(DEGITX_BUILD_TESTS)
        set(target degitx_fuzz_replay_${name})
        add_executable(${target} ${ARG_SOURCES} "${PROJECT_SOURCE_DIR}/fuzz/replay_main.cpp")
        target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/fuzz")
        target_link_libraries(${target} PRIVATE ${ARG_DEPS})
        degitx_target_options(${target} TEST)
        if(NOT CMAKE_CROSSCOMPILING)
            add_test(NAME fuzz_replay.${name} COMMAND ${target} "${corpus}")
            set_tests_properties(fuzz_replay.${name} PROPERTIES LABELS fuzz_replay)
        endif()
    endif()
endfunction()

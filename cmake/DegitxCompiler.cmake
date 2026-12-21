# Toolchain checks and per-target compiler settings.
#
# Every setting here is applied per target through degitx_target_options(). Nothing touches
# global CMAKE_<LANG>_FLAGS, so including libdegitx in another project never changes the
# consumer's own flags.

include_guard(GLOBAL)

include(CheckCXXSourceCompiles)

# --- Target platform ---------------------------------------------------------------------------

# CMake sets ANDROID only with the NDK's toolchain file. With CC and CXX pointed at the NDK's
# <triple><api>-clang wrappers it reports plain Linux, and only the compiler knows better.
if(NOT ANDROID AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    check_cxx_source_compiles("
#if !defined(__ANDROID__)
#error not Android
#endif
int main() { return 0; }" DEGITX_COMPILER_TARGETS_ANDROID)
endif()

if(ANDROID OR DEGITX_COMPILER_TARGETS_ANDROID)
    set(DEGITX_SYSTEM "android")
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(DEGITX_SYSTEM "ios")
elseif(APPLE)
    set(DEGITX_SYSTEM "macos")
elseif(WIN32)
    set(DEGITX_SYSTEM "windows")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(DEGITX_SYSTEM "linux")
else()
    message(FATAL_ERROR "degitx: unsupported target system '${CMAKE_SYSTEM_NAME}'")
endif()

# 64-bit and 32-bit targets (x64, arm64; x86 with SSE2, armv7). A preset for a 32-bit target sets
# DEGITX_EXPECTED_POINTER_SIZE, so a build in the wrong toolchain environment (an x64 MSVC shell for
# an x86 preset) stops here instead of producing binaries for the other architecture.
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "degitx: unsupported pointer size '${CMAKE_SIZEOF_VOID_P}'")
endif()
if(DEFINED DEGITX_EXPECTED_POINTER_SIZE AND NOT CMAKE_SIZEOF_VOID_P EQUAL DEGITX_EXPECTED_POINTER_SIZE)
    message(FATAL_ERROR
        "degitx: the preset targets ${DEGITX_EXPECTED_POINTER_SIZE}-byte pointers, but the compiler "
        "produces ${CMAKE_SIZEOF_VOID_P}-byte ones. On Windows enter the matching environment "
        "(. tools/dev-env.ps1 -Arch x86 for x86 presets) in a new shell and configure with --fresh.")
endif()

check_cxx_source_compiles("
#if !defined(__i386__) && !defined(_M_IX86)
#error not x86
#endif
int main() { return 0; }" DEGITX_TARGET_X86_32)
if(DEGITX_TARGET_X86_32 AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
   AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    # See <degitx/core/platform.hpp>: Clang miscompiles coroutines for the 32-bit MSVC ABI.
    message(FATAL_ERROR "degitx: clang-cl is not supported for 32-bit x86 Windows; use MSVC")
endif()

if(DEFINED CMAKE_CXX_BYTE_ORDER AND NOT CMAKE_CXX_BYTE_ORDER STREQUAL "LITTLE_ENDIAN")
    message(FATAL_ERROR "degitx: only little-endian targets are supported")
endif()

# --- Compiler minimums (keep in sync with <degitx/core/platform.hpp> and CLAUDE.md) -------------

set(_degitx_cxx_id "${CMAKE_CXX_COMPILER_ID}")
set(_degitx_cxx_version "${CMAKE_CXX_COMPILER_VERSION}")
if(_degitx_cxx_id STREQUAL "MSVC" AND _degitx_cxx_version VERSION_LESS "19.44")
    message(FATAL_ERROR "degitx: MSVC 19.44 (VS 2022 17.14) or newer is required")
elseif(_degitx_cxx_id STREQUAL "GNU" AND _degitx_cxx_version VERSION_LESS "14")
    message(FATAL_ERROR "degitx: GCC 14 or newer is required")
elseif(_degitx_cxx_id STREQUAL "AppleClang" AND _degitx_cxx_version VERSION_LESS "16")
    message(FATAL_ERROR "degitx: Apple Clang 16 (Xcode 16) or newer is required")
elseif(_degitx_cxx_id STREQUAL "Clang" AND _degitx_cxx_version VERSION_LESS "19")
    message(FATAL_ERROR "degitx: Clang 19 or newer is required")
endif()

if(MINGW)
    message(WARNING "degitx: MinGW is not a supported target; use it only for local warning checks")
endif()

# MSVC-style command line: cl.exe or clang-cl.
if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(DEGITX_MSVC_FRONTEND ON)
else()
    set(DEGITX_MSVC_FRONTEND OFF)
endif()

if(DEGITX_CLANG_TIDY)
    find_program(DEGITX_CLANG_TIDY_EXE NAMES clang-tidy-19 clang-tidy REQUIRED)
endif()

# --- Warnings ----------------------------------------------------------------------------------

set(_degitx_warnings_msvc
    /W4
    /w14062 # enumerator not handled in switch
    /w14242 /w14254 # narrowing conversions
    /w14263 # member function hides a virtual function
    /w14265 # class with virtual functions has a non-virtual destructor
    /w14296 # expression is always true/false
    /w14826 # sign-extending conversion
    /w14905 /w14906 # string literal casts
    /w14928 # illegal copy-initialization
)

set(_degitx_warnings_gnu
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wnon-virtual-dtor
    -Wold-style-cast
    -Woverloaded-virtual
    -Wcast-align
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough
    -Wundef
    -Wmissing-declarations
)
set(_degitx_warnings_gcc_only -Wduplicated-cond -Wduplicated-branches -Wlogical-op)
set(_degitx_warnings_clang_only -Wextra-semi -Wcomma -Wnull-dereference)

# --- Public API -------------------------------------------------------------------------------

# Applies degitx language level, warnings and sanitizers to a target.
#   KIND: LIBRARY | TEST | BENCH | FUZZ
function(degitx_target_options target kind)
    target_compile_features(${target} PUBLIC cxx_std_20)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)

    if(DEGITX_MSVC_FRONTEND)
        target_compile_options(${target} PRIVATE ${_degitx_warnings_msvc} /permissive- /utf-8
                                                 /Zc:inline /EHsc)
        if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(${target} PRIVATE /Zc:preprocessor /Zc:__cplusplus
                                                     /volatile:iso)
        else()
            # clang-cl understands GNU-style warning flags as well.
            target_compile_options(${target} PRIVATE -Wshadow -Wconversion -Wsign-conversion
                                                     -Wold-style-cast -Wundef
                                                     ${_degitx_warnings_clang_only})
        endif()
        if(DEGITX_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE ${_degitx_warnings_gnu})
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(${target} PRIVATE ${_degitx_warnings_gcc_only})
        else()
            target_compile_options(${target} PRIVATE ${_degitx_warnings_clang_only})
        endif()
        if(DEGITX_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()

    if(WIN32)
        # Keep <windows.h> lean and free of min/max macros wherever platform code includes it.
        target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    endif()

    if(DEGITX_TARGET_X86_32 AND NOT DEGITX_MSVC_FRONTEND)
        # <degitx/core/platform.hpp> requires SSE2 floating point on 32-bit x86: x87 keeps
        # intermediates in 80 bits and rounds differently. GCC's i686 default is x87, so the flags
        # are part of the libraries' interface. MSVC and clang-cl default to SSE2.
        if(kind STREQUAL "LIBRARY")
            target_compile_options(${target} PUBLIC -msse2 -mfpmath=sse)
        else()
            target_compile_options(${target} PRIVATE -msse2 -mfpmath=sse)
        endif()
    endif()

    if(CMAKE_SIZEOF_VOID_P EQUAL 4
       AND (DEGITX_SYSTEM STREQUAL "linux" OR DEGITX_SYSTEM STREQUAL "android"))
        # 32-bit Linux and Android: a 64-bit off_t, so files past 2 GiB work (bionic supports it
        # from API 24), and on glibc 2.34+ a 64-bit time_t. Private: public headers include no OS
        # headers, so these never change the library's ABI. Bionic's 32-bit time_t stays 32-bit.
        target_compile_definitions(${target} PRIVATE _FILE_OFFSET_BITS=64)
        if(DEGITX_SYSTEM STREQUAL "linux")
            target_compile_definitions(${target} PRIVATE _TIME_BITS=64)
        endif()
    endif()

    _degitx_apply_sanitizers(${target} ${kind})

    if(kind STREQUAL "LIBRARY" AND DEGITX_CLANG_TIDY)
        set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${DEGITX_CLANG_TIDY_EXE}")
    endif()
endfunction()

function(_degitx_apply_sanitizers target kind)
    set(sanitizers ${DEGITX_SANITIZE})

    if(DEGITX_MSVC_FRONTEND AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        if("address" IN_LIST sanitizers)
            target_compile_options(${target} PRIVATE /fsanitize=address)
            # Libraries from vcpkg are not instrumented; without these the STL's container
            # annotations make the linker reject the mix (LNK2038 annotate_vector/string).
            target_compile_definitions(${target} PRIVATE _DISABLE_VECTOR_ANNOTATION
                                                         _DISABLE_STRING_ANNOTATION)
        endif()
        list(REMOVE_ITEM sanitizers address)
        if(sanitizers)
            message(FATAL_ERROR "degitx: MSVC supports only the 'address' sanitizer")
        endif()
        return()
    endif()

    set(flags "")
    if(sanitizers)
        list(JOIN sanitizers "," joined)
        list(APPEND flags -fsanitize=${joined} -fno-omit-frame-pointer)
        if("undefined" IN_LIST sanitizers)
            list(APPEND flags -fno-sanitize-recover=all)
            if("thread" IN_LIST sanitizers)
                # The vptr check probes memory with a pipe() of its own, which TSan then reports
                # as data races.
                list(APPEND flags -fno-sanitize=vptr)
            endif()
        endif()
    endif()
    if(DEGITX_BUILD_FUZZ)
        if(kind STREQUAL "FUZZ")
            list(APPEND flags -fsanitize=fuzzer)
        else()
            list(APPEND flags -fsanitize=fuzzer-no-link)
        endif()
    endif()

    if(flags)
        target_compile_options(${target} PRIVATE ${flags})
        target_link_options(${target} PRIVATE ${flags})
    endif()
endfunction()

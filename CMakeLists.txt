# ReXGlue SDK - Xbox 360 Recompilation Toolkit
cmake_minimum_required(VERSION 3.25)

if(APPLE)
    set(REXGLUE_LANGUAGES C CXX OBJC OBJCXX)
else()
    set(REXGLUE_LANGUAGES C CXX)
endif()

project(ReXGlue
    VERSION 0.10.0
    LANGUAGES ${REXGLUE_LANGUAGES}
    DESCRIPTION "Xbox 360 Recompilation SDK"
)
# Floor only: bump MAJOR.MINOR for API changes. Patch is derived from git tags
# in cmake/rex_version.cmake. See docs/RELEASING.md.

#==========================================================
# Build Options
#==========================================================
option(REXGLUE_BUILD_TESTS       "Build PPC instruction and unit tests" OFF)
option(REXGLUE_PPC_CORPUS        "Build the hardware-captured PPC test corpus (170,000 cases, label ppc_corpus)" OFF)
set(REXGLUE_PPC_CORPUS_DIR "" CACHE PATH "xenia-edge's src/xenia/cpu/ppc/testing, for REXGLUE_PPC_CORPUS")
set(REXGLUE_PPC_CORPUS_OVERLAY_DIR "" CACHE PATH "Optional: .s files that replace the corpus files of the same name (e.g. xenia-canary's versions)")
set(REXGLUE_PPC_CORPUS_SKIP_LIST "" CACHE STRING "Optional: the corpus skip list to use instead of the corpus' skip.txt; none: no skips")
set(REXGLUE_PPC_CORPUS_KNOWN_FAILURES "${CMAKE_CURRENT_SOURCE_DIR}/tests/ppc/corpus/known_failures.txt" CACHE FILEPATH "Expected failures for the selected PPC corpus")
set(REXGLUE_PPC_CORPUS_EXCLUDE_LIST "${CMAKE_CURRENT_SOURCE_DIR}/tests/ppc/corpus/assembler_unsupported.txt" CACHE FILEPATH "Files unavailable in the selected PPC corpus, one stem per line")
option(REXGLUE_ENABLE_SANITIZERS "Enable UndefinedBehaviorSanitizer (same as REXGLUE_SANITIZERS=undefined)" OFF)
set(REXGLUE_SANITIZERS "" CACHE STRING "Comma-separated clang sanitizers: address, undefined")
option(REXGLUE_BUILD_FUZZERS     "Build libFuzzer targets (tests/fuzz); best with REXGLUE_SANITIZERS=address" OFF)
option(REXGLUE_ENABLE_FIDELITYFX "Enable optional AMD FidelityFX integration (experimental)" OFF)
option(REXGLUE_ENABLE_TRACY                "Enable Tracy profiler integration" ON)
option(REXGLUE_ENABLE_PERF_COUNTERS        "Enable lightweight perf counter registry and overlay" ON)
option(REXGLUE_BUILD_SHADERS              "Add the rexglue_shaders target that regenerates the built-in shader headers" OFF)
# Propagate profiling defines globally (compiled out in Release)
if(REXGLUE_ENABLE_TRACY)
    add_compile_definitions($<$<NOT:$<CONFIG:Release>>:REXGLUE_ENABLE_PROFILING>)
endif()
if(REXGLUE_ENABLE_PERF_COUNTERS)
    add_compile_definitions($<$<NOT:$<CONFIG:Release>>:REXGLUE_ENABLE_PERF_COUNTERS>)
endif()

# Graphics backend selection
# D3D12: Windows only, ON by default.
# Vulkan: Cross-platform, ON by default on Linux, OFF by default on Windows.
if(WIN32)
    option(REXGLUE_USE_D3D12  "Enable D3D12 graphics backend" ON)
    option(REXGLUE_USE_VULKAN "Enable Vulkan graphics backend" OFF)
else()
    set(REXGLUE_USE_D3D12 OFF)
    option(REXGLUE_USE_VULKAN "Enable Vulkan graphics backend" ON)
endif()

if(NOT REXGLUE_USE_D3D12 AND NOT REXGLUE_USE_VULKAN)
    message(FATAL_ERROR "At least one graphics backend must be enabled (REXGLUE_USE_D3D12 or REXGLUE_USE_VULKAN)")
endif()

# Guest memory on Windows: the 0xE0000000 view starts 4 KB into physical memory. By default
# it is mapped there with placeholder views (VirtualAlloc2, MapViewOfFile3), so guest accesses
# are base + address and the build needs Windows 10 version 1803 or later. This option keeps the
# path for older Windows: the view is mapped 64 KB-aligned, 4 KB short, and every access at or
# above 0xE0000000 adds the 0x1000 back (a compare and a select on most of a game's accesses).
if(WIN32)
    option(REXGLUE_WIN32_ROUNDED_PHYSICAL_VIEW
        "Windows before 10 version 1803: add 0x1000 to guest accesses at 0xE0000000 and up" OFF)
endif()

# D3D11: experimental, Windows only, OFF by default. A third backend of
# rexgpu-xenos, chosen only explicitly (backend "d3d11"), never by "any". It
# reuses the DXBC shader translator of the D3D12 backend, so it needs D3D12.
if(WIN32)
    option(REXGLUE_USE_D3D11 "Enable the experimental D3D11 graphics backend" OFF)
else()
    set(REXGLUE_USE_D3D11 OFF)
endif()
if(REXGLUE_USE_D3D11 AND NOT REXGLUE_USE_D3D12)
    message(FATAL_ERROR "REXGLUE_USE_D3D11 requires REXGLUE_USE_D3D12")
endif()

if (REXGLUE_ENABLE_FIDELITYFX AND
    NOT (REXGLUE_USE_VULKAN OR REXGLUE_USE_D3D12))
    message(FATAL_ERROR
        "REXGLUE_ENABLE_FIDELITYFX requires at least one graphics backend")
endif()

# Root of the SDK source tree
set(REXGLUE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")

# SDK install support
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_helpers.cmake)

if(UNIX AND NOT APPLE)
    # Keep installed binaries self-contained by resolving shared libs relative
    # to the install prefix (for example, bin -> ../lib).
    set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
    list(APPEND CMAKE_INSTALL_RPATH
        "$ORIGIN"
        "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}"
    )
    set(CMAKE_INSTALL_RPATH_USE_LINK_PATH ON)
elseif(APPLE)
    # Use loader-relative install names on macOS so installed binaries remain
    # self-contained within the install prefix.
    list(APPEND CMAKE_INSTALL_RPATH
        "@loader_path"
        "@loader_path/../${CMAKE_INSTALL_LIBDIR}"
    )
    set(CMAKE_INSTALL_RPATH_USE_LINK_PATH ON)
endif()

# Enforce a Clang toolchain (LLVM Clang or Apple's Clang)
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$")
    message(FATAL_ERROR "ReXGlue requires the Clang compiler (LLVM Clang or AppleClang). Please set CMAKE_CXX_COMPILER to clang++")
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS "18.0")
        message(FATAL_ERROR "ReXGlue requires Clang 18 or newer (found ${CMAKE_CXX_COMPILER_VERSION})")
    endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS "16.0")
        message(FATAL_ERROR "ReXGlue requires AppleClang 16 or newer / Xcode 16+ for C++23 support (found ${CMAKE_CXX_COMPILER_VERSION})")
    endif()
endif()

# Enforce x64 architecture
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "ReXGlue only supports 64‑bit architectures (x86_64 or ARM64)")
endif()

# Set C++23 standard
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_DEBUG_POSTFIX d)
set(CMAKE_RELWITHDEBINFO_POSTFIX rd)

# CMAKE_<CONFIG>_POSTFIX seeds libraries only, so without this every config of an
# executable installs over the last one.
function(rex_config_postfix target)
    set_target_properties(${target} PROPERTIES
        DEBUG_POSTFIX "${CMAKE_DEBUG_POSTFIX}"
        RELWITHDEBINFO_POSTFIX "${CMAKE_RELWITHDEBINFO_POSTFIX}")
endfunction()

if(NOT WIN32)
    # Use appropriate code model based on architecture
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64" AND NOT APPLE)
        # Large code model on Linux x86_64 for linking with very large recompiled executables (35MB+).
        # macOS uses small: the ld64 linker on macOS 15+ rejects text relocations produced
        # by -mcmodel=large, and macOS maps binaries in the low address space so ±2GB is sufficient.
        add_compile_options(-mcmodel=large)
    else()
        add_compile_options(-mcmodel=small)
    endif()
    # Position-independent code for all targets
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

# Global compile options
# The floating-point model is set per directory further down, next to the
# add_subdirectory() calls of src/.
add_compile_options(
    -fno-strict-aliasing
    $<$<CONFIG:DEBUG>:-g>
    $<$<CONFIG:DEBUG>:-O0>
    $<$<CONFIG:RELEASE>:-O3>
    $<$<CONFIG:RELEASE>:-DNDEBUG>
    -fno-char8_t
)

if(NOT MSVC AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    add_compile_options(-msse4.1)
endif()

# Platform detection (supports AMD64 and ARM64)
set(REX_TARGET_PROCESSOR "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(LENGTH CMAKE_OSX_ARCHITECTURES REX_OSX_ARCH_COUNT)
    if(REX_OSX_ARCH_COUNT GREATER 1)
        message(FATAL_ERROR "ReXGlue macOS presets expect a single CMAKE_OSX_ARCHITECTURES value")
    endif()
    list(GET CMAKE_OSX_ARCHITECTURES 0 REX_TARGET_PROCESSOR)
endif()

if(WIN32)
    if(REX_TARGET_PROCESSOR MATCHES "AMD64|x86_64")
        set(REX_PLATFORM "win-amd64")
    elseif(REX_TARGET_PROCESSOR MATCHES "aarch64|ARM64|arm64")
        set(REX_PLATFORM "win-arm64")
    else()
        message(FATAL_ERROR "Unsupported Windows architecture: ${REX_TARGET_PROCESSOR}")
    endif()
    add_compile_definitions(REX_PLATFORM_WINDOWS=1)
    if(REXGLUE_WIN32_ROUNDED_PHYSICAL_VIEW)
        # The runtime and every caller of <rex/system/xmemory.h> or the generated code must agree;
        # rexruntime passes it on to the games (src/system/CMakeLists.txt).
        add_compile_definitions(REX_WIN32_ROUNDED_PHYSICAL_VIEW=1)
    endif()
elseif(UNIX AND NOT APPLE)
    if(REX_TARGET_PROCESSOR MATCHES "AMD64|x86_64")
        set(REX_PLATFORM "linux-amd64")
    elseif(REX_TARGET_PROCESSOR MATCHES "aarch64|ARM64|arm64")
        set(REX_PLATFORM "linux-arm64")
    else()
        set(REX_PLATFORM "linux-${REX_TARGET_PROCESSOR}")
    endif()
    add_compile_definitions(REX_PLATFORM_LINUX=1)
elseif(APPLE)
    if(REX_TARGET_PROCESSOR MATCHES "AMD64|x86_64")
        set(REX_PLATFORM "mac-amd64")
    elseif(REX_TARGET_PROCESSOR MATCHES "aarch64|ARM64|arm64")
        set(REX_PLATFORM "mac-arm64")
    else()
        set(REX_PLATFORM "mac-${REX_TARGET_PROCESSOR}")
    endif()
    add_compile_definitions(REX_PLATFORM_MAC=1)
else()
    message(FATAL_ERROR "Unsupported platform. ReXGlue supports Windows, Linux, and macOS only.")
endif()

# Build config as compile definition (multi-config generators don't know config at configure time)
add_compile_definitions(REXGLUE_BUILD_CONFIG="$<CONFIG>")

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rex_pch.cmake)

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rex_version.cmake)
rex_resolve_version(REXGLUE_FULL_VERSION
    FLOOR_MAJOR ${PROJECT_VERSION_MAJOR}
    FLOOR_MINOR ${PROJECT_VERSION_MINOR}
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

# Strip the -id trailer (if any) for the numeric-only version.
string(REGEX REPLACE "-.*$" "" REXGLUE_NUMERIC_VERSION "${REXGLUE_FULL_VERSION}")

# Parse up to 4 numeric components for consumers that want integer access.
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)(\\.([0-9]+))?(\\.([0-9]+))?" _ "${REXGLUE_NUMERIC_VERSION}")
set(REXGLUE_DERIVED_MAJOR "${CMAKE_MATCH_1}")
set(REXGLUE_DERIVED_MINOR "${CMAKE_MATCH_2}")
if(CMAKE_MATCH_4)
    set(REXGLUE_DERIVED_PATCH "${CMAKE_MATCH_4}")
else()
    set(REXGLUE_DERIVED_PATCH "0")
endif()
if(CMAKE_MATCH_6)
    set(REXGLUE_DERIVED_TWEAK "${CMAKE_MATCH_6}")
else()
    set(REXGLUE_DERIVED_TWEAK "0")
endif()

set(REXGLUE_FLOOR_VERSION
    "${REXGLUE_DERIVED_MAJOR}.${REXGLUE_DERIVED_MINOR}.${REXGLUE_DERIVED_PATCH}")

rex_version_channel(REXGLUE_VERSION_CHANNEL VERSION "${REXGLUE_FULL_VERSION}")

# Generate version header -- must run after REX_PLATFORM is set
# Timestamp is set at configure time -- intentionally not updated on every rebuild
string(TIMESTAMP REXGLUE_BUILD_TIMESTAMP "%Y%m%d_%H%M")
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/include/rex/version.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/rex/version.h
    @ONLY
)

# Sanitizers for debugging memory corruption and undefined behavior.
# REXGLUE_ENABLE_SANITIZERS is the old switch and means "undefined".
if(REXGLUE_ENABLE_SANITIZERS AND NOT REXGLUE_SANITIZERS)
    set(REXGLUE_SANITIZERS "undefined")
endif()
set(REXGLUE_OUTPUT_SUFFIX "")
if(REXGLUE_SANITIZERS)
    string(REPLACE "," ";" _rex_sanitizer_list "${REXGLUE_SANITIZERS}")
    foreach(_rex_sanitizer IN LISTS _rex_sanitizer_list)
        if(_rex_sanitizer STREQUAL "address")
            string(APPEND REXGLUE_OUTPUT_SUFFIX "-asan")
        elseif(_rex_sanitizer STREQUAL "undefined")
            string(APPEND REXGLUE_OUTPUT_SUFFIX "-ubsan")
        else()
            message(FATAL_ERROR "REXGLUE_SANITIZERS: unsupported sanitizer '${_rex_sanitizer}' (use address, undefined)")
        endif()
    endforeach()
    message(STATUS "Enabling sanitizers: ${REXGLUE_SANITIZERS}")
    # Guest memory is mapped at the first free 1 << n base (see Memory::Initialize),
    # so it does not collide with the ASan shadow.
    add_compile_options(-fsanitize=${REXGLUE_SANITIZERS} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${REXGLUE_SANITIZERS})
    if(WIN32 AND "address" IN_LIST _rex_sanitizer_list)
        # The Windows ASan runtime is a DLL and does not support the debug CRT.
        # Fuzzer builds switch to the static CRT below.
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
        add_link_options(-shared-libsan)
    endif()
endif()
if(REXGLUE_BUILD_FUZZERS)
    # Coverage for libFuzzer everywhere, third-party code included (libmspack is
    # the LZX decoder). The fuzzer executables add -fsanitize=fuzzer for main().
    # No indirect call coverage: its callback has no funclet bundle, so LLVM makes
    # an indirect call in a catch or cleanup funclet unreachable (int3 on Windows,
    # which ends the process with no report and no artifact).
    add_compile_options(-fsanitize=fuzzer-no-link -fno-sanitize-coverage=indirect-calls)
    if(WIN32)
        # clang_rt.fuzzer is built with the static CRT and without the MSVC STL
        # ASan container annotations, and lld-link rejects mixing either
        # (/failifmismatch). Each module then has its own CRT; with ASan the
        # static runtime thunk sends every module's heap to the ASan DLL, so
        # memory still crosses the rexruntime boundary safely.
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
        add_compile_definitions(_DISABLE_STRING_ANNOTATION _DISABLE_VECTOR_ANNOTATION)
    endif()
    string(APPEND REXGLUE_OUTPUT_SUFFIX "-fuzz")
endif()

# Output directories (multi-config appends /<Config>/ automatically). Sanitizer
# builds get their own directory so they never replace the normal binaries.
set(REXGLUE_OUTPUT_DIR "" CACHE PATH "Override the SDK binary directory (config appended by multi-config generators)")
if(NOT REXGLUE_OUTPUT_DIR)
    set(REXGLUE_OUTPUT_DIR "${REXGLUE_ROOT}/out/${REX_PLATFORM}${REXGLUE_OUTPUT_SUFFIX}")
endif()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${REXGLUE_OUTPUT_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${REXGLUE_OUTPUT_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${REXGLUE_OUTPUT_DIR}")

# The Windows ASan runtime DLL has to sit next to the executables.
if(WIN32 AND REXGLUE_SANITIZERS MATCHES "address")
    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=clang_rt.asan_dynamic-x86_64.dll
        OUTPUT_VARIABLE _rex_asan_dll
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT EXISTS "${_rex_asan_dll}")
        execute_process(
            COMMAND "${CMAKE_CXX_COMPILER}" -print-resource-dir
            OUTPUT_VARIABLE _rex_clang_resource_dir
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        set(_rex_asan_dll "${_rex_clang_resource_dir}/lib/windows/clang_rt.asan_dynamic-x86_64.dll")
    endif()
    if(NOT EXISTS "${_rex_asan_dll}")
        message(FATAL_ERROR "ASan runtime DLL not found: ${_rex_asan_dll}")
    endif()
    if(CMAKE_CONFIGURATION_TYPES)
        foreach(_rex_config IN LISTS CMAKE_CONFIGURATION_TYPES)
            file(COPY "${_rex_asan_dll}" DESTINATION "${REXGLUE_OUTPUT_DIR}/${_rex_config}")
        endforeach()
    else()
        file(COPY "${_rex_asan_dll}" DESTINATION "${REXGLUE_OUTPUT_DIR}")
    endif()
endif()

if(REXGLUE_BUILD_TESTS)
    list(APPEND CMAKE_MODULE_PATH "${REXGLUE_ROOT}/cmake")
    list(APPEND CMAKE_MODULE_PATH "${REXGLUE_ROOT}/thirdparty/catch2/extras")
endif()

# Third-party dependencies (vendored sources only)
add_subdirectory(thirdparty)

# Enable warnings after thirdparty. clang-cl reads -Wall as MSVC's /Wall
# (-Weverything), so it gets the clang flags through /clang:.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    add_compile_options(/clang:-Wall /clang:-Wextra)
else()
    add_compile_options(
        -Wall
        -Wextra
    )
endif()

include_directories(${REXGLUE_ROOT}/include)

# Whole-library optimization of the SDK's own code (src/: rexruntime, the GPU
# plugins, rexcodegen, the tools), set here after thirdparty so the vendored
# libraries keep their flags. A title links only the SDK's DLLs, so its
# generated code is never part of it. Clang's GNU driver only (the presets);
# off with sanitizers and fuzzers.
option(REXGLUE_LTO "ThinLTO for the SDK's own code in Release and RelWithDebInfo builds" ON)
# One docstring argument: CMake reads set() as a cache entry only when the
# docstring is a single argument, so adjacent string literals would turn this
# into a normal list variable.
set(REXGLUE_PGO "OFF" CACHE STRING
    "Profile-guided optimization of the SDK's own code: OFF, GENERATE (an instrumented build that writes .profraw files to REXGLUE_PGO_DIR/raw when the game exits) or USE (optimized with REXGLUE_PGO_PROFILE)")
set_property(CACHE REXGLUE_PGO PROPERTY STRINGS OFF GENERATE USE)
# CMAKE_SOURCE_DIR: the title's root when the SDK is its subdirectory.
set(REXGLUE_PGO_DIR "${CMAKE_SOURCE_DIR}/pgo" CACHE PATH
    "REXGLUE_PGO: where GENERATE writes raw profiles (raw/) and the merged profile goes")
set(REXGLUE_PGO_PROFILE "${REXGLUE_PGO_DIR}/rexglue.profdata" CACHE FILEPATH
    "REXGLUE_PGO=USE: the merged profile (llvm-profdata merge, target pgo-merge)")
# Instrumented counters are plain increments: a loop several threads run at once
# loses counts (a kernel loop run on three threads showed 14 of its 32
# iterations a call).
# Atomic increments count right but slow the instrumented game down; for
# profiles read as analysis, not needed to train PGO.
option(REXGLUE_PGO_ATOMIC_COUNTERS
    "REXGLUE_PGO=GENERATE and REXGLUE_RECOMP_PGO=generate: atomic profile counters (-fprofile-update=atomic)" OFF)
set(_rex_gnu_clang OFF)
if(CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$" AND
   NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(_rex_gnu_clang ON)
endif()
set(_rex_instrumented_build OFF)
if(REXGLUE_SANITIZERS OR REXGLUE_BUILD_FUZZERS)
    set(_rex_instrumented_build ON)
endif()
set(REXGLUE_LTO_ACTIVE OFF)
if(REXGLUE_LTO AND _rex_gnu_clang AND NOT _rex_instrumented_build)
    set(REXGLUE_LTO_ACTIVE ON)
    set(_rex_opt_config "$<CONFIG:Release,RelWithDebInfo>")
    add_compile_options("$<$<AND:${_rex_opt_config},$<COMPILE_LANGUAGE:C,CXX>>:-flto=thin>")
    add_link_options("$<${_rex_opt_config}:-flto=thin>")
    # The ThinLTO cache: a relink recompiles only the modules that changed.
    set(_rex_lto_cache "${CMAKE_BINARY_DIR}/lto-cache")
    if(WIN32)
        add_link_options("$<${_rex_opt_config}:-Wl,/lldltocache:${_rex_lto_cache}>")
    elseif(APPLE)
        add_link_options("$<${_rex_opt_config}:-Wl,-cache_path_lto,${_rex_lto_cache}>")
    else()
        add_link_options("$<${_rex_opt_config}:-Wl,--thinlto-cache-dir=${_rex_lto_cache}>")
    endif()
endif()
if(NOT REXGLUE_PGO STREQUAL "OFF")
    if(NOT _rex_gnu_clang OR _rex_instrumented_build)
        message(FATAL_ERROR "REXGLUE_PGO needs clang's GNU driver and no sanitizers or fuzzers")
    endif()
    get_filename_component(_rex_clang_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(REXGLUE_LLVM_PROFDATA llvm-profdata HINTS "${_rex_clang_dir}")
    if(REXGLUE_PGO STREQUAL "GENERATE")
        # One raw file per module (%m in the runtime's default name), merged
        # across runs; written when the process exits normally.
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-generate=${REXGLUE_PGO_DIR}/raw>")
        add_link_options("-fprofile-generate=${REXGLUE_PGO_DIR}/raw")
        if(REXGLUE_PGO_ATOMIC_COUNTERS)
            add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-update=atomic>")
        endif()
        # REX_PGO_REGISTER_MODULE (rex/pgo.h): each module's writer for the app's hard exit.
        add_compile_definitions(REXGLUE_PGO_GENERATE)
    elseif(REXGLUE_PGO STREQUAL "USE")
        if(NOT EXISTS "${REXGLUE_PGO_PROFILE}")
            message(FATAL_ERROR
                "REXGLUE_PGO=USE: no profile at ${REXGLUE_PGO_PROFILE}. Build the GENERATE preset, "
                "play, exit the game normally, then build the pgo-merge target of that build")
        endif()
        # Functions changed since the profile was taken are optimized as without one.
        add_compile_options(
            "$<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-use=${REXGLUE_PGO_PROFILE}>"
            "$<$<COMPILE_LANGUAGE:C,CXX>:-Wno-profile-instr-out-of-date>"
            "$<$<COMPILE_LANGUAGE:C,CXX>:-Wno-profile-instr-unprofiled>"
            "$<$<COMPILE_LANGUAGE:C,CXX>:-Wno-profile-instr-missing>")
        # A new profile reconfigures, and its hash in the flags rebuilds the SDK with it.
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${REXGLUE_PGO_PROFILE}")
        file(MD5 "${REXGLUE_PGO_PROFILE}" _rex_pgo_profile_md5)
        add_compile_definitions(REXGLUE_PGO_PROFILE_ID=${_rex_pgo_profile_md5})
    else()
        message(FATAL_ERROR "REXGLUE_PGO: '${REXGLUE_PGO}' (use OFF, GENERATE or USE)")
    endif()
    if(REXGLUE_LLVM_PROFDATA)
        # REXGLUE_RECOMP_PGO=generate (the title's generated/rexglue.cmake, set
        # by the same preset): the generated code's raw profiles too, apart.
        set(_rex_pgo_merge_recomp "")
        if(REXGLUE_RECOMP_PGO STREQUAL "generate")
            set(_rex_pgo_merge_recomp
                "-DRECOMP_RAW_DIR=${REXGLUE_PGO_DIR}/recomp-raw"
                "-DRECOMP_OUTPUT=${REXGLUE_PGO_DIR}/recomp.profdata")
        endif()
        add_custom_target(pgo-merge
            COMMAND "${CMAKE_COMMAND}" "-DPROFDATA=${REXGLUE_LLVM_PROFDATA}"
                    "-DRAW_DIR=${REXGLUE_PGO_DIR}/raw" "-DOUTPUT=${REXGLUE_PGO_PROFILE}"
                    ${_rex_pgo_merge_recomp}
                    -P "${REXGLUE_ROOT}/cmake/rexglue_pgo_merge.cmake"
            COMMENT "Merging the raw profiles in ${REXGLUE_PGO_DIR}"
            VERBATIM)
    else()
        message(WARNING "REXGLUE_PGO: llvm-profdata not found next to ${CMAKE_CXX_COMPILER}; "
                        "merge the profiles by hand")
    endif()
endif()

# Floating-point model, per directory (a subdirectory copies the options set
# here when it is added):
# - core, system and kernel (rexruntime: the kernel's sources join the target
#   src/system creates) run on guest threads, under the guest's FPSCR in the
#   host's MXCSR / FPCR: strict, so no floating-point operation is folded under
#   an assumed rounding mode or moved across a change of the environment.
# - the SDK's other code: the default model, which lets the compiler fold,
#   vectorize and move floating-point code, with contraction off so that no
#   a * b + c becomes a fused multiply-add (ARM64): results as under strict.
# - thirdparty and the tests: the default model, as the titles' generated code
#   (REXGLUE_RECOMP_OPTIONS adds none), so the ppc tests check the recompiled
#   instructions as the titles compile them.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(_rex_fp_host_option /clang:-ffp-contract=off)
else()
    set(_rex_fp_host_option -ffp-contract=off)
endif()
get_directory_property(_rex_compile_options COMPILE_OPTIONS)

add_compile_options(-ffp-model=strict)
add_subdirectory(src/core)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_rex_compile_options}")

add_compile_options(${_rex_fp_host_option})
add_subdirectory(src/filesystem)
add_subdirectory(src/ui)
add_subdirectory(src/input)
add_subdirectory(src/audio)
add_subdirectory(src/graphics)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_rex_compile_options}")

add_compile_options(-ffp-model=strict)
add_subdirectory(src/system)
add_subdirectory(src/kernel)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_rex_compile_options}")

add_compile_options(${_rex_fp_host_option})
add_subdirectory(src/codegen)
add_subdirectory(src/rexglue)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_rex_compile_options}")

#==========================================================
# Built-in shader regeneration (maintainers only)
#==========================================================
# The generated headers are checked in. With REXGLUE_BUILD_SHADERS=ON,
# `cmake --build <dir> --target rexglue_shaders` rebuilds them from the sources
# in src/graphics/shaders and src/ui/shaders (tools/shaders/build_shaders.py).
# SPIR-V tools come from the Vulkan SDK in VULKAN_SDK if set, otherwise they are
# built from the thirdparty submodules by tools/shaders/CMakeLists.txt.
if(REXGLUE_BUILD_SHADERS)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    find_program(REXGLUE_CLANG_FORMAT NAMES clang-format)
    set(REXGLUE_SHADERS_ARGS)
    if(REXGLUE_CLANG_FORMAT)
        list(APPEND REXGLUE_SHADERS_ARGS --clang-format "${REXGLUE_CLANG_FORMAT}")
    endif()
    if(NOT DEFINED ENV{VULKAN_SDK})
        set(REXGLUE_SHADER_TOOLS_DIR "${CMAKE_BINARY_DIR}/shader-tools")
        set(REXGLUE_SHADER_TOOLS_CONFIGURE_ARGS
            -S "${PROJECT_SOURCE_DIR}/tools/shaders"
            -B "${REXGLUE_SHADER_TOOLS_DIR}"
            -G "${CMAKE_GENERATOR}"
            -DCMAKE_BUILD_TYPE=Release
            "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
            "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}")
        if(CMAKE_GENERATOR_PLATFORM)
            list(APPEND REXGLUE_SHADER_TOOLS_CONFIGURE_ARGS -A "${CMAKE_GENERATOR_PLATFORM}")
        endif()
        add_custom_target(rexglue_shader_tools
            COMMAND "${CMAKE_COMMAND}" ${REXGLUE_SHADER_TOOLS_CONFIGURE_ARGS}
            COMMAND "${CMAKE_COMMAND}" --build "${REXGLUE_SHADER_TOOLS_DIR}" --config Release
            COMMENT "Building the SPIR-V shader tools from thirdparty..."
            USES_TERMINAL
            VERBATIM)
        list(APPEND REXGLUE_SHADERS_ARGS --tools-dir "${REXGLUE_SHADER_TOOLS_DIR}/bin")
    endif()
    add_custom_target(rexglue_shaders
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/shaders/build_shaders.py"
                ${REXGLUE_SHADERS_ARGS}
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        COMMENT "Regenerating the built-in shader headers..."
        USES_TERMINAL
        VERBATIM)
    if(TARGET rexglue_shader_tools)
        add_dependencies(rexglue_shaders rexglue_shader_tools)
    endif()
endif()

# Add tests subdirectory if tests are enabled
if(REXGLUE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(REXGLUE_BUILD_FUZZERS)
    add_subdirectory(tests/fuzz)
endif()

include(cmake/rexglue_link_audit.cmake)

# Print configuration summary
message(STATUS "===========================================")
message(STATUS "ReXGlue Configuration Summary:")
message(STATUS "  Version: ${REXGLUE_FULL_VERSION} (${REXGLUE_VERSION_CHANNEL})")
message(STATUS "  Platform: ${REX_PLATFORM}")
message(STATUS "  Compiler: ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  Configurations: ${CMAKE_CONFIGURATION_TYPES}")
message(STATUS "  Output Dir: ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
message(STATUS "  C++ Standard: C++${CMAKE_CXX_STANDARD}")
message(STATUS "  Graphics: D3D12=${REXGLUE_USE_D3D12} Vulkan=${REXGLUE_USE_VULKAN} D3D11=${REXGLUE_USE_D3D11}")
message(STATUS "  FidelityFX: ${REXGLUE_ENABLE_FIDELITYFX}")
message(STATUS "  Tracy: ${REXGLUE_ENABLE_TRACY}")
message(STATUS "  Perf Counters: ${REXGLUE_ENABLE_PERF_COUNTERS}")
message(STATUS "===========================================")

include(cmake/rexglue_export_targets.cmake)

# SDK install/export rules (skipped when consumed as a subdirectory)
if(PROJECT_IS_TOP_LEVEL)
    include(cmake/rexglue_devenv.cmake)
    include(cmake/rexglue_install.cmake)
else()
    # When consumed via add_subdirectory(), provide the same interface as find_package().
    # This sets REXGLUE_SHARE_DIR and makes rexglue_configure_target() available.
    set(REXGLUE_SHARE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/ui" PARENT_SCOPE)
    set(REXGLUE_SHARE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/ui")
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_helpers.cmake)
    foreach(target IN LISTS REXGLUE_INSTALL_TARGETS REXGLUE_INSTALL_FIDELITYFX_TARGETS)
        get_target_property(export_name ${target} EXPORT_NAME)
        if(NOT export_name)
            set(export_name ${target})
        endif()
        if(NOT TARGET rex::${export_name})
            add_library(rex::${export_name} ALIAS ${target})
        endif()
    endforeach()
endif()

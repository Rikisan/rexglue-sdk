#==========================================================
# rexglue_helpers.cmake
#
# Three helpers, each with a single responsibility:
#   rexglue_apply_target_settings(<target>)        - common compile/platform flags
#   rexglue_configure_target(<target>)             - host application
#   rexglue_configure_module_target(<target> ...)  - guest DLL module
# and rexglue_add_launcher(<target>) - the title's launcher (docs/launcher.md).
#==========================================================
include_guard(GLOBAL)

# This file's folder, for functions (inside one, CMAKE_CURRENT_LIST_DIR is the
# caller's). A global property: the SDK includes this file first, in its own
# directory scope, and include_guard skips the title's later include, so a
# variable set here would not reach the title's CMakeLists.
set_property(GLOBAL PROPERTY REXGLUE_HELPERS_DIR "${CMAKE_CURRENT_LIST_DIR}")

function(_rexglue_stage_macos_vulkan_runtime target_name)
    if(TARGET Vulkan::Loader AND TARGET MoltenVK::MoltenVK)
        set(_rexglue_vulkan_loader Vulkan::Loader)
        set(_rexglue_moltenvk MoltenVK::MoltenVK)
        # REXGLUE_ROOT is set only in the SDK's directory scope, not the title's.
        get_property(_rexglue_helpers_dir GLOBAL PROPERTY REXGLUE_HELPERS_DIR)
        set(_rexglue_moltenvk_icd "${_rexglue_helpers_dir}/MoltenVK_icd.json")
    elseif(TARGET rex::vulkan-loader AND TARGET rex::moltenvk)
        set(_rexglue_vulkan_loader rex::vulkan-loader)
        set(_rexglue_moltenvk rex::moltenvk)
        set(_rexglue_moltenvk_icd "${REXGLUE_MOLTENVK_ICD}")
    else()
        message(FATAL_ERROR "rexglue: pinned macOS Vulkan runtime targets are unavailable")
    endif()

    add_custom_command(TARGET ${target_name} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:${target_name}>/vulkan/lib"
            "$<TARGET_FILE_DIR:${target_name}>/vulkan/share/vulkan/icd.d"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:${_rexglue_vulkan_loader}>"
            "$<TARGET_FILE_DIR:${target_name}>/vulkan/lib/libvulkan.1.dylib"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:${_rexglue_moltenvk}>"
            "$<TARGET_FILE_DIR:${target_name}>/vulkan/lib/libMoltenVK.dylib"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_rexglue_moltenvk_icd}"
            "$<TARGET_FILE_DIR:${target_name}>/vulkan/share/vulkan/icd.d/MoltenVK_icd.json"
        VERBATIM
    )
endfunction()

#==========================================================
# rexglue_apply_target_settings(<target>) - Common flags
#
# Applied to both host apps and guest DLL modules. Compile/link flags only;
# runtime DLL staging is the host's job (see rexglue_configure_target).
#==========================================================
function(rexglue_apply_target_settings target_name)
    if(UNIX AND NOT APPLE)
        # Large executable support
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
            target_link_options(${target_name} PRIVATE -Wl,--no-relax)
            target_compile_options(${target_name} PRIVATE -mcmodel=large)
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
            target_compile_options(${target_name} PRIVATE -march=armv8-a)
        endif()
    endif()

    if(NOT MSVC)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
            target_compile_options(${target_name} PRIVATE -msse4.1)
        endif()
    endif()
endfunction()

#==========================================================
# rexglue_configure_target(<target>) - Host application
#
# Adds:
#   - SDL3 entry point source (windowed_app_main_sdl.cpp)
#   - ReXApp base class source (rex_app.cpp)
#   - Build-config define for the version stamp
#   - $ORIGIN RPATH on UNIX so the host finds librexruntime.so next to itself
#   - Windows POST_BUILD copy of TARGET_RUNTIME_DLLS and the FidelityFX DLLs.
#     Guest modules colocate with the host (see rexglue_configure_module_target),
#     so this single copy handles them transitively.
#==========================================================
function(rexglue_configure_target target_name)
    cmake_parse_arguments(ARG "" "SHADER_REPLACEMENTS;SHADER_CACHE" "GPU_PLUGINS" ${ARGN})

    target_sources(${target_name} PRIVATE
        ${REXGLUE_SHARE_DIR}/windowed_app_main_sdl.cpp
        ${REXGLUE_SHARE_DIR}/rex_app.cpp)

    target_compile_definitions(${target_name} PRIVATE
        REXGLUE_BUILD_CONFIG="$<CONFIG>")

    if(UNIX AND NOT APPLE)
        set_target_properties(${target_name} PROPERTIES
            INSTALL_RPATH "$ORIGIN"
            BUILD_WITH_INSTALL_RPATH ON
        )
    elseif(APPLE)
        # macOS analogue of $ORIGIN: resolve @rpath dylibs (librexruntime,
        # libTracyClient, ...) next to the executable. Pairs with the runtime
        # dylib staging below so the app is self-contained.
        set_target_properties(${target_name} PROPERTIES
            INSTALL_RPATH "@executable_path"
            BUILD_WITH_INSTALL_RPATH ON
        )
    endif()

    rexglue_apply_target_settings(${target_name})

    if(ARG_SHADER_REPLACEMENTS)
        _rexglue_stage_shader_replacements(${target_name} "${ARG_SHADER_REPLACEMENTS}")
    endif()
    _rexglue_stage_shader_cache(${target_name} "${ARG_SHADER_CACHE}")

    if(WIN32)
        # Stage runtime DLLs (rexruntime, TracyClient, etc.) next to the host
        # binary on every link. copy_if_different is a no-op when up to date.
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND "$<$<BOOL:$<TARGET_RUNTIME_DLLS:${target_name}>>:${CMAKE_COMMAND};-E;copy_if_different;$<TARGET_RUNTIME_DLLS:${target_name}>;$<TARGET_FILE_DIR:${target_name}>>"
            COMMAND_EXPAND_LISTS
            VERBATIM
        )
    elseif(UNIX)
        # UNIX (Linux & macOS): $<TARGET_RUNTIME_DLLS> does not resolve imported
        # .so / .dylib files, so stage the shared runtime libraries explicitly
        # next to the executable (paired with the $ORIGIN / @executable_path
        # rpath above). Everything else the runtime links (fmt, spdlog, SDL3,
        # ...) is static. Target names differ between an in-tree build and an
        # installed SDK import.
        foreach(_rexglue_runtime_lib rex::runtime rexruntime rex::TracyClient TracyClient)
            if(TARGET ${_rexglue_runtime_lib})
                add_custom_command(TARGET ${target_name} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        $<TARGET_FILE:${_rexglue_runtime_lib}>
                        $<TARGET_FILE_DIR:${target_name}>
                    VERBATIM
                )
            endif()
        endforeach()
    endif()

    if(WIN32)
        # FidelityFX is linked PRIVATE by rexui (to avoid propagating DLL
        # requirements to tool-mode targets), so copy its DLLs explicitly.
        foreach(_fx amd_fidelityfx_vk amd_fidelityfx_dx12)
            if(TARGET ${_fx})
                add_custom_command(TARGET ${target_name} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        $<TARGET_FILE:${_fx}>
                        $<TARGET_FILE_DIR:${target_name}>
                    VERBATIM
                )
            endif()
        endforeach()
    endif()

    # Stage requested GPU emulation plugins next to the executable. Plugins
    # are runtime-loaded (never linked), so TARGET_RUNTIME_DLLS misses them.
    foreach(_plugin IN LISTS ARG_GPU_PLUGINS)
        if(TARGET rexgpu-${_plugin})
            # In-tree build: depend on it so it gets built.
            set(_plugin_target rexgpu-${_plugin})
            add_dependencies(${target_name} ${_plugin_target})
        elseif(TARGET rex::gpu-${_plugin})
            # Installed SDK import.
            set(_plugin_target rex::gpu-${_plugin})
        else()
            message(FATAL_ERROR
                "rexglue_configure_target: unknown GPU plugin '${_plugin}' "
                "(no target rexgpu-${_plugin} or rex::gpu-${_plugin})")
        endif()
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:${_plugin_target}>
                $<TARGET_FILE_DIR:${target_name}>
            VERBATIM
        )
        unset(_plugin_target)
        # The native renderer loads AMD's signed FSR DLLs at run time (temporal
        # upscaler); stage them and their license with the plugin.
        if(_plugin STREQUAL "native" AND REXGLUE_FSR_SDK_RUNTIME_FILES)
            add_custom_command(TARGET ${target_name} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${REXGLUE_FSR_SDK_RUNTIME_FILES}
                    $<TARGET_FILE_DIR:${target_name}>
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${REXGLUE_FSR_SDK_DIR}/Kits/FidelityFX/docs/license.md"
                    "$<TARGET_FILE_DIR:${target_name}>/amd_fsr_sdk_license.md"
                VERBATIM
            )
        endif()
        # Intel XeSS SR (the native temporal upscaler's other provider): the
        # unmodified DLL with Intel's license and third-party notices.
        if(_plugin STREQUAL "native" AND REXGLUE_XESS_SDK_RUNTIME_FILES)
            add_custom_command(TARGET ${target_name} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${REXGLUE_XESS_SDK_RUNTIME_FILES}
                    $<TARGET_FILE_DIR:${target_name}>
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${REXGLUE_XESS_SDK_DIR}/LICENSE.txt"
                    "$<TARGET_FILE_DIR:${target_name}>/intel_xess_sdk_license.txt"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${REXGLUE_XESS_SDK_DIR}/third-party-programs.txt"
                    "$<TARGET_FILE_DIR:${target_name}>/intel_xess_third_party_programs.txt"
                VERBATIM
            )
        endif()
        # NVIDIA DLSS SR and frame generation (NGX, linked into rexruntime):
        # the unmodified release DLLs with NVIDIA's license.
        if(_plugin STREQUAL "native" AND REXGLUE_DLSS_SDK_RUNTIME_FILES)
            add_custom_command(TARGET ${target_name} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${REXGLUE_DLSS_SDK_RUNTIME_FILES}
                    $<TARGET_FILE_DIR:${target_name}>
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${REXGLUE_DLSS_SDK_DIR}/LICENSE.txt"
                    "$<TARGET_FILE_DIR:${target_name}>/nvidia_dlss_sdk_license.txt"
                VERBATIM
            )
        endif()
    endforeach()

    if(APPLE AND REXGLUE_USE_VULKAN)
        _rexglue_stage_macos_vulkan_runtime(${target_name})
    endif()
endfunction()

#==========================================================
# rexglue_configure_module_target(<target> [HOST <host_target>])
#   - Guest DLL module
#
# Output is colocated with HOST (or CMAKE_RUNTIME_OUTPUT_DIRECTORY) so the
# host's LoadUserModule finds it; the host is wired to depend on the module
# so a top-level build of the host pulls in all guest DLLs. No runtime DLL
# staging here; the host's POST_BUILD copy covers shared dependencies.
#==========================================================
function(rexglue_configure_module_target target_name)
    cmake_parse_arguments(ARG "" "HOST" "" ${ARGN})

    if(ARG_HOST)
        set_target_properties(${target_name} PROPERTIES
            LIBRARY_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:${ARG_HOST}>
            RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:${ARG_HOST}>
            ARCHIVE_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:${ARG_HOST}>
        )
        # Defer add_dependencies so the host target may be declared after
        # this module call. Wrapping in EVAL CODE expands the variables now,
        # which DEFER CALL otherwise treats as literal argument text.
        cmake_language(EVAL CODE
            "cmake_language(DEFER CALL add_dependencies ${ARG_HOST} ${target_name})")
    elseif(CMAKE_RUNTIME_OUTPUT_DIRECTORY)
        set_target_properties(${target_name} PROPERTIES
            LIBRARY_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
            ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
        )
    endif()

    if(UNIX AND NOT APPLE)
        set_target_properties(${target_name} PROPERTIES
            INSTALL_RPATH "$ORIGIN"
            BUILD_WITH_INSTALL_RPATH ON
        )
    endif()

    rexglue_apply_target_settings(${target_name})
endfunction()

#==========================================================
# rexglue_add_gpu_plugin(<name> SOURCES <files...>) - A title's GPU plugin
#
# Builds rexgpu-<name>, a shared library loaded at run time like rexgpu-xenos
# (the gpu_plugin setting = <name>). The sources must define the two exports
# of rex/system/gpu_plugin.h (rex_gpu_abi_version, rex_gpu_create). The
# plugin links the whole of rexgpu-core, the SDK's GPU code: the graphics
# systems, the base CommandProcessor (PM4, register file, synchronisation),
# the shader front end and translators, the caches and the backends, so a
# title renderer derives from those classes (docs/gpu-plugins.md).
#
# Stage it with rexglue_setup_target(<host> GPU_PLUGINS <name> [xenos]).
# Source-tree SDK only (REXSDK_DIR): rexgpu-core is not installed. Never link
# rexgpu-core into the executable: its cvars would be defined twice once a
# plugin is loaded.
#==========================================================
function(rexglue_add_gpu_plugin plugin_name)
    cmake_parse_arguments(ARG "" "" "SOURCES" ${ARGN})

    if(NOT TARGET rexgpu-core)
        message(FATAL_ERROR
            "rexglue_add_gpu_plugin(${plugin_name}): rexgpu-core is only built in a source-tree "
            "SDK; set REXSDK_DIR to the rexglue-sdk tree")
    endif()
    if(NOT ARG_SOURCES)
        message(FATAL_ERROR "rexglue_add_gpu_plugin(${plugin_name}): no SOURCES")
    endif()

    set(_target rexgpu-${plugin_name})
    add_library(${_target} SHARED ${ARG_SOURCES})
    # The loader opens rexgpu-<name><postfix> with the SDK's postfixes
    # (gpu_plugin_loader.cpp), whatever the title's own CMAKE_<CONFIG>_POSTFIX.
    set_target_properties(${_target} PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        DEBUG_POSTFIX d
        RELWITHDEBINFO_POSTFIX rd
    )
    # Whole archive, as rexgpu-xenos links it: objects reached only through
    # static initialisers (cvars) stay in.
    target_link_libraries(${_target} PRIVATE
        rex::runtime
        "$<LINK_LIBRARY:WHOLE_ARCHIVE,rexgpu-core>"
    )
    rexglue_apply_target_settings(${_target})
    unset(_target)
endfunction()

#==========================================================
# rexglue_embed_metadata(<target> DIRECTORY <dir> [PREFIX <relative-prefix>])
#
# Embeds files into the host executable as metadata assets. Runtime lookups use
# paths relative to the metadata root, so embedding metadata/icons with PREFIX
# icons makes "icons/foo.png" resolve without a loose sidecar file.
#==========================================================
function(rexglue_embed_metadata target_name)
    cmake_parse_arguments(ARG "" "DIRECTORY;PREFIX" "" ${ARGN})

    if(NOT TARGET ${target_name})
        message(FATAL_ERROR "rexglue_embed_metadata: target '${target_name}' does not exist")
    endif()
    if(NOT ARG_DIRECTORY)
        message(FATAL_ERROR "rexglue_embed_metadata: DIRECTORY is required")
    endif()
    if(NOT IS_DIRECTORY "${ARG_DIRECTORY}")
        message(FATAL_ERROR "rexglue_embed_metadata: '${ARG_DIRECTORY}' is not a directory")
    endif()

    file(GLOB_RECURSE _rexglue_metadata_files
        CONFIGURE_DEPENDS
        "${ARG_DIRECTORY}/*")

    set(_rexglue_regular_files)
    foreach(_rexglue_file IN LISTS _rexglue_metadata_files)
        if(NOT IS_DIRECTORY "${_rexglue_file}")
            list(APPEND _rexglue_regular_files "${_rexglue_file}")
        endif()
    endforeach()

    if(NOT _rexglue_regular_files)
        message(STATUS "rexglue_embed_metadata: no files found in ${ARG_DIRECTORY}")
        return()
    endif()

    string(MAKE_C_IDENTIFIER "${target_name}" _rexglue_target_id)
    set(_rexglue_output_dir "${CMAKE_CURRENT_BINARY_DIR}/rexglue_embedded_metadata")
    set(_rexglue_output "${_rexglue_output_dir}/${_rexglue_target_id}_embedded_metadata.cpp")
    file(MAKE_DIRECTORY "${_rexglue_output_dir}")

    set(_rexglue_content "// Auto-generated by rexglue_embed_metadata - DO NOT EDIT\n")
    string(APPEND _rexglue_content
        "#include <cstddef>\n"
        "#include <cstdint>\n"
        "#include <rex/embedded_metadata.h>\n\n"
        "namespace {\n\n")

    set(_rexglue_count 0)
    foreach(_rexglue_file IN LISTS _rexglue_regular_files)
        file(RELATIVE_PATH _rexglue_rel "${ARG_DIRECTORY}" "${_rexglue_file}")
        string(REPLACE "\\" "/" _rexglue_rel "${_rexglue_rel}")
        if(ARG_PREFIX)
            string(REPLACE "\\" "/" _rexglue_prefix "${ARG_PREFIX}")
            string(REGEX REPLACE "/$" "" _rexglue_prefix "${_rexglue_prefix}")
            set(_rexglue_asset_path "${_rexglue_prefix}/${_rexglue_rel}")
        else()
            set(_rexglue_asset_path "${_rexglue_rel}")
        endif()
        string(REPLACE "\"" "\\\"" _rexglue_asset_path "${_rexglue_asset_path}")

        string(MD5 _rexglue_asset_id "${_rexglue_asset_path}")
        file(READ "${_rexglue_file}" _rexglue_hex HEX)
        string(REGEX REPLACE "([0-9A-Fa-f][0-9A-Fa-f])" "0x\\1," _rexglue_bytes "${_rexglue_hex}")

        string(APPEND _rexglue_content
            "const std::uint8_t kAsset_${_rexglue_asset_id}[] = {${_rexglue_bytes}};\n"
            "const bool kRegistered_${_rexglue_asset_id} = "
            "::rex::RegisterEmbeddedMetadataAsset(\"${_rexglue_asset_path}\", "
            "kAsset_${_rexglue_asset_id}, sizeof(kAsset_${_rexglue_asset_id}));\n\n")
        math(EXPR _rexglue_count "${_rexglue_count} + 1")
    endforeach()

    string(APPEND _rexglue_content "}  // namespace\n")
    file(WRITE "${_rexglue_output}" "${_rexglue_content}")
    target_sources(${target_name} PRIVATE "${_rexglue_output}")
    message(STATUS "Embedded ${_rexglue_count} metadata asset(s) into ${target_name}")
endfunction()

# Shipped shader cache (rexglue_configure_target SHADER_CACHE <dir>, else the
# project's shader_cache folder if there is one): a playthrough's recorded
# storage files (<title ID>.xsh and <title ID>.*.xpso, from the cache's
# shaders/shareable folder) go to shader_cache beside the executable, and at
# startup seed the player's (shader_cache_shipped). They hold the game's
# shaders: keep them out of the repository, like the game.
function(_rexglue_stage_shader_cache target_name dir)
    if(NOT dir)
        set(dir "${CMAKE_CURRENT_SOURCE_DIR}/shader_cache")
        if(NOT IS_DIRECTORY "${dir}")
            return()
        endif()
    else()
        if(NOT IS_ABSOLUTE "${dir}")
            set(dir "${CMAKE_CURRENT_SOURCE_DIR}/${dir}")
        endif()
        if(NOT IS_DIRECTORY "${dir}")
            message(FATAL_ERROR "rexglue_configure_target: SHADER_CACHE '${dir}' is not a folder")
        endif()
    endif()
    file(GLOB _files CONFIGURE_DEPENDS "${dir}/*.xsh" "${dir}/*.xpso")
    if(NOT _files)
        message(WARNING "rexglue_configure_target: no .xsh or .xpso files in '${dir}'")
        return()
    endif()
    list(LENGTH _files _count)
    message(STATUS "${target_name}: shipping ${_count} shader cache files from ${dir}")
    add_custom_command(TARGET ${target_name} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target_name}>/shader_cache"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_files}
            "$<TARGET_FILE_DIR:${target_name}>/shader_cache"
        VERBATIM
    )
endfunction()

# Replacement shaders (rexglue_configure_target SHADER_REPLACEMENTS <dir>):
# <HASH>[_<MODIFICATION>].<vs|ps_rtv|ps_rov>.hlsl is compiled by FXC (entry point
# main, shader model 5.1); a .dxbc of that name is shipped as it is. The title
# turns the cvar shader_replacements on.
function(_rexglue_stage_shader_replacements target_name dir)
    if(NOT IS_ABSOLUTE "${dir}")
        set(dir "${CMAKE_CURRENT_SOURCE_DIR}/${dir}")
    endif()
    if(NOT IS_DIRECTORY "${dir}")
        message(FATAL_ERROR "rexglue_configure_target: SHADER_REPLACEMENTS '${dir}' is not a folder")
    endif()
    file(GLOB _hlsl CONFIGURE_DEPENDS "${dir}/*.hlsl")
    file(GLOB _dxbc CONFIGURE_DEPENDS "${dir}/*.dxbc")
    set(_outputs ${_dxbc})
    if(_hlsl)
        file(GLOB _fxc_candidates
            "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin/*/x64/fxc.exe")
        if(NOT _fxc_candidates)
            message(FATAL_ERROR "rexglue_configure_target: SHADER_REPLACEMENTS needs FXC (Windows SDK)")
        endif()
        list(SORT _fxc_candidates COMPARE NATURAL ORDER DESCENDING)
        list(GET _fxc_candidates 0 _fxc)
        set(_out_dir "${CMAKE_CURRENT_BINARY_DIR}/${target_name}_shader_replacements")
        file(MAKE_DIRECTORY "${_out_dir}")
        foreach(_source IN LISTS _hlsl)
            get_filename_component(_name "${_source}" NAME_WLE)
            if(NOT _name MATCHES "^[0-9A-Fa-f]+(_[0-9A-Fa-f]+)?[.](vs|ps_rtv|ps_rov)$")
                message(FATAL_ERROR
                    "rexglue_configure_target: replacement shader '${_name}.hlsl' is not "
                    "<HASH>[_<MODIFICATION>].<vs|ps_rtv|ps_rov>.hlsl")
            endif()
            if(_name MATCHES "[.]vs$")
                set(_profile vs_5_1)
            else()
                set(_profile ps_5_1)
            endif()
            set(_output "${_out_dir}/${_name}.dxbc")
            add_custom_command(OUTPUT "${_output}"
                COMMAND "${_fxc}" /nologo /T ${_profile} /E main /O3 /Fo "${_output}" "${_source}"
                DEPENDS "${_source}"
                COMMENT "Compiling replacement shader ${_name}"
                VERBATIM)
            list(APPEND _outputs "${_output}")
        endforeach()
        add_custom_target(${target_name}_shader_replacements DEPENDS ${_outputs})
        add_dependencies(${target_name} ${target_name}_shader_replacements)
    endif()
    if(NOT _outputs)
        message(WARNING "rexglue_configure_target: no .hlsl or .dxbc files in '${dir}'")
        return()
    endif()
    list(LENGTH _outputs _count)
    message(STATUS "${target_name}: shipping ${_count} replacement shaders from ${dir}")
    add_custom_command(TARGET ${target_name} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:${target_name}>/shader_replacements"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_outputs}
            "$<TARGET_FILE_DIR:${target_name}>/shader_replacements"
        VERBATIM
    )
endfunction()

#==========================================================
# rexglue_add_launcher(<game_target> [MANIFEST_DIR <dir>] [ICON_RC <file.rc>])
#   - The title's launcher, next to the game's executable
#
# Builds <game_target>_launcher from the SDK's src/launcher, linked with
# rexruntime (window, presenter and Dear ImGui come from there), and stages
# next to the executables, in launcher/: the SDK's common.toml, the default
# font, and everything in MANIFEST_DIR (default: <title>/launcher, with the
# title's launcher.toml and fonts/). Building the game builds the launcher.
# ICON_RC: the game's .rc, so the launcher gets the same icon (Windows).
# Ninja (single-configuration) builds. Source-tree SDK only (REXSDK_DIR).
# The launcher finds settings/ and assets/ as the game does: next to itself in
# a release, up the folders in a build tree. docs/launcher.md has the format.
#==========================================================
function(rexglue_add_launcher game_target)
    cmake_parse_arguments(ARG "" "MANIFEST_DIR;ICON_RC" "" ${ARGN})
    get_property(_helpers_dir GLOBAL PROPERTY REXGLUE_HELPERS_DIR)
    get_filename_component(_sdk "${_helpers_dir}/.." ABSOLUTE)
    set(_src "${_sdk}/src/launcher")
    if(NOT EXISTS "${_src}/launcher_app.cpp")
        message(FATAL_ERROR "rexglue_add_launcher: needs the SDK source tree (REXSDK_DIR)")
    endif()
    if(NOT ARG_MANIFEST_DIR)
        set(ARG_MANIFEST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/launcher")
    endif()
    if(NOT EXISTS "${ARG_MANIFEST_DIR}/launcher.toml")
        message(FATAL_ERROR "rexglue_add_launcher: ${ARG_MANIFEST_DIR}/launcher.toml is missing")
    endif()

    set(_target ${game_target}_launcher)
    set(_sources
        ${_src}/launcher_app.cpp
        ${_src}/launcher_bindings.cpp
        ${_src}/launcher_devices.cpp
        ${_src}/launcher_manifest.cpp
        ${_src}/launcher_process.cpp
        ${_src}/launcher_settings.cpp
        ${_src}/launcher_widgets.cpp
        ${_sdk}/src/ui/windowed_app_main_sdl.cpp)
    if(WIN32 AND ARG_ICON_RC)
        list(APPEND _sources ${ARG_ICON_RC})
    endif()
    if(WIN32)
        add_executable(${_target} WIN32 ${_sources})
    else()
        add_executable(${_target} ${_sources})
    endif()

    # Next to the game: its own folder, as the game target has it.
    get_target_property(_out ${game_target} RUNTIME_OUTPUT_DIRECTORY)
    if(NOT _out)
        if(CMAKE_RUNTIME_OUTPUT_DIRECTORY)
            set(_out "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
        else()
            set(_out "${CMAKE_CURRENT_BINARY_DIR}")
        endif()
    endif()
    set_target_properties(${_target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${_out}")

    target_link_libraries(${_target} PRIVATE rex::runtime)
    if(WIN32)
        target_link_libraries(${_target} PRIVATE dxgi)
    endif()
    # rexui's headers the launcher includes (the Vulkan provider) reach
    # renderdoc_app.h, which rexruntime keeps private: the header-only target.
    if(TARGET renderdoc)
        target_link_libraries(${_target} PRIVATE renderdoc)
    endif()
    target_compile_definitions(${_target} PRIVATE
        REXLAUNCHER_GAME_EXE="$<TARGET_FILE_NAME:${game_target}>")
    if(UNIX AND NOT APPLE)
        set_target_properties(${_target} PROPERTIES
            INSTALL_RPATH "$ORIGIN"
            BUILD_WITH_INSTALL_RPATH ON)
    elseif(APPLE)
        set_target_properties(${_target} PROPERTIES
            INSTALL_RPATH "@executable_path"
            BUILD_WITH_INSTALL_RPATH ON)
    endif()
    if(NOT MSVC AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_compile_options(${_target} PRIVATE -msse4.1)
    endif()

    # The launcher's files, copied on every build (a custom target always runs),
    # so an edit of launcher.toml shows at the next build. This includes the
    # maintainer's launcher/defaults/*.toml snapshots as-is; never generate
    # them from the mutable settings/ files during a build.
    set(_dest "${_out}/launcher")
    add_custom_target(${_target}_files
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_dest}/fonts"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_src}/common.toml" "${_dest}/common.toml"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_sdk}/thirdparty/imgui/misc/fonts/Roboto-Medium.ttf" "${_dest}/fonts/default.ttf"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${ARG_MANIFEST_DIR}" "${_dest}"
        COMMENT "Staging ${_target} files"
        VERBATIM)
    add_dependencies(${_target} ${_target}_files)
    add_dependencies(${game_target} ${_target})
endfunction()

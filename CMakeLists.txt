cmake_minimum_required(VERSION 3.20)

project(xscal LANGUAGES C CXX ASM_MASM RC)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "xscal requires a Windows x64 toolchain")
endif()

# The plugin SDK headers, yyjson and libdeflate are not part of this repository.
set(XSCAL_SDK_INCLUDE_DIR "" CACHE PATH
    "Directory containing the xScal plugin SDK headers (xscal/plugin_api.h)")
set(XSCAL_YYJSON_DIR "" CACHE PATH
    "Directory containing yyjson.c and yyjson.h")
set(XSCAL_LIBDEFLATE_DIR "" CACHE PATH
    "Directory containing libdeflate.h and lib/ of libdeflate 1.22")
# Dev build for plugin authors: loads unsigned plugins only, skips signed
# ones, and puts a watermark on screen.
option(XSCAL_DEV_BUILD "Build the development dxgi.dll that loads only unsigned plugins" OFF)

# FH4 exception tables, about 68 KB smaller
option(XSCAL_FH4 "Convert the exception tables of dxgi.dll to FH4 when building with clang-cl on Linux" ON)

# The ActionScript console. The dev build always has it.
option(XSCAL_CONSOLE "Build the ActionScript console into dxgi.dll" ON)

if(NOT EXISTS "${XSCAL_SDK_INCLUDE_DIR}/xscal/plugin_api.h")
    message(FATAL_ERROR "Set XSCAL_SDK_INCLUDE_DIR to the xScal plugin SDK include directory")
endif()
if(NOT EXISTS "${XSCAL_YYJSON_DIR}/yyjson.c")
    message(FATAL_ERROR "Set XSCAL_YYJSON_DIR to a yyjson source directory")
endif()
if(NOT EXISTS "${XSCAL_LIBDEFLATE_DIR}/lib/deflate_decompress.c")
    message(FATAL_ERROR "Set XSCAL_LIBDEFLATE_DIR to a libdeflate source directory")
endif()

# Only the zlib decompressor of libdeflate is built. It is compiled for speed in
# every configuration because it decompresses every compressed archive entry.
set(XSCAL_LIBDEFLATE_SOURCES
    "${XSCAL_LIBDEFLATE_DIR}/lib/adler32.c"
    "${XSCAL_LIBDEFLATE_DIR}/lib/deflate_decompress.c"
    "${XSCAL_LIBDEFLATE_DIR}/lib/utils.c"
    "${XSCAL_LIBDEFLATE_DIR}/lib/x86/cpu_features.c"
    "${XSCAL_LIBDEFLATE_DIR}/lib/zlib_decompress.c"
)

set(XSCAL_CORE_SOURCES
    "${XSCAL_YYJSON_DIR}/yyjson.c"
    ${XSCAL_LIBDEFLATE_SOURCES}
    src/address/address_library.cpp
    src/address/address_library_v3.cpp
    src/archive/archive_stream_hook.cpp
    src/archive/texture_stream_hook.cpp
    src/common/json.cpp
    src/common/log_line.cpp
    src/api/json_interface.cpp
    src/api/mod_storage.cpp
    src/api/file_command_service.cpp
    src/api/event_values.cpp
    src/api/events.cpp
    src/api/game_objects.cpp
    src/api/ui_events.cpp
    src/api/internal/enemy_meter_data.cpp
    src/api/internal/enemy_meter_native.cpp
    src/api/internal/stealth_meter_data.cpp
    src/api/scaleform_callbacks.cpp
    src/api/scaleform_movie_interface.cpp
    src/api/scaleform_payload.cpp
    src/input/hotkey_table.cpp
    src/input/input_state.cpp
    src/datamanager/pip_boy_stats_effects_provider.cpp
    src/datamanager/active_effect_snapshot.cpp
    src/datamanager/player_map_position_provider.cpp
    src/datamanager/player_map_position_snapshot.cpp
    src/datamanager/time_data_snapshot.cpp
    src/datamanager/actor_value_reader.cpp
    src/datamanager/local_player.cpp
    src/datamanager/game_string.cpp
    src/datamanager/game_read_lock.cpp
    src/datamanager/json_result_cache.cpp
    src/datamanager/form_text.cpp
    src/datamanager/pip_boy_providers.cpp
    src/datamanager/pip_boy_status_snapshot.cpp
    src/datamanager/pip_boy_player_info_snapshot.cpp
    src/datamanager/pip_boy_perks_snapshot.cpp
    src/datamanager/pip_boy_quests_snapshot.cpp
    src/datamanager/pip_boy_inventory_provider.cpp
    src/datamanager/pip_boy_inventory_snapshot.cpp
    src/datamanager/pip_boy_collections_snapshot.cpp
    src/datamanager/pip_boy_special_snapshot.cpp
    src/datamanager/server_info.cpp
    src/datamanager/feed_changes.cpp
    src/datamanager/ui_feed_reader.cpp
    src/datamanager/ui_feeds.cpp
    src/platform/diagnostics.cpp
    src/platform/native_access.cpp
    src/platform/rtti_vtables.cpp
    src/platform/win32_file.cpp
    src/plugins/plugins.cpp
    src/plugins/banned_imports.cpp
    src/plugins/pe_file.cpp
    src/plugins/plugin_imports.cpp
    src/modules/framegen/framegen_pack.cpp
    src/plugins/plugin_info.cpp
    src/plugins/plugin_links.cpp
    src/plugins/plugin_signature.cpp
    src/hook/movie_root_hook.cpp
    src/hook/movie_root_router.cpp
    src/input/hid_gamepad.cpp
    src/input/gamepad_suppression.cpp
    src/input/scepad_report.cpp
    src/input/xinput_hook.cpp
    src/modules/core/ba2_mod_list.cpp
    src/modules/core/ba2_mod_switch.cpp
    src/modules/core/call_timing.cpp
    src/modules/core/gpu_load.cpp
    src/modules/core/core_module.cpp
    src/modules/core/embedded_swf.cpp
    src/modules/core/frame_timing.cpp
    src/modules/core/game_font.cpp
    src/modules/core/game_language.cpp
    src/modules/core/hotkey_page.cpp
    src/modules/core/hud_mod_list.cpp
    src/modules/core/hud_mod_loader.cpp
    src/modules/core/hud_mod_reload.cpp
    src/modules/core/loading_screen.cpp
    src/modules/core/logo_animation.cpp
    src/modules/core/magic_update_jobs.cpp
    src/modules/core/memory_counters.cpp
    src/modules/core/menu_music.cpp
    src/modules/core/music_location.cpp
    src/modules/core/music_player.cpp
    src/modules/core/perf_panel.cpp
    src/modules/core/perf_panel_blend.cpp
    src/modules/core/perf_panel_paint.cpp
    src/modules/core/perk_cards.cpp
    src/modules/core/plugin_picture.cpp
    src/modules/core/plugin_settings_menu.cpp
    src/modules/core/world_join.cpp
    src/modules/xscal_priority/xscal_priority.cpp
    src/platform/windows_memory.cpp
    src/runtime/runtime.cpp
    src/sync/proto_sync.cpp
    src/sync/proto_sync_interface.cpp
    src/sync/steam_lobby.cpp
    src/sync/world_players.cpp
    src/sync/friend_platforms.cpp
    src/sync/joined_server.cpp
    src/scaleform/value.cpp
    src/scaleform/bridge_attachment.cpp
    src/scaleform/calling_swf.cpp
    src/scaleform/native_handler.cpp
    src/config/config.cpp
    src/config/target_profile.cpp
    src/hook/vtable_hook.cpp
)

if(XSCAL_CONSOLE OR XSCAL_DEV_BUILD)
    list(APPEND XSCAL_CORE_SOURCES
        src/modules/console/console.cpp
        src/modules/console/console_commands.cpp
        src/modules/console/console_paint.cpp
        src/modules/console/console_print.cpp)
    add_compile_definitions(XSCAL_CONSOLE=1)
endif()

set(XSCAL_SEH_SOURCES
    src/api/internal/enemy_meter_native.cpp
    src/api/scaleform_movie_interface.cpp
    src/datamanager/active_effect_snapshot.cpp
    src/datamanager/feed_changes.cpp
    src/datamanager/ui_feed_reader.cpp
    src/hook/movie_root_router.cpp
    src/input/xinput_hook.cpp
    src/modules/console/console_print.cpp
    src/platform/native_access.cpp
    src/platform/rtti_vtables.cpp
    src/plugins/plugins.cpp
    src/scaleform/calling_swf.cpp
    src/scaleform/native_handler.cpp
)
set_source_files_properties(${XSCAL_SEH_SOURCES} PROPERTIES
    COMPILE_OPTIONS /EHa)

# Generates xscal_build_timestamp.hpp on every build.
set(XSCAL_BUILD_INFO_DIR "${CMAKE_BINARY_DIR}/generated")
set(XSCAL_BUILD_INFO_HEADER
    "${XSCAL_BUILD_INFO_DIR}/xscal_build_timestamp.hpp")
set(XSCAL_BUILD_INFO_SCRIPT
    "${CMAKE_BINARY_DIR}/write_build_timestamp.cmake")
file(WRITE "${XSCAL_BUILD_INFO_SCRIPT}" [=[
string(TIMESTAMP XSCAL_BUILD_DATE "%Y-%m-%d")
string(TIMESTAMP XSCAL_BUILD_TIME "%H:%M:%S")
file(WRITE "${OUTPUT}"
    "#pragma once\n\n"
    "namespace sf::build_info {\n"
    "inline constexpr char kDate[]{\"${XSCAL_BUILD_DATE}\"};\n"
    "inline constexpr char kTime[]{\"${XSCAL_BUILD_TIME}\"};\n"
    "}\n")
]=])
# Generates xscal_credits_text.hpp from src/modules/core/credits.txt, the text of the main menu
# credits. The header is replaced only when the text changed, so an unchanged file recompiles nothing.
set(XSCAL_CREDITS_TEXT "${CMAKE_CURRENT_SOURCE_DIR}/src/modules/core/credits.txt")
set(XSCAL_CREDITS_HEADER "${XSCAL_BUILD_INFO_DIR}/xscal_credits_text.hpp")
set(XSCAL_CREDITS_SCRIPT "${CMAKE_BINARY_DIR}/write_credits_text.cmake")
file(WRITE "${XSCAL_CREDITS_SCRIPT}" [=[
file(READ "${INPUT}" XSCAL_CREDITS_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," XSCAL_CREDITS_BYTES "${XSCAL_CREDITS_HEX}")
file(WRITE "${OUTPUT}.new"
    "#pragma once\n\n"
    "namespace sf::build_info {\n"
    "// src/modules/core/credits.txt as UTF-8 bytes, followed by a zero.\n"
    "inline constexpr unsigned char kCreditsText[]{${XSCAL_CREDITS_BYTES}0x00};\n"
    "}\n")
configure_file("${OUTPUT}.new" "${OUTPUT}" COPYONLY)
]=])
# Generates plugin_settings_swf_bytes.inc from src/modules/core/plugin_settings.swf, the settings and
# credits movie that plugin_settings_menu.cpp builds into the DLL. The SWF is committed as a binary
# and rebuilt by src/modules/core/plugin_settings_swf/build.sh. The file is replaced only when the
# SWF changed.
set(XSCAL_SETTINGS_SWF "${CMAKE_CURRENT_SOURCE_DIR}/src/modules/core/plugin_settings.swf")
set(XSCAL_SETTINGS_SWF_BYTES "${XSCAL_BUILD_INFO_DIR}/plugin_settings_swf_bytes.inc")
set(XSCAL_SETTINGS_SWF_SCRIPT "${CMAKE_BINARY_DIR}/write_settings_swf_bytes.cmake")
file(WRITE "${XSCAL_SETTINGS_SWF_SCRIPT}" [=[
file(READ "${INPUT}" XSCAL_SWF_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," XSCAL_SWF_BYTES "${XSCAL_SWF_HEX}")
file(WRITE "${OUTPUT}.new" "${XSCAL_SWF_BYTES}\n")
configure_file("${OUTPUT}.new" "${OUTPUT}" COPYONLY)
]=])
add_custom_target(xscal_build_info ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${XSCAL_BUILD_INFO_DIR}"
    COMMAND ${CMAKE_COMMAND}
        "-DOUTPUT=${XSCAL_BUILD_INFO_HEADER}"
        -P "${XSCAL_BUILD_INFO_SCRIPT}"
    COMMAND ${CMAKE_COMMAND}
        "-DINPUT=${XSCAL_CREDITS_TEXT}"
        "-DOUTPUT=${XSCAL_CREDITS_HEADER}"
        -P "${XSCAL_CREDITS_SCRIPT}"
    COMMAND ${CMAKE_COMMAND}
        "-DINPUT=${XSCAL_SETTINGS_SWF}"
        "-DOUTPUT=${XSCAL_SETTINGS_SWF_BYTES}"
        -P "${XSCAL_SETTINGS_SWF_SCRIPT}"
    BYPRODUCTS "${XSCAL_BUILD_INFO_HEADER}" "${XSCAL_CREDITS_HEADER}" "${XSCAL_SETTINGS_SWF_BYTES}"
    VERBATIM)

# The version resource takes its numbers from kXScalVersion, so config.h stays
# the only place the version is written. Editing config.h reruns this step.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/config/config.h")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/src/config/config.h" XSCAL_VERSION_LINE
    REGEX "kXScalVersion\\{")
if(NOT XSCAL_VERSION_LINE MATCHES "kXScalVersion\\{([0-9]+), *([0-9]+), *([0-9]+)\\}")
    message(FATAL_ERROR "kXScalVersion not found in src/config/config.h")
endif()
set(XSCAL_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(XSCAL_VERSION_MINOR "${CMAKE_MATCH_2}")
set(XSCAL_VERSION_PATCH "${CMAKE_MATCH_3}")
set(XSCAL_VERSION "${XSCAL_VERSION_MAJOR}.${XSCAL_VERSION_MINOR}.${XSCAL_VERSION_PATCH}")
if(XSCAL_DEV_BUILD)
    set(XSCAL_FILE_DESCRIPTION "xScal development build for Fallout 76 plugin authors")
else()
    set(XSCAL_FILE_DESCRIPTION "xScal Framework")
endif()
configure_file(src/dxgi_version.rc.in "${XSCAL_BUILD_INFO_DIR}/dxgi_version.rc" @ONLY)

add_library(dxgi SHARED
    ${XSCAL_CORE_SOURCES}
    src/plugins/root_keys.cpp
    src/plugins/revocations.cpp
    src/dllmain.cpp
    src/dxgi_proxy.cpp
    src/dxgi_proxy.asm
    src/dxgi_proxy.def
    "${XSCAL_BUILD_INFO_DIR}/dxgi_version.rc"
)

target_compile_features(dxgi PRIVATE cxx_std_20)
target_compile_definitions(dxgi PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _USE_STD_VECTOR_ALGORITHMS=0
    yyjson_inline=inline
    # The plugin JSON interface (src/api/json_interface.cpp) needs the writer
    # and the comment, trailing comma and BOM reader options. The fast number
    # conversion keeps written numbers the same as the plugins wrote them with
    # their own yyjson copies.
    YYJSON_DISABLE_INCR_READER=1
    YYJSON_DISABLE_UTILS=1)
if(XSCAL_DEV_BUILD)
    target_compile_definitions(dxgi PRIVATE XSCAL_DEV_BUILD=1)
    target_sources(dxgi PRIVATE src/modules/core/dev_watermark.cpp)
endif()
target_include_directories(dxgi PRIVATE
    src
    "${XSCAL_SDK_INCLUDE_DIR}"
    "${XSCAL_YYJSON_DIR}"
    "${XSCAL_LIBDEFLATE_DIR}"
    "${XSCAL_BUILD_INFO_DIR}")
target_link_libraries(dxgi PRIVATE
    version
    xinput
    hid
    setupapi
    winhttp
    comctl32
    shell32
    ole32
    windowscodecs)
target_compile_options(dxgi PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:/EHsc;/GR->
    $<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:/Gy;/Gw>)
target_link_options(dxgi PRIVATE /OPT:REF /OPT:ICF)
# Source options come after the target's, so /O2 replaces a size setting.
set_source_files_properties(${XSCAL_LIBDEFLATE_SOURCES} PROPERTIES
    COMPILE_OPTIONS "/O2;/w")
set_target_properties(dxgi PROPERTIES PREFIX "" OUTPUT_NAME "dxgi")

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_BUILD_TYPE MATCHES "^(Release|MinSizeRel)$")
    set_source_files_properties("${XSCAL_YYJSON_DIR}/yyjson.c" PROPERTIES
        COMPILE_OPTIONS "$<IF:$<CONFIG:MinSizeRel>,/clang:-Oz,/O2>")
    # full LTO is about 9 KB smaller than the ThinLTO CMake picks
    target_compile_options(dxgi PRIVATE
        $<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:$<$<CONFIG:MinSizeRel>:/clang:-Oz>;-flto>)
    if(XSCAL_FH4 AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
        find_program(XSCAL_PYTHON python3 REQUIRED NO_CMAKE_FIND_ROOT_PATH)
        set(XSCAL_FH4_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cmake/fh4")
        set(XSCAL_FH4_LINKER "${XSCAL_PYTHON};-B;${XSCAL_FH4_DIR}/link.py")
        set(XSCAL_FH4_SCRIPTS
            "${XSCAL_FH4_DIR}/check.py"
            "${XSCAL_FH4_DIR}/convert.py"
            "${XSCAL_FH4_DIR}/link.py")
        set_target_properties(dxgi PROPERTIES
            CXX_LINKER_LAUNCHER "${XSCAL_FH4_LINKER}"
            LINK_DEPENDS "${XSCAL_FH4_SCRIPTS}")
    endif()
endif()
add_dependencies(dxgi xscal_build_info)

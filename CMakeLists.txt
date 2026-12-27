cmake_minimum_required(VERSION 3.20)
project(torch VERSION 0.1.0 LANGUAGES CXX)

include(CTest)

# Put the optional UPnP worker next to build-tree binaries, and ship it
# alongside installed game binaries without requiring a t2launch checkout.
configure_file(scripts/upnp_igd.py upnp_igd.py COPYONLY)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# A plain `cmake -B build` must not give an unoptimized (-O0) engine: that runs
# the renderer at a fraction of its speed. Pass -DCMAKE_BUILD_TYPE=Debug for debugging.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
add_compile_options(
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-unknown-pragmas
    -Wno-missing-field-initializers
)

find_package(PkgConfig REQUIRED)

pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
pkg_check_modules(GLEW REQUIRED IMPORTED_TARGET glew)
pkg_check_modules(OpenAL REQUIRED IMPORTED_TARGET openal)
pkg_check_modules(MPG123 REQUIRED IMPORTED_TARGET libmpg123)
if(WIN32)
    set(TORCH_GLU_TARGET glu32)
else()
    pkg_check_modules(GLU REQUIRED IMPORTED_TARGET glu)
    set(TORCH_GLU_TARGET PkgConfig::GLU)
endif()
pkg_check_modules(LIBZIP REQUIRED IMPORTED_TARGET libzip)
pkg_check_modules(WEBP QUIET IMPORTED_TARGET libwebp)
find_path(KTX_INCLUDE_DIR NAMES ktx.h)
find_library(KTX_LIBRARY NAMES ktx libktx)
pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET libavformat libavcodec libavutil libswscale)

find_package(OpenGL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(CURL REQUIRED)
find_path(GSM_INCLUDE_DIR NAMES gsm/gsm.h gsm.h REQUIRED)
find_library(GSM_LIBRARY NAMES gsm REQUIRED)
set(TORCH_PLATFORM_LIBRARIES ${CMAKE_DL_LIBS})
if(UNIX)
    list(APPEND TORCH_PLATFORM_LIBRARIES m)
endif()

function(torch_configure_platform target)
    if(WIN32)
        target_include_directories(${target} PRIVATE src/platform/windows)
        target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_compile_options(${target} PRIVATE "SHELL:-include ${CMAKE_SOURCE_DIR}/src/platform/windows_compat.h")
        target_link_libraries(${target} PRIVATE ws2_32 advapi32)
    endif()
endfunction()

function(torch_link_engine_dependencies target)
    torch_configure_platform(${target})
    target_link_libraries(${target} PRIVATE
        torch_won
        torch_reshadefx
        OpenGL::GL
        ZLIB::ZLIB
        PkgConfig::SDL3
        PkgConfig::GLEW
        PkgConfig::OpenAL
        ${TORCH_GLU_TARGET}
        CURL::libcurl
        vorbisfile vorbis PkgConfig::MPG123
        PkgConfig::LIBZIP
        ${GSM_LIBRARY}
        ${TORCH_PLATFORM_LIBRARIES}
    )
    if(FFMPEG_FOUND)
        target_compile_definitions(${target} PRIVATE TORCH_HAVE_FFMPEG=1)
        target_link_libraries(${target} PRIVATE PkgConfig::FFMPEG)
    endif()
    if(WEBP_FOUND)
        target_compile_definitions(${target} PRIVATE TORCH_HAVE_WEBP=1)
        target_link_libraries(${target} PRIVATE PkgConfig::WEBP)
    endif()
    if(KTX_INCLUDE_DIR AND KTX_LIBRARY)
        target_compile_definitions(${target} PRIVATE TORCH_HAVE_KTX2=1)
        target_include_directories(${target} PRIVATE ${KTX_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${KTX_LIBRARY})
    endif()
endfunction()

function(torch_configure_engine_test target)
    target_include_directories(${target} PRIVATE src ${GSM_INCLUDE_DIR})
    torch_link_engine_dependencies(${target})
    target_compile_definitions(${target} PRIVATE GLEW_STATIC)
    target_compile_options(${target} PRIVATE -include ${CMAKE_SOURCE_DIR}/src/render/gl_wrap.h)
    target_compile_options(${target} PRIVATE -UNDEBUG)
endfunction()

function(torch_add_engine_test target test_name)
    add_executable(${target} ${ARGN})
    torch_configure_engine_test(${target})
    add_test(NAME ${test_name} COMMAND ${target})
endfunction()

function(torch_configure_unit_test target)
    target_include_directories(${target} PRIVATE src)
    target_compile_options(${target} PRIVATE -UNDEBUG)
endfunction()

function(torch_add_unit_test target test_name)
    add_executable(${target} ${ARGN})
    torch_configure_unit_test(${target})
    add_test(NAME ${test_name} COMMAND ${target})
endfunction()

function(torch_configure_won_test target)
    target_link_libraries(${target} PRIVATE torch_won)
    target_compile_options(${target} PRIVATE -UNDEBUG)
endfunction()

function(torch_add_won_test target test_name)
    add_executable(${target} ${ARGN})
    torch_configure_won_test(${target})
    add_test(NAME ${test_name} COMMAND ${target})
endfunction()

function(torch_configure_demo_test target)
    target_include_directories(${target} PRIVATE src)
    target_link_libraries(${target} PRIVATE ZLIB::ZLIB m)
    target_compile_options(${target} PRIVATE -UNDEBUG)
endfunction()

function(torch_configure_datablock_pack_test target)
    target_include_directories(${target} PRIVATE src .)
    target_compile_options(${target} PRIVATE -UNDEBUG)
endfunction()

function(torch_add_datablock_pack_test target test_name source)
    add_executable(${target} ${source} ${TORCH_DATABLOCK_PACK_TEST_SOURCES})
    torch_configure_datablock_pack_test(${target})
    add_test(NAME ${test_name} COMMAND ${target})
endfunction()

function(torch_set_version_definitions target)
    target_compile_definitions(${target} PRIVATE
        TORCH_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        TORCH_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        TORCH_VERSION_PATCH=${PROJECT_VERSION_PATCH}
    )
endfunction()

set(TORCH_AI_SOURCES
    src/ai/graph.cpp
    src/ai/graph_data.cpp
    src/ai/graph_math.cpp
    src/ai/graph_path.cpp
    src/ai/graph_search.cpp
    src/ai/ai_task.cpp
    src/ai/ai_step.cpp
    src/ai/ai_jetting.cpp
    src/ai/ai_connection.cpp
    src/ai/ai_console.cpp
)

set(TORCH_V12_GHOST_SOURCES
    src/net/v12_bitstream.cpp
    src/net/v12_protocol.cpp
    src/net/v12_registry.cpp
    src/net/v12_events.cpp
    src/net/v12_datablocks.cpp
    src/net/v12_ghosts.cpp
    src/net/v12_ghost_packet.cpp
)

set(TORCH_FILESYSTEM_TEST_SOURCES
    tests/console_stub.cpp
    src/fs/file_system.cpp
    src/fs/asset_policy.cpp
    src/fs/path_policy.cpp
    src/fs/vl2_archive.cpp
)

if(WIN32)
    set(TORCH_UPNP_SOURCE src/net/upnp_hosting_windows.cpp)
    set(TORCH_CREDENTIAL_SOURCE src/won/credential_store_windows.cpp)
else()
    set(TORCH_UPNP_SOURCE src/net/upnp_hosting.cpp)
    set(TORCH_CREDENTIAL_SOURCE src/won/credential_store.cpp)
endif()

set(TORCH_ENGINE_SOURCES
    src/vision/vision_host.cpp
    src/vision/vision_feed.cpp
    src/vision/vision_service.cpp
    src/vision/vision_canvas.cpp
    src/vision/gl_proto.cpp
    src/vision/gl_stream.cpp
    src/stb_image_impl.cpp
    src/stb_image_write_impl.cpp
    src/core/engine.cpp
    src/core/platform.cpp
    src/core/dev_panel.cpp
    src/core/console.cpp
    src/core/math.cpp
    src/core/timer.cpp
    src/core/string_table.cpp
    src/fs/file_system.cpp
    src/fs/asset_policy.cpp
    src/fs/path_policy.cpp
    src/fs/vol_archive.cpp
    src/fs/vl2_archive.cpp
    src/fs/zip_archive.cpp
    src/script/dso_reader.cpp
    src/script/dso_opmap.cpp
    src/script/script_engine.cpp
    src/script/console_extras.cpp
    src/script/remote_debug.cpp
    src/script/remote_link.cpp
    src/game/show_tool.cpp
    src/script/render_modifiers.cpp
    src/postfx/postfx_runtime.cpp
    src/script/mem_patch.cpp
    src/sim/sim_natives.cpp
    src/sim/net_string_table.cpp
    src/sim/engine_object.cpp
    src/sim/game_base.cpp
    src/sim/shape_base.cpp
    src/sim/camera.cpp
    src/sim/player.cpp
    src/sim/static_shapes.cpp
    src/sim/lightning.cpp
    src/sim/precipitation.cpp
    src/sim/client_targets.cpp
    src/sim/nav_graph.cpp
    ${TORCH_AI_SOURCES}
    src/sim/target_manager.cpp
    src/sim/containers.cpp
    src/sim/projectiles.cpp
    src/sim/server_container.cpp
    src/sim/trigger.cpp
    src/sim/vehicle.cpp
    src/sim/force_field.cpp
    src/sim/projectile_aim.cpp
    src/sim/net_interface.cpp
    ${TORCH_UPNP_SOURCE}
    src/sim/game_connection.cpp
    src/sim/path_manager.cpp
    src/sim/net_object.cpp
    src/sim/scene_objects.cpp
    src/sim/datablock_pack.cpp
    src/sim/datablocks/shapes.cpp
    src/sim/datablocks/projectiles.cpp
    src/sim/datablocks/effects.cpp
    src/sim/datablocks/misc.cpp
    src/script/torquescript.cpp
    src/render/renderer.cpp
    src/render/shader.cpp
    src/render/texture.cpp
    src/render/mesh.cpp
    src/render/terrain.cpp
    src/render/terrain_holes.cpp
    src/render/modern_ground_cover.cpp
    src/render/modern_snow.cpp
    src/render/modern_rain.cpp
    src/render/modern_storm.cpp
    src/render/local_reflection.cpp
    src/render/weather_exposure.cpp
    src/render/snow_drifts.cpp
    src/render/world_post.cpp
    src/render/font.cpp
    src/render/sky.cpp
    src/render/dts_loader.cpp
    src/render/glb_loader.cpp
    src/render/dif_loader.cpp
    src/render/dif_lighting.cpp
    src/render/gui_renderer.cpp
    src/render/commander_map.cpp
    src/render/commander_tree.cpp
    src/render/gui_menu_bar.cpp
    src/render/object_tree.cpp
    src/render/gui_inspector.cpp
    src/audio/audio_system.cpp
    src/audio/mp3_decoder.cpp
    src/audio/gsm_codec.cpp
    src/net/network.cpp
    src/net/master_query.cpp
    ${TORCH_V12_GHOST_SOURCES}
    src/game/world.cpp
    src/game/game.cpp
    src/render/projected_shadows.cpp
    src/game/physics.cpp
    src/game/collision.cpp
    src/game/weapon.cpp
    src/game/hud.cpp
    src/game/radar_hud.cpp
    src/game/menu.cpp
    src/game/demo.cpp
)

add_executable(torch
    src/main.cpp
    ${TORCH_ENGINE_SOURCES}
)

target_include_directories(torch PRIVATE src ${GSM_INCLUDE_DIR})

torch_link_engine_dependencies(torch)

target_compile_definitions(torch PRIVATE GLEW_STATIC TORCH_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# Every engine source sees the GL wrappers that feed the web player (src/render/gl_wrap.h).
target_compile_options(torch PRIVATE -include ${CMAKE_SOURCE_DIR}/src/render/gl_wrap.h)
torch_set_version_definitions(torch)

# Ship the Vision UI with both development builds and installed clients.
add_custom_target(vision_assets ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/vision" "${CMAKE_CURRENT_BINARY_DIR}/assets/vision"
    COMMENT "Vision page files")
add_dependencies(torch vision_assets)
install(DIRECTORY assets/vision/web DESTINATION share/torch/assets/vision)
configure_file(third_party/wonemu/python/mesh_files_gui.py mesh_files_gui.py COPYONLY)
configure_file(third_party/wonemu/python/mesh_identity_gui.py mesh_identity_gui.py COPYONLY)
configure_file(third_party/wonemu/python/mesh_profiles_gui.py mesh_profiles_gui.py COPYONLY)
install(FILES third_party/wonemu/python/mesh_files_gui.py third_party/wonemu/python/mesh_identity_gui.py
              third_party/wonemu/python/mesh_profiles_gui.py DESTINATION share/torch)

# Dedicated server runtime; it shares the engine source set but runs headless.
add_executable(torch_server
    src/server_main.cpp
    src/game/player.cpp
    ${TORCH_ENGINE_SOURCES}
)

target_include_directories(torch_server PRIVATE src ${GSM_INCLUDE_DIR})

torch_link_engine_dependencies(torch_server)

target_compile_definitions(torch_server PRIVATE
    TORCH_DEDICATED
    TORCH_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
target_compile_options(torch_server PRIVATE -include ${CMAKE_SOURCE_DIR}/src/render/gl_wrap.h)
torch_set_version_definitions(torch_server)

if(BUILD_TESTING)
    torch_add_unit_test(torch_asset_policy_test torch_asset_policy
        tests/asset_policy_test.cpp
        src/fs/asset_policy.cpp
        ${TORCH_V12_GHOST_SOURCES}
    )
endif()

find_package(Threads REQUIRED)
set(WONEMU_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(WONEMU_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(WONEMU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/wonemu)

add_library(torch_won STATIC
    ${TORCH_CREDENTIAL_SOURCE}
    src/won/won_runtime.cpp
    src/won/won_natives.cpp)
target_include_directories(torch_won PUBLIC src)
if(WIN32)
    target_compile_definitions(torch_won PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(torch_won PRIVATE advapi32)
endif()
target_link_libraries(torch_won PUBLIC won)

add_executable(torch_wonemu third_party/wonemu/src/wonemu_main.cpp)
target_link_libraries(torch_wonemu PRIVATE won)

# Install rules and CPack packaging
install(TARGETS torch torch_server torch_wonemu
    RUNTIME DESTINATION bin)

install(FILES README.md LICENSE scripts/upnp_igd.py torque-dso.js
    DESTINATION share/torch)
install(FILES config/render-modifiers.datablocks.cfg config/render-modifiers.objects.cfg
    DESTINATION share/torch/config)
install(FILES config/reshade-shaders/Shaders/TorchCel.fx
    DESTINATION share/torch/config/reshade-shaders/Shaders)
install(FILES config/reshade-presets/Torch-Cel.ini config/reshade-presets/Torch-Modern.ini
    DESTINATION share/torch/config/reshade-presets)

set(CPACK_PACKAGE_NAME "torch")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Tribes 2 / Torque engine reimplementation")
set(CPACK_GENERATOR "TGZ")
include(CPack)

if(BUILD_TESTING)
    torch_add_unit_test(torch_platform_test torch_platform tests/platform_portability_test.cpp)
    if(WIN32)
        target_include_directories(torch_platform_test PRIVATE src/platform/windows)
        target_compile_definitions(torch_platform_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(torch_platform_test PRIVATE ws2_32)
    endif()
endif()

if(BUILD_TESTING)
add_test(NAME torch_wonemu_cli
         COMMAND ${CMAKE_SOURCE_DIR}/tests/wonemu_cli_test.sh $<TARGET_FILE:torch_wonemu>)

torch_add_won_test(torch_won_runtime_test torch_won_runtime tests/won_runtime_test.cpp)

add_executable(torch_won_interop_probe tests/won_interop_probe.cpp)
target_link_libraries(torch_won_interop_probe PRIVATE torch_won)

add_test(NAME torch_won_interop
         COMMAND ${CMAKE_SOURCE_DIR}/tests/won_interop_test.sh $<TARGET_FILE:torch_won_interop_probe>)
set_tests_properties(torch_won_interop PROPERTIES SKIP_RETURN_CODE 77)

torch_add_unit_test(torch_t2_version_test torch_t2_version tests/t2_version_test.cpp)

torch_add_unit_test(torch_cursor_policy_test torch_cursor_policy tests/cursor_policy_test.cpp)

torch_add_unit_test(torch_transform_test torch_transform
    tests/transform_test.cpp
    src/core/math.cpp
)

torch_add_unit_test(torch_mp3_decoder_test torch_mp3_decoder
    tests/mp3_decoder_test.cpp src/audio/mp3_decoder.cpp)
target_link_libraries(torch_mp3_decoder_test PRIVATE PkgConfig::MPG123)

torch_add_unit_test(torch_gsm_codec_test torch_gsm_codec
    tests/gsm_codec_test.cpp src/audio/gsm_codec.cpp)
target_include_directories(torch_gsm_codec_test PRIVATE ${GSM_INCLUDE_DIR})
target_link_libraries(torch_gsm_codec_test PRIVATE ${GSM_LIBRARY})

torch_add_unit_test(torch_voice_event_test torch_voice_event
    tests/voice_event_test.cpp
    ${TORCH_V12_GHOST_SOURCES}
)

torch_add_unit_test(torch_collision_bounds_test torch_collision_bounds
    tests/collision_bounds_test.cpp
    src/game/collision.cpp
)

torch_add_unit_test(torch_script_object_state_test torch_script_object_state
    tests/script_object_state_test.cpp)

add_executable(torch_safety_policy_test
    tests/safety_policy_test.cpp
    src/fs/path_policy.cpp
    src/net/master_query.cpp
)
target_include_directories(torch_safety_policy_test PRIVATE src)
add_test(NAME torch_safety_policy COMMAND torch_safety_policy_test)

torch_add_unit_test(torch_mission_parser_test torch_mission_parser
    tests/mission_parser_test.cpp
    src/core/math.cpp
)

torch_add_unit_test(torch_mission_discovery_test torch_mission_discovery
    tests/mission_discovery_test.cpp)

torch_add_unit_test(torch_mission_resolution_test torch_mission_resolution
    tests/mission_resolution_test.cpp
    ${TORCH_FILESYSTEM_TEST_SOURCES}
)
target_link_libraries(torch_mission_resolution_test PRIVATE ZLIB::ZLIB)

torch_add_unit_test(torch_script_scheduler_test torch_script_scheduler
    tests/script_scheduler_test.cpp)

torch_add_unit_test(torch_dialog_lifecycle_test torch_dialog_lifecycle
    tests/dialog_lifecycle_test.cpp)

torch_add_unit_test(torch_gui_input_test torch_gui_input tests/gui_input_test.cpp)

torch_add_unit_test(torch_ima_adpcm_test torch_ima_adpcm tests/ima_adpcm_test.cpp)

torch_add_unit_test(torch_action_map_owner_test torch_action_map_owner
    tests/action_map_owner_test.cpp)

torch_add_unit_test(torch_frame_telemetry_test torch_frame_telemetry
    tests/frame_telemetry_test.cpp)

torch_add_unit_test(torch_crc_challenge_test torch_crc_challenge
    tests/crc_challenge_test.cpp)

torch_add_unit_test(torch_gui_geometry_test torch_gui_geometry tests/gui_geometry_test.cpp)

torch_add_unit_test(torch_console_args_test torch_console_args tests/console_args_test.cpp)

torch_add_unit_test(torch_launch_args_test torch_launch_args tests/launch_args_test.cpp)

torch_add_unit_test(torch_script_demo_contract_test torch_script_demo_contract
    tests/script_demo_contract_test.cpp)
torch_add_unit_test(torch_native_recording_test torch_native_recording
    tests/native_recording_test.cpp
    ${TORCH_V12_GHOST_SOURCES}
)
target_link_libraries(torch_native_recording_test PRIVATE ZLIB::ZLIB)

torch_add_unit_test(torch_trigger_test torch_trigger
    tests/trigger_test.cpp
    src/core/math.cpp
)

torch_add_unit_test(torch_underwater_audio_test torch_underwater_audio
    tests/underwater_audio_test.cpp
)

torch_add_unit_test(torch_audio_environment_test torch_audio_environment
    tests/audio_environment_test.cpp
)

torch_add_unit_test(torch_audio_resource_test torch_audio_resource tests/audio_resource_test.cpp)

torch_add_unit_test(torch_time_scale_test torch_time_scale tests/time_scale_test.cpp)

torch_add_unit_test(torch_projectile_audio_test torch_projectile_audio
    tests/projectile_audio_test.cpp)

torch_add_unit_test(torch_projectile_material_test torch_projectile_material
    tests/projectile_material_test.cpp)

torch_add_unit_test(torch_weapon_spawn_test torch_weapon_spawn
    tests/weapon_spawn_test.cpp
    src/game/weapon.cpp
)
target_compile_options(torch_weapon_spawn_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(torch_weapon_spawn_test PRIVATE -Wl,--gc-sections)
target_link_libraries(torch_weapon_spawn_test PRIVATE m)

torch_add_unit_test(torch_dynamic_lighting_test torch_dynamic_lighting
    tests/dynamic_lighting_test.cpp)

set(TORCH_PARITY_ENGINE_SOURCES ${TORCH_ENGINE_SOURCES})
list(REMOVE_ITEM TORCH_PARITY_ENGINE_SOURCES src/game/hud.cpp src/game/menu.cpp)
list(APPEND TORCH_PARITY_ENGINE_SOURCES src/game/player.cpp)
torch_add_engine_test(torch_parity_test torch_parity
    tests/parity_test.cpp
    ${TORCH_PARITY_ENGINE_SOURCES}
)
target_compile_options(torch_parity_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(torch_parity_test PRIVATE -Wl,--gc-sections)

set(TORCH_INTEGRATION_ENGINE_SOURCES
    ${TORCH_ENGINE_SOURCES}
    src/game/player.cpp
)
torch_add_engine_test(torch_network_loopback_test torch_network_loopback
    tests/network_loopback_test.cpp
    ${TORCH_INTEGRATION_ENGINE_SOURCES}
)
# Runs with a disposable local wonemu and a separately built Go mesh sidecar.
add_executable(torch_mesh_game_admission_probe EXCLUDE_FROM_ALL
    tests/mesh_game_admission_probe.cpp
    ${TORCH_ENGINE_SOURCES}
)
torch_configure_engine_test(torch_mesh_game_admission_probe)

torch_add_engine_test(torch_nav_graph_test torch_nav_graph
    tests/nav_graph_test.cpp
    ${TORCH_INTEGRATION_ENGINE_SOURCES}
)
set_tests_properties(torch_network_loopback PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
set_tests_properties(torch_nav_graph PROPERTIES SKIP_RETURN_CODE 77)

torch_add_engine_test(torch_target_manager_test torch_target_manager
    tests/target_manager_test.cpp
    ${TORCH_INTEGRATION_ENGINE_SOURCES}
)
set_tests_properties(torch_target_manager PROPERTIES TIMEOUT 10)

set(TORCH_DEMO_TEST_SOURCES
    src/game/demo.cpp
    src/core/math.cpp
    ${TORCH_V12_GHOST_SOURCES}
)
add_executable(torch_demo_snapshot_test
    tests/demo_snapshot_test.cpp
    ${TORCH_DEMO_TEST_SOURCES}
)
torch_configure_demo_test(torch_demo_snapshot_test)
add_test(NAME torch_demo_snapshot
    COMMAND torch_demo_snapshot_test
        $ENV{HOME}/.torch/base/recordings/treachery.rec)
add_test(NAME torch_demo_katabatic_hud_seek
    COMMAND torch_demo_snapshot_test
        $ENV{HOME}/.loki/tribes2/base/recordings/demo006.rec)
set_tests_properties(torch_demo_katabatic_hud_seek PROPERTIES SKIP_REGULAR_EXPRESSION "^SKIP:")
add_test(NAME torch_demo_minotaur
    COMMAND torch_demo_snapshot_test
        $ENV{HOME}/.torch/base/recordings/TWL_Minotaur.rec)
add_test(NAME torch_demo_damnation
    COMMAND torch_demo_snapshot_test
        $ENV{HOME}/.torch/base/recordings/lonzo_damnation.rec)
add_test(NAME torch_demo_native_full_roster
    COMMAND torch_demo_snapshot_test
        $ENV{HOME}/.loki/tribes2/base/recordings/tribesforever-444.rec)
set_tests_properties(torch_demo_native_full_roster PROPERTIES SKIP_REGULAR_EXPRESSION "^SKIP:")
add_test(NAME torch_demo_mpb
    COMMAND torch_demo_snapshot_test
        $ENV{HOME}/.torch/base/recordings/T2-25034-MPB-Tank-2004.rec)
add_test(NAME torch_demo_shrike_commands
    COMMAND torch_demo_snapshot_test
        $ENV{HOME}/.torch/base/recordings/T2-25034-Shrike-2004.rec)
set_tests_properties(torch_demo_snapshot torch_demo_minotaur torch_demo_damnation torch_demo_mpb torch_demo_shrike_commands
    PROPERTIES SKIP_REGULAR_EXPRESSION "^SKIP:")
foreach(recording Katabatic_TWL_SH_vs_OHM SES_Divinity ZProtoSS_Katabatic_2002 Xargon_test)
    add_test(NAME torch_demo_24834_${recording}
        COMMAND torch_demo_snapshot_test $ENV{HOME}/.torch/base/recordings/${recording}.rec)
    set_tests_properties(torch_demo_24834_${recording} PROPERTIES SKIP_REGULAR_EXPRESSION "^SKIP:")
endforeach()

add_executable(torch_vision_host_test
    tests/vision_host_test.cpp
    src/vision/vision_host.cpp
)
target_include_directories(torch_vision_host_test PRIVATE src)
target_link_libraries(torch_vision_host_test PRIVATE Threads::Threads)
add_test(NAME torch_vision_host COMMAND torch_vision_host_test)

# Vision feed: the JSON shapes, message parsing and map-file builders (no engine).
add_executable(torch_vision_feed_test
    tests/vision_feed_test.cpp
    src/vision/vision_feed.cpp
)
target_include_directories(torch_vision_feed_test PRIVATE src)
add_test(NAME torch_vision_feed COMMAND torch_vision_feed_test)

# GL command stream wire format and shader translator (no GL).
add_executable(torch_gl_proto_test
    tests/gl_proto_test.cpp
    src/vision/gl_proto.cpp
)
target_include_directories(torch_gl_proto_test PRIVATE src)
target_compile_definitions(torch_gl_proto_test PRIVATE TORCH_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME torch_gl_proto COMMAND torch_gl_proto_test)
# The player page's op table is generated from the C++ one.
add_test(NAME torch_gl_ops_js COMMAND ${CMAKE_SOURCE_DIR}/tools/gen_gl_ops.py --check)

add_executable(torch_torque_bit_writer_test
    tests/torque_bit_writer_test.cpp
    tests/console_stub.cpp
    ${TORCH_DEMO_TEST_SOURCES}
)
torch_configure_demo_test(torch_torque_bit_writer_test)
add_test(NAME torch_torque_bit_writer COMMAND torch_torque_bit_writer_test)

set(TORCH_DATABLOCK_PACK_TEST_SOURCES
    tests/console_stub.cpp
    tests/vmvalue_stub.cpp
    src/sim/datablock_pack.cpp
    src/sim/datablocks/shapes.cpp
    src/sim/datablocks/projectiles.cpp
    src/sim/datablocks/effects.cpp
    src/sim/datablocks/misc.cpp
    src/net/v12_bitstream.cpp
    src/net/v12_registry.cpp
    src/net/v12_datablocks.cpp
)
torch_add_datablock_pack_test(torch_datablock_pack_shapes_test torch_datablock_pack_shapes
    tests/datablock_pack_shapes_test.cpp)

torch_add_datablock_pack_test(torch_datablock_pack_projectiles_test torch_datablock_pack_projectiles
    tests/datablock_pack_projectiles_test.cpp)

torch_add_datablock_pack_test(torch_datablock_pack_effects_test torch_datablock_pack_effects
    tests/datablock_pack_effects_test.cpp)

torch_add_datablock_pack_test(torch_datablock_pack_misc_test torch_datablock_pack_misc
    tests/datablock_pack_misc_test.cpp)

torch_add_unit_test(torch_demo_mission_replacement_test torch_demo_mission_replacement
    tests/demo_mission_replacement_test.cpp)

torch_add_unit_test(torch_demo_text_test torch_demo_text tests/demo_text_test.cpp)

torch_add_unit_test(torch_weapon_image_state_test torch_weapon_image_state
    tests/weapon_image_state_test.cpp)

torch_add_unit_test(torch_vehicle_jets_test torch_vehicle_jets tests/vehicle_jets_test.cpp)

torch_add_unit_test(torch_projectile_physics_test torch_projectile_physics
    tests/projectile_physics_test.cpp)

torch_add_unit_test(torch_flare_spikes_test torch_flare_spikes tests/flare_spikes_test.cpp)

torch_add_unit_test(torch_shape_lighting_test torch_shape_lighting tests/shape_lighting_test.cpp)

torch_add_unit_test(torch_dif_lighting_test torch_dif_lighting tests/dif_lighting_test.cpp)

torch_add_unit_test(torch_dts_detail_test torch_dts_detail tests/dts_detail_test.cpp)

torch_add_unit_test(torch_player_animation_test torch_player_animation
    tests/player_animation_test.cpp)

torch_add_unit_test(torch_dts_animation_test torch_dts_animation
    tests/dts_animation_test.cpp
    src/core/math.cpp
)

torch_add_unit_test(torch_fog_math_test torch_fog_math tests/fog_math_test.cpp)

torch_add_unit_test(torch_environment_commands_test torch_environment_commands
    tests/environment_commands_test.cpp)

torch_add_unit_test(torch_filesystem_precedence_test torch_filesystem_precedence
    tests/filesystem_precedence_test.cpp
    ${TORCH_FILESYSTEM_TEST_SOURCES}
    src/fs/zip_archive.cpp
)
target_link_libraries(torch_filesystem_precedence_test PRIVATE ZLIB::ZLIB PkgConfig::LIBZIP)

torch_add_unit_test(torch_dso_reader_test torch_dso_reader
    tests/dso_reader_test.cpp
    tests/console_stub.cpp
    src/script/dso_reader.cpp
    src/script/dso_opmap.cpp
)

torch_add_unit_test(torch_decal_runtime_test torch_decal_runtime tests/decal_runtime_test.cpp)

torch_add_unit_test(torch_render_order_test torch_render_order tests/render_order_test.cpp)

torch_add_unit_test(torch_wind_test torch_wind tests/wind_test.cpp)

torch_add_unit_test(torch_precipitation_parity_test torch_precipitation_parity
    tests/precipitation_parity_test.cpp)

torch_add_unit_test(torch_sky_parity_test torch_sky_parity tests/sky_parity_test.cpp)

torch_add_unit_test(torch_text_layout_test torch_text_layout tests/text_layout_test.cpp)

torch_add_unit_test(torch_script_conversion_test torch_script_conversion
    tests/script_conversion_test.cpp)

torch_add_unit_test(torch_menu_parity_test torch_menu_parity tests/menu_parity_test.cpp)

torch_add_unit_test(torch_item_visibility_test torch_item_visibility
    tests/item_visibility_test.cpp)

add_executable(torch_remote_link_probe tests/remote_link_probe.cpp src/script/remote_link.cpp)
target_include_directories(torch_remote_link_probe PRIVATE src)
target_link_libraries(torch_remote_link_probe PRIVATE Threads::Threads)
add_test(NAME torch_remote_interop
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/remote_interop_test.py
        $<TARGET_FILE:torch_remote_link_probe> $<TARGET_FILE:torch_server>)
set_tests_properties(torch_remote_interop PROPERTIES TIMEOUT 105)

add_test(NAME torch_runtime_lifecycle
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/runtime_lifecycle_test.sh
        $<TARGET_FILE:torch> $<TARGET_FILE:torch_server>)
set_tests_properties(torch_runtime_lifecycle PROPERTIES TIMEOUT 240)

add_test(NAME torch_warrior_player_view
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/warrior_player_view_test.sh
        $<TARGET_FILE:torch> ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(torch_warrior_player_view PROPERTIES
    TIMEOUT 60 SKIP_REGULAR_EXPRESSION "^SKIP:")

add_test(NAME torch_launch_matrix
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/launch_matrix_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_launch_matrix PROPERTIES TIMEOUT 120)

add_test(NAME torch_help_output
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/help_output_test.sh
        $<TARGET_FILE:torch> $<TARGET_FILE:torch_server>)

add_test(NAME torch_script_path_precedence
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/script_path_precedence_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_script_path_precedence PROPERTIES TIMEOUT 45)

add_test(NAME torch_script_dependency
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/script_dependency_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_script_dependency PROPERTIES TIMEOUT 60)

add_test(NAME torch_script_compile_failure
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/script_compile_failure_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_script_compile_failure PROPERTIES TIMEOUT 45)

add_test(NAME torch_script_dso_roundtrip
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/script_dso_roundtrip_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_script_dso_roundtrip PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)

add_test(NAME torch_dso_native_startup
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/dso_native_startup_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_dso_native_startup PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)

add_executable(torch_dso_opmap_probe tests/dso_opmap_probe.cpp tests/console_stub.cpp
    src/script/dso_reader.cpp src/script/dso_opmap.cpp)
torch_configure_unit_test(torch_dso_opmap_probe)
add_test(NAME torch_dso_opmap_targets
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/dso_opmap_targets_test.sh
        $<TARGET_FILE:torch_dso_opmap_probe> ${CMAKE_CURRENT_SOURCE_DIR}/torque-dso.js)
set_tests_properties(torch_dso_opmap_targets PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)

add_test(NAME torch_mouse_device
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/mouse_device_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_mouse_device PROPERTIES TIMEOUT 45)

add_test(NAME torch_script_word_range
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/script_word_range_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_script_word_range PROPERTIES TIMEOUT 45)
add_test(NAME torch_script_object_semantics
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/script_object_semantics_test.sh
        $<TARGET_FILE:torch>)
set_tests_properties(torch_script_object_semantics PROPERTIES TIMEOUT 45)
# The engine holds a single-instance lock: tests that launch it run one at a time.
set_tests_properties(torch_runtime_lifecycle torch_launch_matrix torch_help_output
    torch_warrior_player_view torch_script_path_precedence torch_script_dependency torch_script_compile_failure
    torch_script_dso_roundtrip torch_dso_native_startup torch_mouse_device torch_script_word_range
    torch_script_object_semantics PROPERTIES RESOURCE_LOCK torch_instance)

torch_add_unit_test(torch_shadow_projection_test torch_shadow_projection
    tests/shadow_projection_test.cpp src/core/math.cpp)

torch_add_unit_test(torch_timeline_random_test torch_timeline_random
    tests/timeline_random_test.cpp)

torch_add_unit_test(torch_shape_threads_test torch_shape_threads tests/shape_threads_test.cpp)

torch_add_unit_test(torch_demo_camera_test torch_demo_camera tests/demo_camera_test.cpp)

torch_add_unit_test(torch_item_physics_test torch_item_physics tests/item_physics_test.cpp)

torch_add_unit_test(torch_fluid_test torch_fluid tests/fluid_test.cpp)

torch_add_unit_test(torch_debris_physics_test torch_debris_physics
    tests/debris_physics_test.cpp src/core/math.cpp)

torch_add_unit_test(torch_player_prediction_test torch_player_prediction
    tests/player_prediction_test.cpp)

torch_add_unit_test(torch_dts_triggers_test torch_dts_triggers tests/dts_triggers_test.cpp)
target_link_libraries(torch_dts_triggers_test PRIVATE PkgConfig::GLEW OpenGL::GL)

torch_add_unit_test(torch_remote_command_test torch_remote_command tests/remote_command_test.cpp)

torch_add_unit_test(torch_eye_candy_test torch_eye_candy tests/eye_candy_test.cpp)
torch_add_unit_test(torch_snapshot_texture_cache_test torch_snapshot_texture_cache
    tests/snapshot_texture_cache_test.cpp)
torch_add_unit_test(torch_modern_canopy_test torch_modern_canopy
    tests/modern_canopy_test.cpp src/core/math.cpp)
torch_add_unit_test(torch_world_post_test torch_world_post
    tests/world_post_test.cpp tests/console_stub.cpp src/render/world_post.cpp
    src/vision/gl_stream.cpp src/vision/gl_proto.cpp)
target_link_libraries(torch_world_post_test PRIVATE PkgConfig::SDL3 PkgConfig::GLEW
    OpenGL::GL ZLIB::ZLIB Threads::Threads)
set_tests_properties(torch_world_post PROPERTIES
    ENVIRONMENT "SDL_VIDEODRIVER=offscreen" SKIP_RETURN_CODE 77 TIMEOUT 15)
torch_add_unit_test(torch_render_rules_test torch_render_rules tests/render_rules_test.cpp)
torch_add_unit_test(torch_object_cull_test torch_object_cull tests/object_cull_test.cpp)
torch_add_unit_test(torch_view_screen_test torch_view_screen tests/view_screen_test.cpp)
torch_add_unit_test(torch_spectator_director_test torch_spectator_director tests/spectator_director_test.cpp)
torch_add_unit_test(torch_camera_tour_test torch_camera_tour tests/camera_tour_test.cpp)
torch_add_unit_test(torch_credential_store_test torch_credential_store
    tests/credential_store_test.cpp src/won/credential_store.cpp)
torch_add_unit_test(torch_spectator_link_test torch_spectator_link tests/spectator_link_test.cpp)
torch_add_unit_test(torch_upnp_hosting_test torch_upnp_hosting
    tests/upnp_hosting_test.cpp src/net/upnp_hosting.cpp)
target_link_libraries(torch_upnp_hosting_test PRIVATE Threads::Threads)
set_tests_properties(torch_upnp_hosting PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)
find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME torch_mapgenius_settings
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/mapgenius_settings_test.py)
    find_program(GLSLANG_VALIDATOR glslangValidator)
    if(GLSLANG_VALIDATOR)
        add_test(NAME torch_mapgenius_shaders
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/mapgenius_shaders_test.py ${GLSLANG_VALIDATOR})
    endif()
    add_test(NAME torch_upnp_server
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/upnp_server_test.py $<TARGET_FILE:torch_server>)
    set_tests_properties(torch_upnp_server PROPERTIES TIMEOUT 30)
endif()

torch_add_unit_test(torch_hook_options_test torch_hook_options tests/hook_options_test.cpp)

torch_add_won_test(torch_mem_patch_test torch_mem_patch
    tests/mem_patch_test.cpp src/script/mem_patch.cpp)
target_include_directories(torch_mem_patch_test PRIVATE src)
endif()

# ReShade FX effect compiler (vendored, GLSL back end only) and its test.
add_library(torch_reshadefx STATIC
    third_party/reshadefx/effect_lexer.cpp
    third_party/reshadefx/effect_preprocessor.cpp
    third_party/reshadefx/effect_expression.cpp
    third_party/reshadefx/effect_parser_exp.cpp
    third_party/reshadefx/effect_parser_stmt.cpp
    third_party/reshadefx/effect_symbol_table.cpp
    third_party/reshadefx/effect_codegen_glsl.cpp)
target_include_directories(torch_reshadefx PUBLIC third_party/reshadefx)
target_compile_options(torch_reshadefx PRIVATE -w)

if(BUILD_TESTING)
    torch_add_unit_test(torch_reshadefx_test torch_reshadefx tests/reshadefx_test.cpp)
    target_link_libraries(torch_reshadefx_test PRIVATE torch_reshadefx)
    target_compile_definitions(torch_reshadefx_test PRIVATE
        POSTFX_FIXTURE_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/postfx")

    torch_add_unit_test(torch_postfx_preset_test torch_postfx_preset tests/postfx_preset_test.cpp)
endif()

if(MINGW)
    target_compile_options(torch_reshadefx PRIVATE -fno-char8_t)
endif()

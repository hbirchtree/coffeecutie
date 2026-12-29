set(BLAM_HALO_VERSION "xbox_version_t" CACHE STRING "")
set(BLAMG_EMBEDDED_REPORT_URL "" CACHE STRING "")
set(BLAM_CURSED OFF CACHE STRING "Cursed experiments")

find_package(GameNetworkingSockets CONFIG)
if(EMSCRIPTEN)
    find_package(datachannel-wasm CONFIG)
else()
    find_package(LibDataChannel CONFIG QUIET)
endif()
option(BUILD_PHYSICS "Enable Bullet physics support" ON)
if(BUILD_PHYSICS)
    find_package(Bullet CONFIG QUIET)
endif()
include(ResourcePackaging)

set(BUNDLED_LIBS)
# OpenAL has to have shared linkage
if(BUILD_OPENAL)
    if(ANDROID)
        find_package(OpenSL REQUIRED)
    endif()
    find_package(OpenAL CONFIG REQUIRED)
    set(BUNDLED_LIBS OpenAL::OpenAL)
    if(BUILD_BLAM_DIMETER AND BUILD_OPENAL_WMA)
        find_package(libwma CONFIG REQUIRED)
        list(APPEND BUNDLED_LIBS libwma::wma)
    endif()
    if(BUILD_BLAM_ELEGY AND BUILD_OPENAL_XMA2)
        find_package(ffmpeg-decoders CONFIG REQUIRED)
        list(APPEND BUNDLED_LIBS ffmpeg-decoders::ffmpeg-decoders)
    endif()
endif()

resource_dir_package(
    TARGET BlamGraphics.assets
    SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/graphics_data
)
coffee_application(
  TARGET BlamGraphics
  TITLE "Blam Graphics"
  SOURCES
        ai/actors.cpp
        ai/nav_mesh.cpp
        ai/takeover.cpp
        animation/animation_controller.cpp
        audio/impact_sounds.cpp
        audio/sounds.cpp
        audio/vehicle_sounds.cpp
        caching/caching.cpp
        caching/resource_creation.cpp
        combat/damage.cpp
        combat/projectiles.cpp
        combat/weapons.cpp
        debug_ui/widgets.cpp
        game/bots.cpp
        game/campaign_controller.cpp
        game/checkpoint.cpp
        game/ctf_flags.cpp
        game/easter_eggs.cpp
        game/film.cpp
        game/forge_controller.cpp
        game/game_mode.cpp
        game/game_types.cpp
        game/multiplayer_controller.cpp
        game/object_respawn.cpp
        game/save_state.cpp
        game/teleporters.cpp
        graphics.cpp
        input/touch_overlay.cpp
        loading/loading.cpp
        loading/map_loading.cpp
        loading/offline_maps.cpp
        network/gateway_fleet_registration.cpp
        network/networking.cpp
        network/relevance.cpp
        network/webrtc_identity.cpp
        network/webrtc_signaling.cpp
        physics.cpp
        player/camera_control.cpp
        player/gameplay.cpp
        player/player_controller.cpp
        player/view_kick.cpp
        render/effects.cpp
        render/gravity_storm.cpp
        render/monitors.cpp
        render/occluder.cpp
        render/performance.cpp
        render/rendering.cpp
        scripting/level_scripts.cpp
        scripting/script_component.cpp
        ticks.cpp
        ui/hud.cpp
        ui/chat_input.cpp
        ui/ui.cpp
        ui/ui_game_setup.cpp
        ui/ui_game_types.cpp
        ui/ui_profile.cpp
        ui/ui_server_browser.cpp
        world/devices.cpp
  LIBRARIES Blam Core Image GLeamRHI ComponentBundleSetup
  BUNDLE_LIBRARIES ${BUNDLED_LIBS}
  SCHEMES blam halo
  ICON_ASSET ${CMAKE_CURRENT_SOURCE_DIR}/icon_asset_plain.svg
  RESOURCES "${CMAKE_CURRENT_BINARY_DIR}/assets"
)
add_dependencies(BlamGraphics BlamGraphics.assets)
# Crunched assets (textures/meshes as constexpr arrays) land here.
target_include_directories(BlamGraphics PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}/generated
  ${CMAKE_CURRENT_SOURCE_DIR}
)
# Crunched data lives in its own translation unit, so including the header
# does not drag the initialisers into every consumer
file(GLOB BLAMG_CRUNCHED_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_BINARY_DIR}/generated/crunched/*.cpp)
target_sources(BlamGraphics PRIVATE ${BLAMG_CRUNCHED_SOURCES})

#target_precompile_headers(
#  BlamGraphics PRIVATE
#  # $<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/caching/caching.h>
#  # $<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/components.h>
#)
# Two of the pool go to openal-soft: its mixer and its event thread; one to
# FileMapper downloads
set_target_properties(
  BlamGraphics
  PROPERTIES EMSCRIPTEN_THREADPOOL_SIZE 7
             EMSCRIPTEN_GROWABLE_MEMORY OFF
             EMSCRIPTEN_HEAP_SIZE 1024
             APP_PRIMARY_COLOR "#1B4652"
             APP_SECONDARY_COLOR "#2A0C33"
             APP_GRID_COLOR "#02FFFFFF"
)
target_compile_definitions(BlamGraphics
    PUBLIC
    -DBLAM_HALO_VERSION=${BLAM_HALO_VERSION}
    -DEMBEDDED_REPORT_URL=\"${BLAMG_EMBEDDED_REPORT_URL}\"
)

if(TARGET Net)
  target_link_libraries(BlamGraphics PUBLIC Net)
endif()
if(EMSCRIPTEN)
  # Lists maps uploaded to OPFS by BlamMapUpload before main() runs
  target_link_options(BlamGraphics PUBLIC
    -sFETCH
    --pre-js=${CMAKE_CURRENT_SOURCE_DIR}/loading/offline_maps_preload.js
  )
  set_property(
    TARGET BlamGraphics APPEND
    PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/loading/offline_maps_preload.js
  )
endif()
if(TARGET DiscordLatte)
    target_link_libraries(BlamGraphics PUBLIC DiscordLatte)
endif()
if(BUILD_GNS AND GameNetworkingSockets_FOUND AND
        (WIN32 OR
         (APPLE AND NOT IOS) OR
         CMAKE_SYSTEM_NAME STREQUAL "Linux") AND NOT (
        ANDROID OR EMSCRIPTEN
     )
)
    # Joins servers on behalf of consoles that only have UDP (GameCube)
    add_subdirectory(
        ${PROJECT_SOURCE_DIR}/tools/blam/gc-gateway
        ${CMAKE_CURRENT_BINARY_DIR}/gc-gateway
    )
    # Load-test bots, many client connections in one process
    add_subdirectory(
        ${PROJECT_SOURCE_DIR}/tools/blam/bots
        ${CMAKE_CURRENT_BINARY_DIR}/bots
    )
endif()
if(BUILD_GNS AND GameNetworkingSockets_FOUND)
    target_link_libraries(BlamGraphics PUBLIC
        GameNetworkingSockets::GameNetworkingSockets_s
    )
    target_compile_definitions(BlamGraphics PUBLIC -DUSE_NETWORKING=1)
    # Peer identity keys and certificate signing (webrtc_identity.cpp) are a
    # GNS-level concern, not a WebRTC one -- a plain UDP or P2P connection
    # authenticates the same way -- so OpenSSL is needed wherever networking
    # is, independently of the DataChannel transport below.
    target_link_libraries(BlamGraphics PUBLIC
        OpenSSL::SSL
        OpenSSL::Crypto
    )
endif()
if(BUILD_GNS AND
        GameNetworkingSockets_FOUND AND
        (LibDataChannel_FOUND OR EMSCRIPTEN)
)
    if(EMSCRIPTEN)
        target_link_libraries(BlamGraphics PUBLIC
            datachannel-wasm::datachannel-wasm
        )
    else()
        target_link_libraries(BlamGraphics PUBLIC
            LibDataChannel::LibDataChannel
        )
    endif()
    target_link_libraries(BlamGraphics PUBLIC
        OpenSSL::SSL
        OpenSSL::Crypto
    )
    target_compile_definitions(BlamGraphics PUBLIC -DUSE_WEBRTC_TRANSPORT=1)
endif()
if(TARGET ImGui)
    target_link_libraries(BlamGraphics PUBLIC ImGui)
endif()
if(TARGET OAF)
    target_link_libraries(BlamGraphics PUBLIC OAF)
endif()
if(BUILD_PHYSICS AND BULLET_FOUND)
    target_compile_definitions(BlamGraphics PRIVATE -DFEATURE_ENABLE_BULLET3=1)
    target_link_libraries(BlamGraphics PRIVATE ${BULLET_LIBRARIES})
    target_include_directories(BlamGraphics PRIVATE ${BULLET_INCLUDE_DIR})
endif()

if(BLAM_CURSED)
    find_package(BZip2 REQUIRED)
    # hash-library: SHA-256 for the RS2 cache content signature
    # (rs2_geometry.h); PeripheralPlatform only links it on Windows.
    find_library(HASH_LIBRARY_LIB hash-library)
    target_sources(BlamGraphics PRIVATE
      cursed.cpp
    )
    target_link_libraries(BlamGraphics PRIVATE
      BZip2::BZip2
      ${HASH_LIBRARY_LIB}
    )
    target_compile_definitions(BlamGraphics PRIVATE
      -DBLAM_CURSED_ENABLED
    )
endif()
if(BUILD_BLAM_DIMETER)
    target_sources(BlamGraphics PRIVATE
      h2/h2_loader.cpp
      h2/h2_occluder.cpp
      h2/h2_renderer.cpp
      h2/h2_shell.cpp
      h2/h2_sound.cpp
    )
endif()
if(BUILD_BLAM_ELEGY)
    target_sources(BlamGraphics PRIVATE
      h3/h3_loader.cpp
      h3/h3_renderer.cpp
      h3/h3_sound.cpp
    )
endif()
if(BUILD_BLAM_DIMETER OR BUILD_BLAM_ELEGY)
    target_sources(BlamGraphics PRIVATE
      world/game_hud.cpp
      world/looping_music.cpp
      world/map_lifecycle.cpp
      world/player_spawn.cpp
      world/texels.cpp
      world/world_gpu.cpp
    )
endif()


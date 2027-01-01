# BlamGraphics on the GameCube: the game's own systems, with a GX renderer and
# no GL. Joins servers through BlamGCGateway in place of GameNetworkingSockets.
# Its maps go through map-big-endian.
find_package(Bullet CONFIG REQUIRED)
find_package(libogc CONFIG REQUIRED)

set(GAME ${CMAKE_CURRENT_SOURCE_DIR}/..)
coffee_application(
  TARGET BlamGraphicsGX
  TITLE "BlamGraphics"
  SOURCES
    main.cpp
    map_window.cpp
    block_pool.cpp
    gateway_link.cpp
    geometry.cpp
    effects.cpp
    hud.cpp
    identity.cpp
    impostors.cpp
    menu.cpp
    materials.cpp
    pack.cpp
    quads.cpp
    renderer.cpp
    textures.cpp
    wire_order.cpp
    resources.cpp
    faults.cpp
    sqrt.cpp
    ${GAME}/ai/actors.cpp
    ${GAME}/ai/nav_mesh.cpp
    ${GAME}/ai/takeover.cpp
    ${GAME}/animation/animation_controller.cpp
    ${GAME}/audio/impact_sounds.cpp
    ${GAME}/audio/sounds.cpp
    ${GAME}/audio/vehicle_sounds.cpp
    ${GAME}/caching/caching.cpp
    ${GAME}/combat/damage.cpp
    ${GAME}/combat/projectiles.cpp
    ${GAME}/combat/weapons.cpp
    ${GAME}/game/bots.cpp
    ${GAME}/game/campaign_controller.cpp
    ${GAME}/game/checkpoint.cpp
    ${GAME}/game/ctf_flags.cpp
    ${GAME}/game/game_mode.cpp
    ${GAME}/game/game_types.cpp
    ${GAME}/game/multiplayer_controller.cpp
    ${GAME}/game/object_respawn.cpp
    ${GAME}/game/save_state.cpp
    ${GAME}/game/teleporters.cpp
    ${GAME}/loading/loading.cpp
    ${GAME}/loading/map_loading.cpp
    ${GAME}/loading/offline_maps.cpp
    ${GAME}/network/networking.cpp
    ${GAME}/network/relevance.cpp
    ${GAME}/physics.cpp
    ${GAME}/player/camera_control.cpp
    ${GAME}/player/camera_setup.cpp
    ${GAME}/player/gameplay.cpp
    ${GAME}/player/player_controller.cpp
    ${GAME}/player/view_kick.cpp
    ${GAME}/render/effects.cpp
    ${GAME}/render/occluder.cpp
    ${GAME}/render/performance.cpp
    ${GAME}/scripting/script_component.cpp
    ${GAME}/ticks.cpp
    ${GAME}/ui/chat_input.cpp
    ${GAME}/ui/hud.cpp
    ${GAME}/ui/ui.cpp
    ${GAME}/ui/ui_game_setup.cpp
    ${GAME}/ui/ui_game_types.cpp
    ${GAME}/ui/ui_profile.cpp
    ${GAME}/world/devices.cpp
    ${GAME}/world/player_spawn.cpp
  LIBRARIES Core EntComp ComponentBundleSetup Blam
  RESOURCES ${PROJECT_SOURCE_DIR}/examples/blam/gx-bsp/resources
)
# The shim stands in for gleam, so it goes first
target_include_directories(BlamGraphicsGX BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/shim ${GAME}
    ${PROJECT_SOURCE_DIR}/tools/blam/gc-gateway/include)
target_compile_definitions(BlamGraphicsGX PRIVATE BLAM_HALO_VERSION=xbox_version_t FEATURE_ENABLE_BULLET3=1 FEATURE_ENABLE_OAF=1
    USE_NETWORKING=1 NETWORK_CLIENT_ONLY=1 DISABLE_FILM_SYSTEM=1)
target_compile_options(BlamGraphicsGX PRIVATE -Os -ffunction-sections -fdata-sections -w)
target_include_directories(BlamGraphicsGX SYSTEM PRIVATE ${BULLET_INCLUDE_DIRS})
target_link_libraries(BlamGraphicsGX PRIVATE Gexxo libogc::bba GekkoAudio GCDolBoot ${BULLET_LIBRARIES})
target_link_options(BlamGraphicsGX PRIVATE -Wl,--gc-sections -Wl,--no-eh-frame-hdr -Wl,--wrap=__cxa_throw -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/BlamGraphicsGX.ld.txt)
# Linked at a fixed address, so what's global needs no table to be found through
set_target_properties(BlamGraphicsGX PROPERTIES POSITION_INDEPENDENT_CODE OFF)
set_source_files_properties(sqrt.cpp PROPERTIES COMPILE_OPTIONS "-O2")
# Where the frame goes, for a fifth more code in each. The rest is better off small
set_source_files_properties(
  geometry.cpp quads.cpp renderer.cpp textures.cpp
  ${GAME}/ai/nav_mesh.cpp ${GAME}/animation/animation_controller.cpp ${GAME}/physics.cpp ${GAME}/render/occluder.cpp
  PROPERTIES COMPILE_OPTIONS "-O2;-finline-limit=20;--param=max-inline-insns-auto=10")

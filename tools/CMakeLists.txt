option(BUILD_ASSET_TOOLS OFF
       "Build tools for packaging textures, shaders and etc."
)

if(BUILD_ASSET_TOOLS)
  add_subdirectory(data-management/shader-processor)
  add_subdirectory(data-management/texture-compressor)
endif()
if(${CMAKE_SYSTEM} STREQUAL Linux
   OR (APPLE AND NOT IOS)
)
  add_subdirectory(crash-recovery)
endif()

if(BUILD_BLAM AND BUILD_ASSET_TOOLS)
  add_subdirectory(blam/map-transcoder)
endif()

# Test rig tools that run on the console
if(GAMECUBE)
  add_subdirectory(gamecube/dolboot)
endif()
if(GAMECUBE AND NOT WII)
  add_subdirectory(gamecube/netboot)
endif()

option(BUILD_BENCHMARKS "Build micro benchmark tools" OFF)
if(BUILD_BENCHMARKS)
  add_subdirectory(compo-bench)
endif()

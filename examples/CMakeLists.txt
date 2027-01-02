#
# Here lies examples of code usage
#

add_subdirectory(core/env-test)

if(BUILD_GLEAM OR BUILD_GX)
  add_subdirectory(gleam/rhi/base-test)
endif()

if(BUILD_BLAM AND BUILD_GLEAM)
  add_subdirectory(blam/cblam-testing)
  if(NOT (ANDROID OR APPLE OR MINGW))
    add_subdirectory(blam/cblam-pose-demo)
  endif()
endif()

if(BUILD_BLAM AND NOT (
    ANDROID OR
    APPLE OR
    EMSCRIPTEN OR
    IOS OR
    GAMECUBE OR
    WII)
)
  # Apple's Clang yells at volta-info
  add_subdirectory(blam/dimeter-info)
  if(BUILD_BLAM_ELEGY)
    add_subdirectory(blam/elegy-info)
  endif()
  add_subdirectory(blam/map-big-endian)
  add_subdirectory(blam/map-decompress)
  add_subdirectory(blam/script-dumper)
  add_subdirectory(blam/volta-info)
endif()

# Stores maps in the browser for the web builds of BlamGraphics
if(BUILD_BLAM AND EMSCRIPTEN AND CMAKE_SIZEOF_VOID_P EQUAL 4)
  add_subdirectory(blam/map-upload)
endif()

# Trimmed BSP+lightmap viewer for the GX backend (no gleam/GLSL).
if(BUILD_BLAM AND BUILD_GX)
  add_subdirectory(blam/cblam-testing/gx)
  add_subdirectory(blam/gx-bsp)
endif()

# RS2 cache terrain parser (Linux only — uses fork/exec bzip2)
if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN)
  add_subdirectory(rs/terrain)
endif()


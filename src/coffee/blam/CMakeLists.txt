# CoreZ/Image are for compression + PNG/JPG, not needed on bare consoles where
# we only parse uncompressed maps + read raw (e.g. RGB565) pixels.
set(BLAM_SOURCES
  private/common/dds.cpp
  private/common/texels.cpp
  private/gx/tiling.cpp
  private/volta/blam_antr_sample.cpp
  private/volta/blam_bitm.cpp
  private/volta/blam_map.cpp
  private/volta/blam_bytecode.cpp
  private/dimeter/script_opcodes.cpp
)
set(BLAM_LIBS Core) # result/semantic/task_queue (got via Image transitively before)
if(NOT (GAMECUBE OR WII))
  list(APPEND BLAM_LIBS Image CoreZ GLTextureFormats)
  if(BUILD_BLAM_ELEGY)
    list(APPEND BLAM_SOURCES
        private/elegy/animation.cpp
        private/elegy/bitmap.cpp
        private/elegy/collision.cpp
        private/elegy/decorator.cpp
        private/elegy/geometry.cpp
        private/elegy/map.cpp
        private/elegy/physics.cpp
        private/elegy/resources.cpp
        private/elegy/sound.cpp
        private/elegy/views.cpp
    )
  endif()
endif()

coffee_library(
  TARGET Blam
  SOURCES ${BLAM_SOURCES}
  LIBRARIES ${BLAM_LIBS}
  HEADER_DIRS $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
              $<INSTALL_INTERFACE:include>
)

if(NOT (GAMECUBE OR WII))
  if(BUILD_BLAM_DIMETER)
    target_compile_definitions(Blam PUBLIC BLAM_DIMETER=1)
  endif()
  if(BUILD_BLAM_ELEGY)
    target_compile_definitions(Blam PUBLIC BLAM_ELEGY=1)
  endif()
endif()

set(BLAM_TARGETS Blam)
# Blam reads maps in the host's byte order. On a big-endian host this one reads
# them as they come; link one or the other
if(CMAKE_CXX_BYTE_ORDER STREQUAL "BIG_ENDIAN")
  coffee_library(
    TARGET BlamLittleEndian
    SOURCES ${BLAM_SOURCES}
    LIBRARIES ${BLAM_LIBS}
    HEADER_DIRS $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
                $<INSTALL_INTERFACE:include>
  )
  target_compile_definitions(BlamLittleEndian PUBLIC BLAM_LITTLE_ENDIAN_MAPS=1)
  list(APPEND BLAM_TARGETS BlamLittleEndian)
endif()

foreach(BLAM_TARGET ${BLAM_TARGETS})
  target_compile_options(${BLAM_TARGET} PUBLIC
      # We're doing some checks for the sizes of structs, so ignore the warnings...
      $<$<COMPILE_LANGUAGE:CXX>:-Wno-invalid-offsetof>
  )
endforeach()

#target_precompile_headers(Blam PUBLIC $<$<COMPILE_LANGUAGE:CXX>:blam/cblam.h>)
if(NOT (GAMECUBE OR WII))
  target_link_libraries(Blam PRIVATE GraphicsDefines)
endif()

if(BUILD_ASSET_TOOLS OR EMSCRIPTEN)
  add_subdirectory(transcode)
endif()

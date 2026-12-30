# Swaps every tag struct by its reflected members
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-std=gnu++26 -freflection" HAS_CXX_REFLECTION)
if(NOT HAS_CXX_REFLECTION)
  return()
endif()
find_package(gc-dspadpcm-encode CONFIG)
if(NOT gc-dspadpcm-encode_FOUND)
  return()
endif()

coffee_application(
  TARGET MapBigEndian
  TITLE "MapBigEndian"
  SOURCES main.cpp dsp_sounds.cpp
  LIBRARIES Core Blam GraphicsDefines
  USE_CMD
)
set_target_properties(MapBigEndian PROPERTIES CXX_STANDARD 26)
target_compile_options(MapBigEndian PRIVATE -freflection)
target_compile_definitions(MapBigEndian PRIVATE GLEAM_DUMMY)
target_link_libraries(MapBigEndian PRIVATE gc-dspadpcm-encode::dspadpcm)
# The format alone
target_include_directories(
  MapBigEndian PRIVATE ${PROJECT_SOURCE_DIR}/src/coffee/audio/gekko/include
)

option(BUILD_GX2 "Target GX2 API" OFF)

find_package(libogc CONFIG REQUIRED)

coffee_library(
  TARGET Gexxo
  SOURCES
    private/gecko.cpp
    private/gexxo_video.cpp
    private/gexxo_rhi.cpp
  LIBRARIES Core Image ComponentApp GraphicsAPI GraphicsInterface
            libogc::libogc libogc::gdbstub
  HEADER_DIRS $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
              $<INSTALL_INTERFACE:include>
)

# Hardware diagnostics: log on screen, and keep it up until the app says so
option(GEXXO_SCREEN_LOG "Show stdout on screen until gexxo::showConsole(false)" OFF)
if(GEXXO_SCREEN_LOG)
  target_compile_definitions(Gexxo PUBLIC GEXXO_SCREEN_LOG=1)
endif()

coffee_application(
  TARGET BlamGX
  TITLE "BlamGX"
  SOURCES main.cpp
  LIBRARIES Core EntComp ComponentBundleSetup BlamLittleEndian
  RESOURCES ${CMAKE_CURRENT_SOURCE_DIR}/resources
)

# GX (Gexxo) backend on Gekko for video bring-up + OSReport logging + the paged
# mmap / dvd: devoptab the map loader uses.
if(TARGET Gexxo)
  target_link_libraries(BlamGX PUBLIC Gexxo)
endif()

# Network play goes through BlamGCGateway over the broadband adapter
if(GAMECUBE)
  # "address:port" that stdout is sent to over UDP, see netlog.h
  set(BLAMGX_NETLOG "" CACHE STRING "UDP log target for BlamGX")
  if(BLAMGX_NETLOG)
    target_compile_definitions(BlamGX PRIVATE BLAMGX_NETLOG="${BLAMGX_NETLOG}")
  endif()
  find_package(libogc CONFIG REQUIRED)
  target_link_libraries(BlamGX PRIVATE libogc::bba GekkoAudio GCDolBoot)
  # Bounds of the data it keeps a copy of to relaunch, see launch.h
  target_link_options(BlamGX PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/data_bounds.ld)
  target_include_directories(BlamGX PRIVATE
      ${PROJECT_SOURCE_DIR}/tools/blam/gc-gateway/include
      # BlamGraphics' message layouts, network/network_events.h
      ${PROJECT_SOURCE_DIR}/examples/blam/cblam-testing
  )
endif()

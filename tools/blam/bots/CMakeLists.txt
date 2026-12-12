coffee_application(
  TARGET BlamBots
  TITLE "Network load bots"
  SOURCES main.cpp
  LIBRARIES Core EntComp ComponentBundleSetup Blam GraphicsDefines
)

target_compile_definitions(BlamBots PRIVATE GLEAM_DUMMY)
target_include_directories(BlamBots PRIVATE
    ${PROJECT_SOURCE_DIR}/examples/blam/cblam-testing
)
target_link_libraries(BlamBots PRIVATE
    GameNetworkingSockets::GameNetworkingSockets_s
    OpenSSL::Crypto
)
if(WIN32)
    target_link_libraries(BlamBots PRIVATE ws2_32)
endif()

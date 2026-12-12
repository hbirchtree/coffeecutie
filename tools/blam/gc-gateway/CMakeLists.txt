coffee_application(
  TARGET BlamGCGateway
  TITLE "GameCube to GNS gateway"
  SOURCES main.cpp
  LIBRARIES Core
)

target_include_directories(BlamGCGateway PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    # network/password_auth.h
    ${PROJECT_SOURCE_DIR}/examples/blam/cblam-testing
)
target_link_libraries(BlamGCGateway PRIVATE
    GameNetworkingSockets::GameNetworkingSockets_s
    OpenSSL::Crypto
)
if(WIN32)
    target_link_libraries(BlamGCGateway PRIVATE ws2_32)
endif()

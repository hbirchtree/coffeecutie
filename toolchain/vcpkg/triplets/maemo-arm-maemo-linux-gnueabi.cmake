set(VCPKG_TARGET_ARCHITECTURE arm)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

set(VCPKG_CMAKE_SYSTEM_NAME Linux)

if(PORT STREQUAL "openal-soft")
  set(VCPKG_LIBRARY_LINKAGE dynamic)
endif()
# Static ports end up in shared ones, such as fmt in OpenAL
set(VCPKG_CMAKE_CONFIGURE_OPTIONS -DCMAKE_POSITION_INDEPENDENT_CODE=ON)

set(VCPKG_DEP_INFO_OVERRIDE_VARS linux;arm;armv7;maemo)
set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE ${CMAKE_CURRENT_LIST_DIR}/../../cmake/Toolchains/arm-maemo-linux-gnueabi.toolchain.cmake)

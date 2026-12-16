set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

if(PORT STREQUAL "openal-soft")
  set(VCPKG_LIBRARY_LINKAGE dynamic)
endif()
if(PORT STREQUAL "pipewire")
  set(VCPKG_MESON_NATIVE_FILE_RELEASE ${CMAKE_CURRENT_LIST_DIR}/meson/pipewire-buildroot.txt)
  set(VCPKG_MESON_NATIVE_FILE_DEBUG ${CMAKE_CURRENT_LIST_DIR}/meson/pipewire-buildroot.txt)
endif()
# Chainloaded toolchain skips vcpkg's -fPIC; static deps end up in shared ports
set(VCPKG_CMAKE_CONFIGURE_OPTIONS
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON
  -DCMAKE_CXX_SCAN_FOR_MODULES=OFF
)
# glib's libffi ends up in pipewire's modules
if(PORT STREQUAL "libffi")
  set(VCPKG_MAKE_CONFIGURE_OPTIONS --with-pic)
endif()

set(VCPKG_CMAKE_SYSTEM_NAME Linux)

set(TOOLCHAIN_PREFIX x86_64-unknown-linux-gnu)
set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE ${CMAKE_CURRENT_LIST_DIR}/../../cmake/Toolchains/x86_64v3-buildroot-linux-gnu.toolchain.cmake)

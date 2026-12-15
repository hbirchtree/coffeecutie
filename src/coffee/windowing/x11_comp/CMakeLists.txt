find_package(X11 REQUIRED)

coffee_library(
  TARGET X11Component
  SOURCES private/x11_comp.cpp
  LIBRARIES ComponentApp ${X11_X11_LIB}
  HEADER_DIRS $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
              $<INSTALL_INTERFACE:include>
)

if(MAEMO)
  # Keeps the display on, through Maemo's mode control daemon
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(DBUS REQUIRED dbus-1)
  target_include_directories(X11Component PRIVATE ${DBUS_INCLUDE_DIRS})
  target_link_libraries(X11Component PRIVATE dbus-1)
endif()

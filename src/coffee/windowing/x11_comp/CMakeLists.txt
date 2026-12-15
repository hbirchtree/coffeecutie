find_package(X11 REQUIRED)

coffee_library(
  TARGET X11Component
  SOURCES private/x11_comp.cpp
  LIBRARIES ComponentApp ${X11_X11_LIB}
  HEADER_DIRS $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
              $<INSTALL_INTERFACE:include>
)

find_package(libogc CONFIG REQUIRED)
find_package(libansnd CONFIG REQUIRED)

coffee_library(
  TARGET GekkoAudio
  SOURCES private/mixer.cpp
  LIBRARIES Core libansnd::ansnd libogc::libogc
  HEADER_DIRS $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

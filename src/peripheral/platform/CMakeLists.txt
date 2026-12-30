option(BUILD_WITH_WARNINGS OFF "Build with copious warnings")
option(BUILD_WITH_WERROR OFF "Build with warnings as errors")

coffee_library(
  TARGET PeripheralPlatform
  LIBRARIES PeripheralLib PeripheralFormat
  SOURCES private/shared_func.cpp
          private/url.cpp
          #
          # This one is pretty important, let's keep it here
          #
          private/profiling.cpp
  HEADER_DIRS $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
              $<INSTALL_INTERFACE:include>
)

# libstdc++ keeps std::stacktrace in a separate library:
# stdc++exp since GCC 14, stdc++_libbacktrace before that
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
   AND NOT WIN32
   AND NOT GAMECUBE
   AND NOT WII
)
  include(CheckCXXSourceCompiles)
  foreach(STACKTRACE_LIB stdc++exp stdc++_libbacktrace)
    string(MAKE_C_IDENTIFIER "HAVE_STD_STACKTRACE_${STACKTRACE_LIB}" STACKTRACE_VAR)
    set(CMAKE_REQUIRED_LIBRARIES ${STACKTRACE_LIB})
    check_cxx_source_compiles(
      "#include <stacktrace>
      int main() { return std::stacktrace::current().empty(); }"
      ${STACKTRACE_VAR}
    )
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(${STACKTRACE_VAR})
      target_link_libraries(PeripheralPlatform PUBLIC ${STACKTRACE_LIB})
      target_compile_definitions(
        PeripheralPlatform PUBLIC -DCOFFEE_STD_STACKTRACE=1
      )
      break()
    endif()
  endforeach()
endif()

if((
        CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR
        CMAKE_CXX_COMPILER_ID STREQUAL "GNU") AND
    BUILD_WITH_WARNINGS
)
  target_compile_options(
    PeripheralPlatform
    PUBLIC -Wall
           # -Wpedantic
           -Wextra
           -Winit-self
           -Wreturn-type
           -Wpointer-arith
           -Wexpansion-to-defined
           # Misfires on code that is ifdef'd
           -Wno-misleading-indentation
           $<$<COMPILE_LANGUAGE:CXX>:-Wno-invalid-offsetof>
  )
  if(BUILD_WITH_WERROR)
    target_compile_definitions(
      PeripheralPlatform
      PUBLIC -Werror

    )
  endif()
endif()

#
# Android, there's a lot of weird stuff here because NativeActivity sucks
# Generally should not be touched
#
if(ANDROID)
  set(ANDROID_SOURCES_DIR "${ANDROID_NDK}/sources/android")

  target_sources(
    PeripheralPlatform PRIVATE android/sysinfo.cpp android/jnipp.cpp
                               android/JNIHelper.cpp
  )

  target_compile_definitions(
    PeripheralPlatform PUBLIC -DANDROID_API_LEVEL=${ANDROID_NATIVE_API_LEVEL}
  )

  target_compile_options(
    PeripheralPlatform
    PUBLIC # This flag gives a lot of false positives for aligned accesses
           -Wno-address-of-packed-member
  )

  target_include_directories(
    PeripheralPlatform
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/android/include>
           $<BUILD_INTERFACE:${ANDROID_SOURCES_DIR}/native_app_glue>
  )
  header_install(
    PeripheralPlatform
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/android/include/coffee/jni>
    coffee
  )
endif()

#
# Apple iOS/OS X-specific code
#
if(APPLE)
  target_sources(
    PeripheralPlatform
    PRIVATE #
            # System information queries
            #
            osx/sysinfo.mm
  )
  if(IOS)
    target_link_libraries(PeripheralPlatform PRIVATE "-framework UIKit")
  else()
    target_link_libraries(
      PeripheralPlatform PRIVATE "-framework AppKit" "-framework Foundation"
    )
  endif()
endif()

#
# Portable POSIX code
#
if((${CMAKE_SYSTEM_NAME} STREQUAL "Linux"
    OR APPLE
    OR ANDROID)
)
  if(APPLE)
    target_compile_definitions(PeripheralPlatform PUBLIC -D_GNU_SOURCE)
  endif()

  find_package(Unwind QUIET)
  if(LIBUNWIND_FOUND AND NOT BEAGLE)
    target_compile_definitions(
      PeripheralPlatform PUBLIC -DLIBUNWIND_ENABLED=1
                                -DCOFFEE_UNWIND_STACKTRACE=1
    )
    target_link_libraries(
      PeripheralPlatform PUBLIC $<BUILD_INTERFACE:${LIBUNWIND_LIBRARIES}>
    )
    target_include_directories(
      PeripheralPlatform PUBLIC $<BUILD_INTERFACE:${LIBUNWIND_INCLUDE_DIR}>
    )
  endif()
endif()

#
# Linux/Android shared code
#
if((${CMAKE_SYSTEM_NAME} STREQUAL Linux OR ANDROID) AND NOT (MINGW OR WIN32))
  target_sources(
    PeripheralPlatform
    PRIVATE
      linux/sysinfo.cpp
  )
endif()

#
# Emscripten-specific code
#
if(EMSCRIPTEN)
    target_sources(
          PeripheralPlatform
          PRIVATE
            # Like POSIX, but limited
            emscripten/emscripten_async.cpp
            emscripten/sysinfo.cpp
          )
endif()

#
# Windows Win32/UWP-specific code
#
if(WIN32 OR MINGW)
  target_sources(
    PeripheralPlatform
    PRIVATE
            win32/fsio.cpp
            win32/mmio.cpp
            win32/sysinfo_ex.cpp
            win32/wmi_win32.cpp
  )
  find_library(HASH_LIBRARY_LIB hash-library)
  target_link_libraries(PeripheralPlatform PUBLIC ${HASH_LIBRARY_LIB})
endif()

#
# Gamecube/Wii-specific code
#
if(GAMECUBE OR WII)
  target_sources(
    PeripheralPlatform
    PRIVATE # platforms/posix/environment.cpp platforms/posix/file.cpp
            # platforms/posix/stacktrace.cpp
      gekko/atomic64.cpp
      gekko/boot.cpp
  )
  find_package(libogc CONFIG REQUIRED)
  find_package(libfat CONFIG REQUIRED)
  # boot mounts the SD card
  target_link_libraries(PeripheralPlatform PRIVATE libfat::libfat)
  if(GAMECUBE)
    target_link_libraries(
      PeripheralPlatform
      PRIVATE
        libogc::gdbstub
    )
  endif()

  # Max files the demand-paged mmap window can map at once (paged_mmap.h).
  set(GEKKO_MMAP_MAX_REGIONS "8"
      CACHE STRING "Max concurrent gekko paged_mmap regions")
  # 4 KB pages of them it keeps in memory
  set(GEKKO_MMAP_POOL_PAGES "64"
      CACHE STRING "Pages the gekko paged_mmap keeps in memory")
  target_compile_definitions(
    PeripheralPlatform
    PUBLIC GEKKO_MMAP_MAX_REGIONS=${GEKKO_MMAP_MAX_REGIONS}
           GEKKO_MMAP_POOL_PAGES=${GEKKO_MMAP_POOL_PAGES}
  )
endif()

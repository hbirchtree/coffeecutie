include(AndroidApkBuild)
include(LinuxAppImageBuild)
include(LinuxFlatpakBuild)
include(LinuxRWImageBuild)
include(MacAppBuild)
include(WindowsImageBuild)
include(EmscriptenBuild)
include(GamecubeBuild)
include(ResourcePackaging)

macro(SET_DEFAULT VAR_NAME)
  if(NOT DEFINED ${VAR_NAME})
    set(${VAR_NAME} ${ARGN})
  endif()
endmacro()

function(COFFEE_APPLICATION)
  set(oneOpts
      TARGET
      # Aesthetic details
      TITLE
      COMPANY
      VERSION_CODE
      INFO_STRING
      COPYRIGHT
      # Package name generation PACKAGE_PREFIX is prepended to target name
      PACKAGE_PREFIX
      # Defines entire package name
      PACKAGE_NAME
      ICON_ASSET
      # Emscripten only: override the default --shell-file
      SHELL
  )
  set(multiOpts
      # Application permissions, translated per platform
      PERMISSIONS
      # Linking data
      SOURCES
      LIBRARIES
      # For shared libraries
      BUNDLE_LIBRARIES
      # Just resources used by the program Specified as the root of a resource
      # directory
      RESOURCES
      # For required programs
      BUNDLE_BINARIES
      # For licenses, will be merged into binary
      BUNDLE_LICENSES
      # Protocol schemes to register the application with
      SCHEMES
  )
  set(switches # Indicates building a console application. Mostly used on OSX to
      # disable building as .app. Will output plain binary on OSX.
      USE_CMD
  )

  cmake_parse_arguments(APP "${switches}" "${oneOpts}" "${multiOpts}" ${ARGN})

  set_default(APP_PACKAGE_PREFIX "dev.speen")
  set_default(APP_COMPANY "Birchtrees")
  set_default(APP_VERSION_CODE "1")
  set_default(APP_INFO_STRING "This is a Coffee application")
  set_default(APP_COPYRIGHT "MIT licensed code")
  set_default(APP_TITLE "Coffee Application")
  set_default(
    APP_PERMISSIONS OPENGL AUDIO ENVIRONMENT_SENSORS NETWORK_CONNECT JOYSTICK
  )
  set_default(
    APP_ICON_ASSET "${COFFEE_DESKTOP_DIRECTORY}/common/icon_squircle.svg")

  # These define and create LICENSE_FILE and APPLICATION_INFO_FILE
  coffee_gen_licenseinfo("${APP_TARGET}" "${APP_BUNDLE_LICENSES}")
  coffee_gen_applicationinfo(
    "${APP_TARGET}" "${APP_TITLE}" "${APP_COMPANY}" "${APP_VERSION_CODE}"
  )

  set(SOURCES_MOD "${APPLICATION_INFO_FILE};${LICENSE_FILE};${APP_SOURCES}")

  set(ICON_ASSET "${APP_ICON_ASSET}")

  if(ANDROID OR
      EMSCRIPTEN OR
      ${CMAKE_SYSTEM_NAME} STREQUAL "Linux" OR
      ${CMAKE_SYSTEM_NAME} MATCHES "(MinGW|Windows)")
    set(RESOLVED_BUNDLE_LIBRARIES)
    foreach(LIB ${APP_BUNDLE_LIBRARIES})
      if(EXISTS ${LIB})
        list(APPEND RESOLVED_BUNDLE_LIBRARIES ${LIB})
      elseif(TARGET ${LIB})
        get_target_property(LIB_TYPE ${LIB} TYPE)
        if(${LIB_TYPE} STREQUAL "SHARED_LIBRARY")
          if(${CMAKE_SYSTEM_NAME} MATCHES "(MinGW|Windows)")
            # The DLL; the import library is TARGET_LINKER_FILE
            list(APPEND RESOLVED_BUNDLE_LIBRARIES "$<TARGET_FILE:${LIB}>")
          else()
            list(APPEND RESOLVED_BUNDLE_LIBRARIES "$<TARGET_SONAME_FILE:${LIB}>")
          endif()
        endif()
      endif()
    endforeach()
    set(APP_BUNDLE_LIBRARIES ${RESOLVED_BUNDLE_LIBRARIES})
  endif()

  if(ANDROID)
    # Highest compileSdk the Android Gradle plugin (9.5) supports; NDKs may know newer
    set(ANDROID_APK_MAX_TARGET 37)
    set(_apk_target ${NDK_MAX_PLATFORM_LEVEL})
    if(_apk_target GREATER ANDROID_APK_MAX_TARGET)
      set(_apk_target ${ANDROID_APK_MAX_TARGET})
    endif()
    androidapk_package(
      TARGET "${APP_TARGET}"
      TITLE "${APP_TITLE}"
      DOM_NAME "${APP_PACKAGE_PREFIX}"
      VERSION_CODE "${APP_VERSION_CODE}"
      COPYRIGHT "${APP_COPYRIGHT}"
      COMPANY "${APP_COMPANY}"
      SOURCES ${SOURCES_MOD}
      RESOURCES ${APP_RESOURCES}
      BUNDLE_LIBRARIES ${APP_BUNDLE_LIBRARIES}
      SCHEMES ${APP_SCHEMES}
      APK_TARGET ${_apk_target}
      APK_MIN_TARGET ${ANDROID_NATIVE_API_LEVEL}
      ICON_ASSET "${ICON_ASSET}"
    )
  elseif(WIN32 OR MINGW)
    winpe_package(
      ${APP_TARGET}
      "${APP_PACKAGE_PREFIX}"
      "${APP_TITLE}"
      "${APP_VERSION_CODE}"
      "${APP_COPYRIGHT}"
      "${APP_COMPANY}"
      "${APP_INFO_STRING}"
      "${SOURCES_MOD}"
      "${APP_RESOURCES}"
      "${ICON_ASSET}"
      "${APP_BUNDLE_LIBRARIES}"
    )
  elseif(APPLE AND NOT APP_USE_CMD)
    macapp_package(
      "${APP_TARGET}"
      "${APP_TITLE}"
      "${APP_VERSION_CODE}"
      "${APP_COPYRIGHT}"
      "${APP_COMPANY}"
      "${APP_INFO_STRING}"
      "${SOURCES_MOD}"
      "${APP_RESOURCES}"
      "${APP_BUNDLE_LIBRARIES}"
      "${ICON_ASSET}"
    )
  elseif(EMSCRIPTEN)
    emscripten_package(
      TARGET ${APP_TARGET}
      SOURCES ${SOURCES_MOD}
      RESOURCES ${APP_RESOURCES}
      ICON ${ICON_ASSET}
      SHELL ${APP_SHELL}
      BUNDLE_MODULES ${APP_BUNDLE_LIBRARIES}
    )
  elseif(${CMAKE_SYSTEM_NAME} STREQUAL "Linux")
    add_executable(${APP_TARGET} ${SOURCES_MOD})
    if(DWP_TOOL AND CMAKE_BUILD_TYPE MATCHES "Deb")
      # Reference: https://www.tweag.io/blog/2023-11-23-debug-fission/
      add_custom_command(
        TARGET ${APP_TARGET}
        POST_BUILD
        COMMAND ${DWP_TOOL}
          --exec $<TARGET_FILE:${APP_TARGET}>
          -o $<TARGET_FILE:${APP_TARGET}>.dwp
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        VERBATIM
      )
    endif()

    # We still install a basic binary executable
    install(FILES "$<TARGET_FILE:${APP_TARGET}>"
            DESTINATION "bin/${CMAKE_LIBRARY_ARCHITECTURE}"
    )

    # TODO: Add use of Path key to desktop file

    file(
      WRITE "${CMAKE_CURRENT_BINARY_DIR}/${APP_TARGET}.desktop"
      "[Desktop Entry]
Version=1.0
Type=Application
Name=${APP_TITLE}
Comment=${APP_TITLE}
Icon=coffee-${APP_TARGET}
Categories=Game;
Terminal=false
Exec=${APP_TARGET} %u
StartupNotify=true
StartupWMClass=${APP_TARGET}
"
    )
    set(XDG_SCHEMES)
    foreach(SCHEME ${APP_SCHEMES})
      set(XDG_SCHEMES "x-scheme-handler/${SCHEME}\;${XDG_SCHEMES}")
    endforeach()
    if(NOT "${XDG_SCHEMES}" STREQUAL "")
      file(APPEND "${CMAKE_CURRENT_BINARY_DIR}/${APP_TARGET}.desktop"
           "MimeType=${XDG_SCHEMES}\n"
      )
    endif()
    if(GENERATE_APPIMAGE)
      appimage_package(
        TARGET ${APP_TARGET}
        TITLE "${APP_TITLE}"
        RESOURCES "${APP_RESOURCES}" ""
        BUNDLE_LIBRARIES "${APP_BUNDLE_LIBRARIES}"
        SCHEMES ${APP_SCHEMES}
        ICON_ASSET "${ICON_ASSET}"
      )
    endif()
    if(GENERATE_APPDIR AND NOT GENERATE_APPIMAGE)
      appimage_package(
        TARGET ${APP_TARGET}
        TITLE "${APP_TITLE}"
        RESOURCES "${APP_RESOURCES}" ""
        BUNDLE_LIBRARIES "${APP_BUNDLE_LIBRARIES}"
        SCHEMES ${APP_SCHEMES}
        ICON_ASSET "${ICON_ASSET}"
        APPDIR_ONLY
      )
    endif()
    if(GENERATE_FLATPAK)
      flatpak_package(
        TARGET ${APP_TARGET}
        TITLE "${APP_TITLE}"
        DOM_NAME "${APP_PACKAGE_PREFIX}"
        VERSION_CODE "${APP_VERSION_CODE}"
        COPYRIGHT "${APP_COPYRIGHT}"
        COMPANY "${APP_COMPANY}"
        RESOURCES ${APP_RESOURCES}
        BUNDLE_LIBRARIES ${APP_BUNDLE_LIBRARIES}
        SCHEMES ${APP_SCHEMES}
        ICON_ASSET "${ICON_ASSET}"
      )
    endif()
    if(GENERATE_RWIMAGE)
      rwimage_package(
        TARGET
        "${APP_TARGET}"
        RESOURCES
        "${APP_RESOURCES}"
        ICON
        "${ICON_ASSET}"
        BUNDLE_LIBRARIES
        "${APP_BUNDLE_LIBRARIES}"
      )
    endif()
  elseif(GAMECUBE OR WII)
    gamecube_package(
      TARGET "${APP_TARGET}"
      SOURCES ${SOURCES_MOD}
      RESOURCES ${APP_RESOURCES}
    )
  else()
    add_executable(${APP_TARGET} ${SOURCES_MOD})
    install(TARGETS ${APP_TARGET}
            DESTINATION "bin/${CMAKE_LIBRARY_ARCHITECTURE}"
    )
  endif()

  set_target_properties(
    ${APP_TARGET}
    PROPERTIES APP_TITLE "${APP_TITLE}"
               APP_INFO_STRING "${APP_INFO_STRING}"
               APP_COPYRIGHT "${APP_COPYRIGHT}"
               APP_COMPANY "${APP_COMPANY}"
               APP_VERSION_INT "${APP_VERSION_CODE}"
               APP_VERSION_STR "${COFFEE_BUILD_STRING}"
               ICON_SOURCE "${ICON_ASSET}"
               PKG_NAME "${APP_PACKAGE_PREFIX}.${APP_TARGET}"
                # Currently only used by Android
                # On Android, the icon asset will be rasterized
                # This avoid the painful BS of the vector-drawables
               IS_GAME "true"
               APP_COLOR "#E91E63"
               APP_PRIMARY_COLOR "#1576DD" # Affect dynamic icon background
               APP_SECONDARY_COLOR "#6007C6"
               # Affects grid on dynamic icon
               # Builds a layering effect
               # Set to #00000000 to disable
               APP_GRID_COLOR "#11FFFFFF"
  )

  target_compile_definitions(
    ${APP_TARGET} PRIVATE -DCOFFEE_COMPONENT_NAME="${APP_TARGET}"
                          -DCOFFEE_COMPILE_APPLICATION=1
  )

  set(CORE_APP_LIB Coffee::CoreApplication)
  if("${PROJECT_NAME}" STREQUAL "Coffee")
    set(CORE_APP_LIB CoreApplication)
  endif()

  target_link_libraries(${APP_TARGET} PUBLIC ${APP_LIBRARIES} ${CORE_APP_LIB})
endfunction()

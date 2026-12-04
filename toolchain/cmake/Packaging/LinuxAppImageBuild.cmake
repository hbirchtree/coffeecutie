if("${CMAKE_SYSTEM_NAME}" STREQUAL "Linux")
  set(APPIMAGE_CONFIG_DIR "${COFFEE_DESKTOP_DIRECTORY}/linux/appimage")

  find_program(MKSQUASH_PROGRAM mksquashfs)
  set(APPIMAGE_APPRUN_PROGRAM CACHE FILEPATH "AppImage AppRun executable")
  set(APPIMAGE_RUNTIME_BINARY
      CACHE FILEPATH "AppImage runtime to be embedded into the AppImage"
  )

  set(APPIMAGE_EXTRA_LIBRARIES CACHE STRING "")

  set(APPIMAGE_WORKING_DIRECTORY
      "${COFFEE_DEPLOY_DIRECTORY}/linux-appimage"
      CACHE PATH "Where to put the AppDir items"
  )
  set(APPIMAGE_OUTPUT_DIRECTORY
      "${COFFEE_PACKAGE_DIRECTORY}/linux-appimage"
      CACHE PATH "AppImage output directory"
  )
  set(APPIMAGE_FOLLOW_STANDARD
      OFF
      CACHE BOOL "Whether generator should follow the spec"
  )

  set(APPIMAGE_DEFAULT_ICON_FILE
      "${COFFEE_DESKTOP_DIRECTORY}/icon.svg"
      CACHE FILEPATH "Default icon for AppImages"
  )
endif()

function(
  APPIMAGE_PACKAGE
  # TARGET
  # LIBRARIES
  # LIBRARY_FILES
  # ICON_ASSET
)
  set(FLAG_OPTS
      APPDIR_ONLY
  )
  set(ONE_OPTS
      TARGET
      TITLE
      ICON_ASSET
  )
  set(MULTI_OPTS RESOURCES LIBRARIES BUNDLE_LIBRARIES SCHEMES)
  cmake_parse_arguments(
    APPIMAGE
    "${FLAG_OPTS}"
    "${ONE_OPTS}"
    "${MULTI_OPTS}"
    ${ARGN}
  )

  string(TOLOWER "${APPIMAGE_TITLE}" APPIMAGE_INTERNALNAME)
  string(MAKE_C_IDENTIFIER "${APPIMAGE_INTERNALNAME}" APPIMAGE_INTERNALNAME)

  if(NOT EXISTS "${APPIMAGE_RUNTIME_BINARY}" AND NOT APPIMAGE_APPDIR_ONLY)
    find_program(RUNTIME_BIN_TMP runtime)
    if(NOT EXISTS "${RUNTIME_BIN_TMP}")
      message(STATUS "No runtime binary for AppImage")
      return()
    else()
      set(APPIMAGE_RUNTIME_BINARY
          "${RUNTIME_BIN_TMP}"
          CACHE PATH "" FORCE
      )
    endif()
  endif()

  # Some prerequisites TITLE here is used as the name of the final AppImage as
  # well as the desktop entry's name
  set(APPIMAGE_INTERNALNAME "${APPIMAGE_INTERNALNAME}")
  # Populated by arguments
  set(APPIMAGE_LIBRARIES ${APPIMAGE_LIBRARIES})
  set(APPIMAGE_RESOURCES ${APPIMAGE_RESOURCES})

  # Icon file to be used for the AppImage, only one in this case, preferrably
  # SVG
  # We define a way to reference this icon based on where it is located
  set(APPIMAGE_ICON_REF "${APPIMAGE_INTERNALNAME}.svg")

  # This helps the window manager to recognize the program even if it has no
  # embedded or loaded icon
  set(APPIMAGE_EXEC_WM ${APPIMAGE_TARGET})

  # Sets the launch variable in .desktop entry
  set(APPIMAGE_EXEC ${APPIMAGE_TARGET})

  # What opens its links: the desktop entry's extra lines, and their argument
  set(APPIMAGE_SCHEME_LINES)
  if(APPIMAGE_SCHEMES)
    list(TRANSFORM APPIMAGE_SCHEMES PREPEND "x-scheme-handler/" OUTPUT_VARIABLE APPIMAGE_MIMES)
    list(JOIN APPIMAGE_MIMES "\;" APPIMAGE_MIMES)
    set(APPIMAGE_SCHEME_LINES "MimeType=${APPIMAGE_MIMES}\;")
    set(APPIMAGE_EXEC_ARGS " %u")
  endif()

  # This directory is used for temporary files, might get messy
  set(APPIMAGE_CACHE_DIR
      "${APPIMAGE_WORKING_DIRECTORY}/${APPIMAGE_INTERNALNAME}_cache"
  )
  # Where the AppDir is generated
  set(APPIMAGE_INTERMEDIATE_DIR
      "${APPIMAGE_WORKING_DIRECTORY}/${APPIMAGE_INTERNALNAME}.AppDir"
  )
  set(APPIMAGE_INTERMEDIATE_SQUASH
      "${APPIMAGE_WORKING_DIRECTORY}/${APPIMAGE_INTERNALNAME}.squashfs"
  )

  set(APPIMAGE_ICON_TARGET "${APPIMAGE_INTERMEDIATE_DIR}/${APPIMAGE_ICON_REF}")

  if(NOT APPIMAGE_FOLLOW_STANDARD)
    set(APPIMAGE_BINARY_DIR "${APPIMAGE_INTERMEDIATE_DIR}")
    set(APPIMAGE_ASSET_DIR "${APPIMAGE_INTERMEDIATE_DIR}/assets")
    set(APPIMAGE_LIBRARY_DIR "${APPIMAGE_INTERMEDIATE_DIR}/lib")
  else()
    set(APPIMAGE_BINARY_DIR "${APPIMAGE_INTERMEDIATE_DIR}/usr/bin")
    set(APPIMAGE_ASSET_DIR "${APPIMAGE_INTERMEDIATE_DIR}/usr/share")
    set(APPIMAGE_LIBRARY_DIR "${APPIMAGE_INTERMEDIATE_DIR}/usr/lib")
  endif()
  set(APPIMAGE_FINAL_NAME
      "${APPIMAGE_OUTPUT_DIRECTORY}/${APPIMAGE_TITLE}.AppImage"
  )

  add_custom_target(${APPIMAGE_TARGET}.AppDir ALL DEPENDS ${APPIMAGE_TARGET})
  add_custom_target(${APPIMAGE_TARGET}.AppImage ALL DEPENDS ${APPIMAGE_TARGET}.AppDir)

  add_custom_command(
    TARGET ${APPIMAGE_TARGET}.AppDir
    PRE_BUILD
    # Remove the previous AppImage file to avoid confusion when generating a new
    # one
    COMMAND ${CMAKE_COMMAND} -E remove "${APPIMAGE_FINAL_NAME}"
    # Create some necessary directory structure in AppDir
    COMMAND ${CMAKE_COMMAND} -E make_directory "${APPIMAGE_OUTPUT_DIRECTORY}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${APPIMAGE_BINARY_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${APPIMAGE_CACHE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${APPIMAGE_LIBRARY_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${APPIMAGE_ASSET_DIR}"
  )

  # Copy and configure some data for the AppDir
  configure_file("${APPIMAGE_ICON_ASSET}" "${APPIMAGE_ICON_TARGET}" COPYONLY)
  configure_file(
    "${APPIMAGE_ICON_ASSET}" "${APPIMAGE_INTERMEDIATE_DIR}/.DirIcon" COPYONLY
  )
  configure_file(
    "${APPIMAGE_CONFIG_DIR}/set_icon.py"
    "${APPIMAGE_INTERMEDIATE_DIR}/set_icon.py" COPYONLY
  )
  configure_file(
    "${APPIMAGE_CONFIG_DIR}/application.desktop.in"
    "${APPIMAGE_INTERMEDIATE_DIR}/${APPIMAGE_INTERNALNAME}.desktop" @ONLY
  )
  if(NOT APPIMAGE_FOLLOW_STANDARD)
    file(
      COPY "${APPIMAGE_CONFIG_DIR}/startup.sh.in"
      DESTINATION "${APPIMAGE_CACHE_DIR}"
      FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
    )
    configure_file(
      "${APPIMAGE_CACHE_DIR}/startup.sh.in"
      "${APPIMAGE_INTERMEDIATE_DIR}/AppRun" @ONLY
    )
  else()
    configure_file(
      "${APPIMAGE_APPRUN_PROGRAM}" "${APPIMAGE_INTERMEDIATE_DIR}/AppRun"
      COPYONLY
    )
  endif()

  # Copy resources into AppDir
  foreach(RESC ${APPIMAGE_RESOURCES})
    add_custom_command(
      TARGET ${APPIMAGE_TARGET}.AppDir
      PRE_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory "${RESC}"
              "${APPIMAGE_ASSET_DIR}"
    )
  endforeach()

  # Copy bundled libraries into AppDir
  foreach(LIB ${APPIMAGE_BUNDLE_LIBRARIES} ${APPIMAGE_EXTRA_LIBRARIES})
    if(NOT EXISTS ${LIB} AND NOT "${LIB}" MATCHES "\\$<")
      continue()
    endif()
    add_custom_command(
      TARGET ${APPIMAGE_TARGET}.AppDir

      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy "${LIB}" "${APPIMAGE_LIBRARY_DIR}"
    )
  endforeach()

  # If we are building CrashRecovery, include it
  if(TARGET CrashRecovery)
    add_dependencies(${APPIMAGE_TARGET}.AppImage CrashRecovery)
    add_custom_command(
      TARGET ${APPIMAGE_TARGET}.AppDir
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:CrashRecovery>"
              "${APPIMAGE_BINARY_DIR}"
    )
  endif()

  foreach(LIB ${LIBRARIES})
    add_custom_command(
      TARGET ${APPIMAGE_TARGET}.AppDir
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${LIB}>"
              "${APPIMAGE_LIBRARY_DIR}"
    )
  endforeach()

  if("${CMAKE_BUILD_TYPE}" STREQUAL "Release"
     AND (NOT "${LIBRARIES}" STREQUAL ""
        OR NOT "${APPIMAGE_BUNDLE_LIBRARIES}" STREQUAL "")
  )
    add_custom_command(
      TARGET ${APPIMAGE_TARGET}.AppDir
      POST_BUILD
      COMMAND bash -c '${CMAKE_STRIP} `find ${APPIMAGE_LIBRARY_DIR} -type f`'
    )
  endif()

  # Copy the binary to AppDir
  add_custom_command(
    TARGET ${APPIMAGE_TARGET}.AppDir
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${APPIMAGE_TARGET}>"
            "${APPIMAGE_BINARY_DIR}"
  )

  if(APPIMAGE_APPDIR_ONLY OR GENERATE_APPDIR)
    install(
      DIRECTORY "${APPIMAGE_INTERMEDIATE_DIR}"
      DESTINATION "${CMAKE_PACKAGED_OUTPUT_PREFIX}/linux-appdir"
    )
    if(APPIMAGE_APPDIR_ONLY)
      return()
    endif()
  endif()

  if("${CMAKE_BUILD_TYPE}" STREQUAL "Release")
    add_custom_command(
      TARGET ${APPIMAGE_TARGET}.AppDir
      POST_BUILD
      COMMAND ${CMAKE_STRIP} "${APPIMAGE_BINARY_DIR}/${APPIMAGE_TARGET}"
              "${APPIMAGE_BINARY_DIR}/CrashRecovery"
    )
  endif()

  if(GENERATE_APPIMAGE)
    # Do the actual packaging
    add_custom_command(
      TARGET ${APPIMAGE_TARGET}.AppImage
      POST_BUILD USES_TERMINAL
      # First create squashfs
      COMMAND "${MKSQUASH_PROGRAM}" "${APPIMAGE_INTERMEDIATE_DIR}"
              "${APPIMAGE_INTERMEDIATE_SQUASH}" -root-owned -noappend -comp zstd
              -processors 1
      # Concatenate AppImage runtime with image
      COMMAND cat "${APPIMAGE_RUNTIME_BINARY}" >> "${APPIMAGE_FINAL_NAME}"
      COMMAND cat "${APPIMAGE_INTERMEDIATE_SQUASH}" >> "${APPIMAGE_FINAL_NAME}"
      # Make image executable
      COMMAND chmod +x "${APPIMAGE_FINAL_NAME}"
    )

    install(
      FILES "${APPIMAGE_FINAL_NAME}"
      DESTINATION "${CMAKE_PACKAGED_OUTPUT_PREFIX}/linux-appimage"
      PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
    )
  endif()
endfunction()

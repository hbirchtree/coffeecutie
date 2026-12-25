# List of libraries provided by toolchain that will need to be copied to the bin/ dir
# Should include libgcc, libwinpthread and libstdc++
set(WINDOWS_EXTRA_LIBRARIES CACHE STRING "")

macro(
  WINPE_PACKAGE
  TARGET
  DOM_NAME
  TITLE
  VERSION_CODE
  COPYRIGHT
  COMPANY
  INFO_STRING
  SOURCES
  RESOURCES
  ICON_ASSET
  BUNDLE_LIBS
)
  set(WINDOWS_DIST_COMPANY "${COMPANY}")

  set(WINDOWS_PACKAGE_NAME "${DOM_NAME}.${TARGET}")
  set(WINDOWS_PACKAGE_VERSION "${VERSION_CODE}.0.0.0")

  set(WINDOWS_APP_TITLE "${TITLE}")
  set(WINDOWS_APP_DESCRIPTION "${INFO_STRING}")
  set(WINDOWS_APP_INTERNALNAME "${TARGET}")
  set(WINDOWS_APP_EXECNAME "${TARGET}.exe")

  set(WINDOWS_APP_FILEVER "${VERSION_CODE}, 0, 0, 0")
  set(WINDOWS_APP_VERSION "${VERSION_CODE}, 0, 0, 0")

  set(WINDOWS_APP_COMPANY "${WINDOWS_DIST_COMPANY}")
  set(WINDOWS_APP_COPYRIGHT "${COPYRIGHT}")

  # We describe resources in a .rc file for in-memory access
  set(RESOURCE_DESCRIPTOR ${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_custom_data.rc)
  set(RESOURCE_HEADER ${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_custom_data.c)

  set(LINESHIFT "\r\n")

  # Clear resource descriptor to avoid dupes
  file(WRITE "${RESOURCE_DESCRIPTOR}" "")
  # Clear resource header
  file(WRITE "${RESOURCE_HEADER}" "")

  file(WRITE "${RESOURCE_DESCRIPTOR}"
       "// Automatically generated resource file by Coffee ${LINESHIFT}"
  )

  set(RESOURCES ${RESOURCES};${COFFEE_DESKTOP_DIRECTORY}/windows)
  set(HAS_EXTRA_RESOURCES FALSE)

  foreach(durr ${RESOURCES})
    file(GLOB_RECURSE TMP ${durr}/*)
    foreach(file_full ${TMP})
      # First, get a relative filename This is used to describe structure
      file(RELATIVE_PATH file_dir ${durr} ${file_full})
      get_filename_component(file_dir "${file_dir}" DIRECTORY)
      get_filename_component(file_name "${file_full}" NAME)
      # We get a lower-case version to compare with other filenames
      string(TOLOWER "${file_name}" file_name_lower)

      if("${file_name_lower}" STREQUAL "thumbs.db")
        continue()
      endif()
      # On Win32, package it into the .exe file
      # If there is a directory path, append a "_" for it to be correct This
      # is disgusting.
      if(file_dir)
        set(file_dir "${file_dir}/")
      endif()
      # Set virtual filename
      set(virt_fname "${file_dir}${file_name}")
      string(SHA256 RESC_HASH ${virt_fname})
      # Insert the file with directory path and filename into the .rc file
      file(APPEND "${RESOURCE_DESCRIPTOR}"
           # "\"${virt_fname}\" CF_RES \"${file_full}\" ${LINESHIFT}"
           "sha256/${RESC_HASH} CF_RES \"${file_full}\" ${LINESHIFT}"
      )
      set(HAS_EXTRA_RESOURCES TRUE)
    endforeach()
  endforeach()

  # We add an application manifest to get on the good side with Windows 8.1+
  set(WINDOWS_DESKTOP_DIR "${COFFEE_DESKTOP_DIRECTORY}/windows")

  set(WINDOWS_BASE_SOURCE_RESOURCE "${WINDOWS_DESKTOP_DIR}/winresources.rc")
  set(WINDOWS_BASE_RESOURCE "${TARGET}_winresource.rc")
  set(MANIFEST_SOURCE_FILE "${WINDOWS_DESKTOP_DIR}/template.manifest.in")
  set(MANIFEST_FILE "${TARGET}.exe.manifest")

  configure_file("${MANIFEST_SOURCE_FILE}" "${MANIFEST_FILE}" @ONLY)

  # The app's own icon, rasterized like the Wasm favicon; the stock one without the tools
  include(InkscapeResize)
  set(WINDOWS_APP_ICON "${TARGET}_icon.ico")
  set(WINDOWS_APP_ICON_FILE "${CMAKE_CURRENT_BINARY_DIR}/${WINDOWS_APP_ICON}")
  if(NOT "${ICON_ASSET}" STREQUAL "" AND INKSCAPE_PROGRAM AND MAGICK_PROGRAM)
    add_custom_command(
      OUTPUT "${WINDOWS_APP_ICON_FILE}"
      COMMAND ${INKSCAPE_COMMAND} -w 256 -h 256 --export-type=png
              -o "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_icon.png" "${ICON_ASSET}"
      COMMAND "${MAGICK_PROGRAM}" "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_icon.png"
              -background none -define icon:auto-resize=256,128,96,64,48,32,16
              "${WINDOWS_APP_ICON_FILE}"
      DEPENDS "${ICON_ASSET}"
      VERBATIM
    )
  else()
    configure_file("${WINDOWS_DESKTOP_DIR}/icon.ico" "${WINDOWS_APP_ICON}" COPYONLY)
  endif()
  set_source_files_properties(
    "${CMAKE_CURRENT_BINARY_DIR}/${WINDOWS_BASE_RESOURCE}"
    PROPERTIES OBJECT_DEPENDS "${WINDOWS_APP_ICON_FILE}"
  )

  configure_file(
    "${WINDOWS_BASE_SOURCE_RESOURCE}" "${WINDOWS_BASE_RESOURCE}" @ONLY
  )

  if(RESC_NUM STREQUAL "0")
    set(RESOURCE_DESCRIPTOR)
  endif()

  add_executable(
    ${TARGET}
    ${OPTIONS}

    ${SOURCES}
    ${MANIFEST_FILE}
    ${INCLUDED_LIBS}

    ${WINDOWS_BASE_RESOURCE}
    ${WINDOWS_APP_ICON_FILE}
  )
  if(HAS_EXTRA_RESOURCES)
    target_sources(${TARGET} PUBLIC ${RESOURCE_DESCRIPTOR})
  endif()

  # set_target_properties(
  #   ${TARGET} PROPERTIES VERSION ${COFFEE_BUILD_STRING} SOVERSION 1
  # )
  install(TARGETS ${TARGET} DESTINATION bin)
  install(FILES ${BUNDLE_LIBS} ${WINDOWS_EXTRA_LIBRARIES} DESTINATION bin)
endmacro()

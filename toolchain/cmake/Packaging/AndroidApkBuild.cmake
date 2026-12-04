if(ANDROID)
  if(BUILD_SDL3)
    message(FATAL "Invalid configuration")
  endif()

  include(InkscapeResize)
  include(PermissionList)

  # APK signing

  set(ANDROID_APK_SIGN_KEY
      "~/keystore/key.release"
      CACHE FILEPATH "Android signing key"
  )

  set(ANDROID_APK_SIGN_ALIAS
      "$ENV{ANDROID_SIGN_ALIAS}"
      CACHE STRING "Android signing key alias"
  )

  # Misc properties

  set(ANDROID_BUILD_TOOLS_VER
      "36.1.0"
      CACHE STRING ""
  )
  set(ANDROID_GRADLE_MODULE_VER
      "8.13.0"
      CACHE STRING ""
  )
  set(ANDROID_GRADLE_VER
      "9.1.0"
      CACHE STRING ""
  )
  set(ANDROID_NDK_VER
      "26.0.10792818"
      CACHE STRING ""
  )

  set(ANDROID_APK_OUTPUT_DIR
      "${COFFEE_PACKAGE_DIRECTORY}/android-apk"
      CACHE PATH ""
  )

  set(ANDROID_PROJECT_INPUT
      "${COFFEE_DESKTOP_DIRECTORY}/android"
      CACHE STRING ""
  )

  set(ANDROID_BUILD_OUTPUT
      "${COFFEE_DEPLOY_DIRECTORY}/android-apk"
      CACHE STRING ""
  )

  set(GRADLE_ROOT "app/src/main")
  set(JAVA_SRC_PREFIX "${GRADLE_ROOT}/java")
  set(APK_RSC_PREFIX "${GRADLE_ROOT}/res")
  set(MANIFEST_PREFIX "${GRADLE_ROOT}")
  set(NATIVE_LIBS_PREFIX "${GRADLE_ROOT}/jniLibs")
  set(APK_ASSET_PREFIX "${GRADLE_ROOT}/assets")
endif()

if(NOT TARGET AndroidPackage)
  add_custom_target(AndroidPackage)
endif()

function(ANDROIDAPK_PACKAGE)

  set(oneOpts
      TARGET
      DOM_NAME
      TITLE
      VERSION_CODE
      COPYRIGHT
      COMPANY
      APK_TARGET
      APK_MIN_TARGET
      ICON_ASSET
  )

  set(multiOpts SOURCES RESOURCES BUNDLE_LIBRARIES SCHEMES)

  cmake_parse_arguments(AAPK "" "${oneOpts}" "${multiOpts}" ${ARGN})

  # ############################################################################
  # ############################################################################
  # ############################################################################

  add_library(${AAPK_TARGET} SHARED ${AAPK_SOURCES})
  set_property(TARGET ${AAPK_TARGET} PROPERTY POSITION_INDEPENDENT_CODE ON)

  get_property(
    TARGET_LINK_FLAGS
    TARGET "${AAPK_TARGET}"
    PROPERTY LINK_FLAGS
  )

  set_property(
    TARGET "${AAPK_TARGET}"
    PROPERTY LINK_FLAGS "${TARGET_LINK_FLAGS} -u ANativeActivity_onCreate"
  )

  add_custom_target("${AAPK_TARGET}.project" DEPENDS "${AAPK_TARGET}")
  add_custom_target("${AAPK_TARGET}.apk" ALL DEPENDS "${AAPK_TARGET}.project")

  # Serialize Gradle across APKs. Each .apk target runs a gradlew assemble as a
  # POST_BUILD step that forks its own JVM; building several APKs in parallel
  # exhausts the runner's memory (Gradle daemon runs out of metaspace during
  # packaging, failing intermittently). Chain each APK target after the previous
  # one so only one Gradle runs at a time. Native libraries are separate targets
  # and still build in parallel.
  get_property(_prev_apk GLOBAL PROPERTY GRADLE_SERIAL_LAST)
  if(_prev_apk)
    add_dependencies("${AAPK_TARGET}.apk" "${_prev_apk}")
  endif()
  set_property(GLOBAL PROPERTY GRADLE_SERIAL_LAST "${AAPK_TARGET}.apk")

  add_dependencies(AndroidPackage "${AAPK_TARGET}.apk")

  # Lowercase the target name for package name
  string(TOLOWER "${AAPK_TARGET}" PACKAGE_SUFFIX)

  # ############################################################################
  # ############################################################################
  # ############################################################################

  set(DEPENDENCIES)

  list(APPEND DEPENDENCIES "$<TARGET_FILE:${AAPK_TARGET}>")

  list(APPEND DEPENDENCIES "${AAPK_BUNDLE_LIBRARIES}")

  # ############################################################################
  # ############################################################################
  # ############################################################################

  #
  # AndroidManifest.xml, build.gradle, strings.xml templating
  #

  configure_file(
    ${ANDROID_PROJECT_INPUT}/ManifestConfig.cmake.in
    ${AAPK_TARGET}ManifestConfig.cmake @ONLY
  )

  #
  # Execute manifest config - Allows us to pull in target properties
  #
  add_custom_command(
    TARGET ${AAPK_TARGET}.project
    POST_BUILD
    COMMAND
      ${CMAKE_COMMAND}
      -DAAPK_ISGAME="$<TARGET_PROPERTY:${AAPK_TARGET},IS_GAME>"
      -DANDROID_API_TARGET="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_API_TARGET>"
      -DANDROID_API_MIN_TARGET="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_API_MIN_TARGET>"
      -DANDROID_PACKAGE_NAME="$<TARGET_PROPERTY:${AAPK_TARGET},PKG_NAME>"
      -DANDROID_STARTUP_LIBRARY="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_LIB>"
      -DANDROID_STARTUP_FUNCTION="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_START>"
      -DANDROID_ACTIVITY_NAME="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_ACTIVITY>"
      -DANDROID_APPLICATION_NAME=$<TARGET_PROPERTY:${AAPK_TARGET},APP_TITLE>
      -DANDROID_APPLICATION_COLOR="$<TARGET_PROPERTY:${AAPK_TARGET},APP_COLOR>"
      -DANDROID_APPLICATION_BACKGROUND_PRIMARY="$<TARGET_PROPERTY:${AAPK_TARGET},APP_PRIMARY_COLOR>"
      -DANDROID_APPLICATION_BACKGROUND_SECONDARY="$<TARGET_PROPERTY:${AAPK_TARGET},APP_SECONDARY_COLOR>"
      -DANDROID_APPLICATION_BACKGROUND_GRID="$<TARGET_PROPERTY:${AAPK_TARGET},APP_GRID_COLOR>"
      -DANDROID_VERSION_NAME="$<TARGET_PROPERTY:${AAPK_TARGET},APP_VERSION_STR>"
      -DANDROID_VERSION_CODE="$<TARGET_PROPERTY:${AAPK_TARGET},APP_VERSION_INT>"
      -DANDROID_ORIENTATION_MODE="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_ORIENTATION>"
      -DANDROID_ES_VERSION="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_ES_VERSION>"
      -DANDROID_REQUIRED_FEATURES="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_FEATURES>"
      -DANDROID_OPTIONAL_FEATURES="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_FEATURES_OPTIONAL>"
      -DANDROID_PERMISSIONS_PRE="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_PERMISSIONS>"
      -DANDROID_SCHEMES="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_SCHEMES>"
      -DBUILD_GRADLE_TEMPLATE="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_BUILD_TEMPLATE>"
      -DDATA_EXTRACTION_TEMPLATE="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_DATA_EXTRACTION_TEMPLATE>"
      -DSTRINGS_TEMPLATE="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_STRINGS_TEMPLATE>"
      -DMANIFEST_TEMPLATE="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_MANIFEST_TEMPLATE>"
      -DANDROID_ES20_REQUIRED="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_ES20_REQUIRED>"
      -DANDROID_ES30_REQUIRED="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_ES30_REQUIRED>"
      -DANDROID_ES31_REQUIRED="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_ES31_REQUIRED>"
      -DANDROID_ES32_REQUIRED="$<TARGET_PROPERTY:${AAPK_TARGET},ANDROID_ES32_REQUIRED>"
      -P ${AAPK_TARGET}ManifestConfig.cmake
  )

  set(ANDROID_REQUIRED_FEATURES "android.hardware.screen.landscape"
                                "android.hardware.audio.output"
  )
  set(ANDROID_OPTIONAL_FEATURES
      "android.software.leanback"
      "android.hardware.faketouch"
      "android.hardware.gamepad"
      "android.hardware.opengles.aep"
      "android.hardware.sensor.accelerometer"
      "android.hardware.sensor.gyroscope"
      "android.hardware.sensor.hifi_sensors"
      "android.hardware.touchscreen"
      "android.hardware.touchscreen.multitouch"
      "android.hardware.touchscreen.multitouch.distinct"
      "android.hardware.touchscreen.multitouch.jazzhand"
      "android.hardware.usb.host"
  )
  set(ANDROID_PERMISSIONS_PRE "android.permission.INTERNET"
                              "android.permission.VIBRATE"
  )

  set_target_properties(
    "${AAPK_TARGET}"
    PROPERTIES
      IS_GAME "true"
      ANDROID_API_TARGET "${AAPK_APK_TARGET}"
      ANDROID_API_MIN_TARGET "${AAPK_APK_MIN_TARGET}"
      ANDROID_FEATURES "${ANDROID_REQUIRED_FEATURES}"
      ANDROID_FEATURES_OPTIONAL "${ANDROID_OPTIONAL_FEATURES}"
      ANDROID_PERMISSIONS "${ANDROID_PERMISSIONS_PRE}"
      ANDROID_SCHEMES "${AAPK_SCHEMES}"
      ANDROID_MANIFEST_TEMPLATE
      "${ANDROID_PROJECT_INPUT}/AndroidManifest.xml.in"
      ANDROID_STRINGS_TEMPLATE "${ANDROID_PROJECT_INPUT}/strings.xml.in"
      ANDROID_BUILD_TEMPLATE "${ANDROID_PROJECT_INPUT}/build.gradle.kts.in"
      ANDROID_DATA_EXTRACTION_TEMPLATE "${ANDROID_PROJECT_INPUT}/data_extraction_rules.xml.in"
      ANDROID_LIB "${AAPK_TARGET}"
      ANDROID_START "ANativeActivity_onCreate"
      ANDROID_ACTIVITY "dev.speen.CoffeeNativeActivity"
      # "${ANDROID_PACKAGE_NAME}.NativeActivity"
      ANDROID_ORIENTATION "sensorLandscape"
      # http://developer.android.com/guide/topics/manifest/activity-element.html
      ANDROID_ES20_REQUIRED true
      ANDROID_ES30_REQUIRED false
      ANDROID_ES31_REQUIRED false
      ANDROID_ES32_REQUIRED false
  )

  if(BUILD_GLES_20)
    set_target_properties(
      ${AAPK_TARGET} PROPERTIES ANDROID_ES_VERSION "0x00020000"
    )
  elseif(BUILD_GLES)
    set_target_properties(
      ${AAPK_TARGET} PROPERTIES ANDROID_ES_VERSION "0x00030000"
    )
  endif()

  # ############################################################################
  # ############################################################################
  # ############################################################################

  #
  # APK naming
  #

  # For now, manage release builds through Android Studio
  set(RELEASE_PREFIX "debug")
  if(CMAKE_BUILD_TYPE MATCHES "Rel")
    set(APK_ASSEMBLE_TARGET release)
    set(RELEASE_PREFIX release)
  endif()

  set(ANDROID_APK_FILE_OUTPUT
      "${ANDROID_APK_OUTPUT_DIR}/${AAPK_DOM_NAME}.${AAPK_TARGET}_${RELEASE_PREFIX}.apk"
  )
  set(ANDROID_APK_LEGACY_FILE_OUTPUT
      "${ANDROID_APK_OUTPUT_DIR}/${AAPK_DOM_NAME}.${AAPK_TARGET}-legacy_${RELEASE_PREFIX}.apk"
  )
  set(ANDROID_AAB_FILE_OUTPUT
      "${ANDROID_APK_OUTPUT_DIR}/${AAPK_DOM_NAME}.${AAPK_TARGET}_${RELEASE_PREFIX}.aab"
  )

  set(BUILD_OUTDIR ${ANDROID_BUILD_OUTPUT}/${AAPK_TARGET})

  string(REGEX REPLACE "([a-zA-Z0-9_-]+)\ .*" "\\1" LIB_SUFFIX "${ANDROID_ABI}")

  set(ANDROID_LIB_OUTPUT_DIRECTORY
      "${BUILD_OUTDIR}/${NATIVE_LIBS_PREFIX}/${LIB_SUFFIX}"
  )
  set(ANDROID_ASSET_OUTPUT_DIRECTORY "${BUILD_OUTDIR}/${APK_ASSET_PREFIX}")

  # ############################################################################
  # ############################################################################
  # ############################################################################

  #
  # Configure gradle/Android project files
  #

  #
  # Create build directory at configure time
  #
  execute_process(
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${ANDROID_PROJECT_INPUT}/Gradle" "${BUILD_OUTDIR}"
  )
  
  configure_file(
    ${ANDROID_PROJECT_INPUT}/Gradle/settings.gradle.kts ${BUILD_OUTDIR}/settings.gradle.kts
    @ONLY
  )

  configure_file(
    ${ANDROID_PROJECT_INPUT}/build.root.gradle.kts.in ${BUILD_OUTDIR}/build.gradle.kts
    @ONLY
  )

  configure_file(
    ${ANDROID_PROJECT_INPUT}/libs.versions.toml ${BUILD_OUTDIR}/gradle/libs.versions.toml
    @ONLY
  )

  #
  # We need to change the Gradle version used by the project
  #
  set(GRADLE_WRAPPER_FILE
      "${BUILD_OUTDIR}/gradle/wrapper/gradle-wrapper.properties"
  )
  file(READ "${GRADLE_WRAPPER_FILE}" GRADLE_PROPERTIES)
  string(REGEX REPLACE "gradle-[0-9\.]+-bin" "gradle-${ANDROID_GRADLE_VER}-bin"
                       GRADLE_PROPERTIES "${GRADLE_PROPERTIES}"
  )
  file(WRITE "${GRADLE_WRAPPER_FILE}" "${GRADLE_PROPERTIES}")

  add_custom_command(
    TARGET "${AAPK_TARGET}.project"
    POST_BUILD
    COMMAND chmod +x ${BUILD_OUTDIR}/gradlew
  )

  file(WRITE "${BUILD_OUTDIR}/local.properties" "sdk.dir=${ANDROID_SDK}")

  #
  # Create project directories
  #
  add_custom_command(
    TARGET "${AAPK_TARGET}.project"
    PRE_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${ANDROID_ASSET_OUTPUT_DIRECTORY}"
  )

  add_custom_command(
    TARGET "${AAPK_TARGET}.project"
    PRE_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ANDROID_APK_OUTPUT_DIR}"
  )

  add_custom_command(
    TARGET "${AAPK_TARGET}.project"
    PRE_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${ANDROID_LIB_OUTPUT_DIRECTORY}"
  )

  #
  # Launcher icons from SVG, replacing the template mipmaps
  #
  if(AAPK_ICON_ASSET AND INKSCAPE_PROGRAM AND MAGICK_PROGRAM)
    set(ICON_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/${AAPK_TARGET}.icons")
    svg_to_android_mipmaps("${AAPK_ICON_ASSET}" "${ICON_OUTPUT_DIR}" ICON_FILES)
    add_custom_target("${AAPK_TARGET}.icons" DEPENDS ${ICON_FILES})
    add_dependencies("${AAPK_TARGET}.project" "${AAPK_TARGET}.icons")
    add_custom_command(
      TARGET "${AAPK_TARGET}.project"
      PRE_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory "${ICON_OUTPUT_DIR}"
              "${BUILD_OUTDIR}/${APK_RSC_PREFIX}"
    )
  elseif(AAPK_ICON_ASSET)
    message(WARNING "${AAPK_TARGET}: inkscape/ImageMagick missing, using default icon")
  endif()

  #
  # Install asset files
  #
  foreach(resc ${AAPK_RESOURCES})
    add_custom_command(
      TARGET "${AAPK_TARGET}.project"
      PRE_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory "${resc}" .
      WORKING_DIRECTORY "${ANDROID_ASSET_OUTPUT_DIRECTORY}"
    )
  endforeach()

  #
  # Install dependency libraries
  #
  foreach(lib ${DEPENDENCIES})
    message("${AAPK_TARGET} - ${lib}")
    add_custom_command(
      TARGET "${AAPK_TARGET}.project"
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy "${lib}"
              "${ANDROID_LIB_OUTPUT_DIRECTORY}"
    )
  endforeach()

  # ############################################################################
  # ############################################################################
  # ############################################################################

  #
  # Build steps
  #

  set(APK_ASSEMBLE_TARGET Debug)
  if(CMAKE_BUILD_TYPE MATCHES "Rel")
    set(APK_ASSEMBLE_TARGET Release)
  endif()

  add_custom_command(
    TARGET "${AAPK_TARGET}.apk"
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E env GRADLE_OPTS="-Dorg.gradle.daemon=false"
      ${BUILD_OUTDIR}/gradlew assemble${APK_ASSEMBLE_TARGET}
    WORKING_DIRECTORY ${BUILD_OUTDIR}
  )
  set(APK_SUFFIX "")
  if(RELEASE_PREFIX STREQUAL "release")
      set(APK_SUFFIX "-unsigned")
  endif()
  add_custom_command(
    TARGET "${AAPK_TARGET}.apk"
    POST_BUILD
    COMMAND
      ${CMAKE_COMMAND} -E copy
      "${BUILD_OUTDIR}/app/build/outputs/apk/${RELEASE_PREFIX}/app-${RELEASE_PREFIX}${APK_SUFFIX}.apk"
      "${ANDROID_APK_FILE_OUTPUT}"
  )
  add_custom_target(
    "${AAPK_TARGET}.install"
    COMMAND ${CMAKE_COMMAND} -E env GRADLE_OPTS="-Dorg.gradle.daemon=false"
            ${BUILD_OUTDIR}/gradlew install${APK_ASSEMBLE_TARGET}
    WORKING_DIRECTORY ${BUILD_OUTDIR}
  )
  add_custom_target(
    "${AAPK_TARGET}.aab"
    DEPENDS ${AAPK_TARGET}.project
    COMMAND ${CMAKE_COMMAND} -E env GRADLE_OPTS="-Dorg.gradle.daemon=false"
      ${BUILD_OUTDIR}/gradlew bundle${APK_ASSEMBLE_TARGET}
    COMMAND
      ${CMAKE_COMMAND} -E copy
      "${BUILD_OUTDIR}/app/build/outputs/bundle/${RELEASE_PREFIX}/app-${RELEASE_PREFIX}.aab"
      "${ANDROID_AAB_FILE_OUTPUT}"
    WORKING_DIRECTORY ${BUILD_OUTDIR}
  )

  add_dependencies("${AAPK_TARGET}.install" "${AAPK_TARGET}.apk")
  add_dependencies("${AAPK_TARGET}.install" "${AAPK_TARGET}.aab")

  # ############################################################################
  # ############################################################################
  # ############################################################################

  install(FILES ${ANDROID_APK_FILE_OUTPUT}
          DESTINATION ${CMAKE_PACKAGED_OUTPUT_PREFIX}/android-apk
  )
endfunction()

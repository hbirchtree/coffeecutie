if(VCPKG_TARGET_IS_WINDOWS)
    vcpkg_check_linkage(ONLY_STATIC_LIBRARY)
endif()

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO bulletphysics/bullet3-legacy
    REF 2c204c49e56ed15ec5fcfa71d199ab6d6570b3f5 # 3.25; bullet3 itself is Bullet 4 now
    SHA512 016e821e5e86597f5d2e00f51a8a3381da3bb0a33a7b585e5d989af7cb26345cc92a7350817d8bd27266e82132bdcf0c63c5b9ddb5e4cba65a09e4299ce270a4
    HEAD_REF master
    PATCHES
        cmake-version.diff
        cmake-config-export.diff
        opencl.diff
        tinyxml2.diff
        neon.diff
)
file(REMOVE_RECURSE "${SOURCE_PATH}/examples/ThirdPartyLibs")

vcpkg_check_features(OUT_FEATURE_OPTIONS FEATURE_OPTIONS
    FEATURES
        multithreading       BULLET2_MULTITHREADING
        double-precision     USE_DOUBLE_PRECISION
        extras               BUILD_EXTRAS
        opencl               BUILD_OPENCL
    INVERTED_FEATURES
        rtti                 USE_MSVC_DISABLE_RTTI
)

# NEON is otherwise only used on Apple platforms; set in the header, so the
# library and its users see the same vector layout
if("neon" IN_LIST FEATURES)
    vcpkg_replace_string("${SOURCE_PATH}/src/LinearMath/btScalar.h"
        "#define BT_SCALAR_H\n" "#define BT_SCALAR_H\n#define BT_ENABLE_NEON\n")
endif()

string(COMPARE EQUAL "${VCPKG_CRT_LINKAGE}" "dynamic" USE_MSVC_RUNTIME_LIBRARY_DLL)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DUSE_MSVC_RUNTIME_LIBRARY_DLL=${USE_MSVC_RUNTIME_LIBRARY_DLL}
        -DBUILD_CPU_DEMOS=OFF
        -DBUILD_BULLET2_DEMOS=OFF
        -DBUILD_OPENGL3_DEMOS=OFF
        -DBUILD_BULLET3=ON
        -DBUILD_BULLET_ROBOTICS_GUI_EXTRA=OFF
        -DBUILD_BULLET_ROBOTICS_EXTRA=OFF
        -DBUILD_GIMPACTUTILS_EXTRA=OFF
        -DBUILD_HACD_EXTRA=OFF
        -DBUILD_OBJ2SDF_EXTRA=OFF
        -DBUILD_UNIT_TESTS=OFF        
        -DINSTALL_LIBS=ON
        ${FEATURE_OPTIONS}
    MAYBE_UNUSED_VARIABLES
        BUILD_BULLET_ROBOTICS_EXTRA
        BUILD_BULLET_ROBOTICS_GUI_EXTRA
        BUILD_GIMPACTUTILS_EXTRA
        BUILD_HACD_EXTRA
        BUILD_OBJ2SDF_EXTRA
        USE_MSVC_DISABLE_RTTI
)

vcpkg_cmake_install()
vcpkg_copy_pdbs()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/bullet)
vcpkg_fixup_pkgconfig()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/share")
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/include/bullet/BulletInverseDynamics/details") # empty

file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/usage" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE.txt")

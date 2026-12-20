# Draft vcpkg port for libcadb (overlay use; not yet submitted upstream).
#
# Try it as an overlay port from a cadb checkout:
#   vcpkg install cadb --overlay-ports=packaging/vcpkg/ports
#   vcpkg install cadb[pairing] --overlay-ports=packaging/vcpkg/ports
#
# Before submitting to microsoft/vcpkg, replace the SHA512 placeholder
# below with the hash vcpkg prints for the release tarball and run
# `vcpkg format-manifest` on vcpkg.json.

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO weenas/cadb
    REF "v${VERSION}"
    SHA512 00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000
    HEAD_REF main
)

vcpkg_check_features(OUT_FEATURE_OPTIONS FEATURE_OPTIONS
    FEATURES
        pairing CADB_BUILD_PAIRING
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        ${FEATURE_OPTIONS}
        -DCADB_BUILD_TESTS=OFF
        -DCADB_BUILD_EXAMPLES=OFF
        -DCADB_ENABLE_INSTALL=ON
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME cadb CONFIG_PATH lib/cmake/cadb)

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/share")

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")

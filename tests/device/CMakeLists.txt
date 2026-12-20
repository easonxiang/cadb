# Real-device test suite: needs a physical Android TV/device running
# adbd over TCP, so it is never registered with CTest and never runs
# in CI (CI builds it with -DCADB_BUILD_DEVICE_TESTS=ON only to catch
# platform compile breaks). Build explicitly and run
# before a release; see docs/device-testing.md.
add_executable(cadb_device_test device_test.c)
set_target_properties(cadb_device_test PROPERTIES
    OUTPUT_NAME cadb-device-test
    C_EXTENSIONS OFF
)
target_link_libraries(cadb_device_test PRIVATE cadb::cadb)
# pthread on POSIX (Apple clang has no C11 <threads.h>); no-op on Windows.
find_package(Threads REQUIRED)
target_link_libraries(cadb_device_test PRIVATE Threads::Threads)
target_compile_features(cadb_device_test PRIVATE c_std_11)
if(CADB_STRICT_WARNINGS)
    if(MSVC)
        target_compile_options(cadb_device_test PRIVATE /W4)
    else()
        target_compile_options(cadb_device_test PRIVATE
            -Wall -Wextra -Wpedantic)
    endif()
endif()
if(WIN32)
    target_link_libraries(cadb_device_test PRIVATE ws2_32)
endif()
if(CADB_BUILD_PAIRING)
    target_link_libraries(cadb_device_test PRIVATE cadb::pairing)
    target_compile_definitions(cadb_device_test PRIVATE
        CADB_DEVICE_HAVE_PAIRING=1)
endif()

# RSA AUTH signing is optional, mirroring the cadb CLI.
find_package(OpenSSL COMPONENTS Crypto QUIET)
if(OpenSSL_Crypto_FOUND OR TARGET OpenSSL::Crypto)
    target_link_libraries(cadb_device_test PRIVATE OpenSSL::Crypto)
    target_compile_definitions(cadb_device_test PRIVATE
        CADB_DEVICE_HAVE_OPENSSL=1)
    message(STATUS
        "cadb-device-test: OpenSSL found, RSA AUTH key support enabled")
else()
    message(STATUS
        "cadb-device-test: OpenSSL not found, building without RSA AUTH")
endif()

add_executable(cadb_minimal_connect minimal_connect.c)
target_link_libraries(cadb_minimal_connect PRIVATE cadb::cadb)
target_compile_features(cadb_minimal_connect PRIVATE c_std_11)
set_target_properties(cadb_minimal_connect PROPERTIES C_EXTENSIONS OFF)
if(CADB_STRICT_WARNINGS AND NOT MSVC)
    target_compile_options(cadb_minimal_connect PRIVATE -Wall -Wextra -Wpedantic)
endif()

find_package(OpenSSL COMPONENTS Crypto QUIET)
if(OpenSSL_Crypto_FOUND OR TARGET OpenSSL::Crypto)
    add_executable(cadb_cli adb_cli.c)
    target_link_libraries(cadb_cli PRIVATE cadb::cadb OpenSSL::Crypto)
    target_compile_features(cadb_cli PRIVATE c_std_11)
    set_target_properties(cadb_cli PROPERTIES C_EXTENSIONS OFF)
    if(CADB_STRICT_WARNINGS AND NOT MSVC)
        target_compile_options(cadb_cli PRIVATE -Wall -Wextra -Wpedantic)
    endif()
else()
    message(STATUS "OpenSSL::Crypto not found; skipping optional cadb_cli example")
endif()

add_library(cadb_language_sample languages/cadb_sample.c)
target_link_libraries(cadb_language_sample PUBLIC cadb::cadb)
target_include_directories(cadb_language_sample PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/languages
)
target_compile_features(cadb_language_sample PUBLIC c_std_11)
set_target_properties(cadb_language_sample PROPERTIES C_EXTENSIONS OFF)
if(CADB_STRICT_WARNINGS AND NOT MSVC)
    target_compile_options(cadb_language_sample PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_library(cadb_mobile_auth_sample STATIC languages/mobile/auth_adapter.c)
target_link_libraries(cadb_mobile_auth_sample PUBLIC cadb::cadb)
target_include_directories(cadb_mobile_auth_sample PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/languages/mobile
)
target_compile_features(cadb_mobile_auth_sample PUBLIC c_std_11)
set_target_properties(cadb_mobile_auth_sample PROPERTIES C_EXTENSIONS OFF)
if(CADB_STRICT_WARNINGS AND NOT MSVC)
    target_compile_options(cadb_mobile_auth_sample PRIVATE
        -Wall -Wextra -Wpedantic
    )
endif()

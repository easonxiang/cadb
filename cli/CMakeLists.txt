# cadb command line tool: a single binary on top of libcadb.
add_executable(cadb_cli_tool main.c)
set_target_properties(cadb_cli_tool PROPERTIES
    OUTPUT_NAME cadb
    C_EXTENSIONS OFF
)
find_package(Threads REQUIRED)
target_link_libraries(cadb_cli_tool PRIVATE cadb::cadb Threads::Threads)
# Installed CLI must find libcadb next to it in release archives and
# .deb packages (bin/cadb -> ../lib) without LD_LIBRARY_PATH.
if(APPLE)
    set_target_properties(cadb_cli_tool PROPERTIES
        INSTALL_RPATH "@loader_path/../lib")
elseif(UNIX)
    set_target_properties(cadb_cli_tool PROPERTIES
        INSTALL_RPATH "$ORIGIN/../lib")
endif()
target_compile_features(cadb_cli_tool PRIVATE c_std_11)
if(CADB_STRICT_WARNINGS)
    if(MSVC)
        target_compile_options(cadb_cli_tool PRIVATE /W4)
    else()
        target_compile_options(cadb_cli_tool PRIVATE
            -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
    endif()
endif()
if(WIN32)
    target_link_libraries(cadb_cli_tool PRIVATE ws2_32)
endif()

# RSA AUTH signing is optional: with OpenSSL the CLI can load
# ~/.android/adbkey (or --key/$CADB_KEY); without it the CLI still
# works against devices that do not require AUTH.
find_package(OpenSSL COMPONENTS Crypto QUIET)
if(OpenSSL_Crypto_FOUND OR TARGET OpenSSL::Crypto)
    target_link_libraries(cadb_cli_tool PRIVATE OpenSSL::Crypto)
    target_compile_definitions(cadb_cli_tool PRIVATE CADB_CLI_HAVE_OPENSSL=1)
    message(STATUS "cadb CLI: OpenSSL found, RSA AUTH key support enabled")
else()
    message(STATUS "cadb CLI: OpenSSL not found, building without RSA AUTH key support")
endif()

if(CADB_ENABLE_INSTALL)
    include(GNUInstallDirs)
    install(TARGETS cadb_cli_tool
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()

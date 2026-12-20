function(cadb_add_test name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE cadb::cadb)
    target_compile_features(${name} PRIVATE c_std_11)
    set_target_properties(${name} PROPERTIES C_EXTENSIONS OFF)
    if(CADB_STRICT_WARNINGS)
        if(MSVC)
            target_compile_options(${name} PRIVATE /W4)
        else()
            target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic)
        endif()
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

cadb_add_test(cadb_test_adb_packet test_adb_packet.c)
cadb_add_test(cadb_test_adb_stream test_adb_stream.c)
cadb_add_test(cadb_test_concurrent_streams test_concurrent_streams.c)
if(NOT WIN32)
    target_link_libraries(cadb_test_concurrent_streams PRIVATE pthread)
endif()
cadb_add_test(cadb_test_net test_net.c)
cadb_add_test(cadb_test_task_text test_task_text.c)
cadb_add_test(cadb_test_discovery test_discovery.c)
cadb_add_test(cadb_test_adb_tls test_adb_tls.c)
cadb_add_test(cadb_test_sync_boundaries test_sync_boundaries.c)
cadb_add_test(cadb_test_sync_pull test_sync_pull.c)
cadb_add_test(cadb_test_install_multiple test_install_multiple.c)
cadb_add_test(cadb_test_tcp_forward test_tcp_forward.c)
cadb_add_test(cadb_test_adb_auth test_adb_auth.c)
cadb_add_test(cadb_test_shell_v2 test_shell_v2.c)
cadb_add_test(cadb_test_app_tasks test_app_tasks.c)
cadb_add_test(cadb_test_app_metadata test_app_metadata.c)

if(CADB_WITH_POSIX_NET)
    cadb_add_test(cadb_test_net_posix test_net_posix.c)
elseif(CADB_WITH_WINSOCK_NET)
    cadb_add_test(cadb_test_net_winsock test_net_winsock.c)
    target_link_libraries(cadb_test_net_winsock PRIVATE ws2_32)
else()
    cadb_add_test(cadb_test_net_no_backend test_net_no_backend.c)
endif()

if(CADB_BUILD_PAIRING)
    add_executable(cadb_test_pairing test_pairing.c)
    target_link_libraries(cadb_test_pairing PRIVATE cadb::pairing)
    target_compile_features(cadb_test_pairing PRIVATE c_std_11)
    set_target_properties(cadb_test_pairing PROPERTIES C_EXTENSIONS OFF)
    if(CADB_STRICT_WARNINGS AND NOT MSVC)
        target_compile_options(cadb_test_pairing PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME cadb_test_pairing COMMAND cadb_test_pairing)
endif()

# Layer-1 integration test: fake adbd over a real loopback socket through
# the built-in transport. Requires a built-in net backend; without one the
# public API has no real transport to exercise, so it is skipped.
if(CADB_WITH_POSIX_NET OR CADB_WITH_WINSOCK_NET)
    cadb_add_test(cadb_test_integration_fake_adbd test_integration_fake_adbd.c)
    if(WIN32)
        target_link_libraries(cadb_test_integration_fake_adbd PRIVATE ws2_32)
    else()
        target_link_libraries(cadb_test_integration_fake_adbd PRIVATE pthread)
    endif()
    # Bounded waits inside the test should fail long before this; the
    # timeout is a backstop so CI can never hang on this test.
    set_tests_properties(cadb_test_integration_fake_adbd
        PROPERTIES TIMEOUT 60)
endif()

# Public API/ABI surface must match docs/api-symbols*.txt (and, for shared
# builds on Linux/macOS, the exported dynamic symbols). See
# docs/api-stability.md.
set(CADB_PAIRING_LIBRARY_FILE "")
if(CADB_BUILD_PAIRING)
    set(CADB_PAIRING_LIBRARY_FILE "$<TARGET_FILE:cadb_pairing>")
endif()
add_test(NAME cadb_test_api_surface
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DLIBRARY_FILE=$<TARGET_FILE:cadb>
        -DPAIRING_LIBRARY_FILE=${CADB_PAIRING_LIBRARY_FILE}
        -DBUILD_SHARED=${BUILD_SHARED_LIBS}
        -DSYSTEM_NAME=${CMAKE_SYSTEM_NAME}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/check_api_surface.cmake)

# Transfer integration test: fake adbd with in-memory FS, tar/resume.
if(CADB_WITH_POSIX_NET OR CADB_WITH_WINSOCK_NET)
    cadb_add_test(cadb_test_transfer test_transfer.c)
    if(WIN32)
        target_link_libraries(cadb_test_transfer PRIVATE ws2_32)
    else()
        target_link_libraries(cadb_test_transfer PRIVATE pthread)
    endif()
    set_tests_properties(cadb_test_transfer PROPERTIES TIMEOUT 60)
endif()

# CLI integration test: fake adbd on loopback, cadb binary as subprocess.
if(CADB_BUILD_CLI AND (CADB_WITH_POSIX_NET OR CADB_WITH_WINSOCK_NET))
    cadb_add_test(cadb_test_cli test_cli.c)
    target_compile_definitions(cadb_test_cli PRIVATE
        CADB_CLI_PATH="$<TARGET_FILE:cadb_cli_tool>")
    add_dependencies(cadb_test_cli cadb_cli_tool)
    if(WIN32)
        target_link_libraries(cadb_test_cli PRIVATE ws2_32)
    else()
        target_link_libraries(cadb_test_cli PRIVATE pthread)
    endif()
    set_tests_properties(cadb_test_cli PROPERTIES TIMEOUT 120)
endif()

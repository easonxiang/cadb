cmake_minimum_required(VERSION 3.16)

project(cadb
    VERSION 0.5.0
    DESCRIPTION "Lightweight C11 client library for talking directly to adbd over TCP"
    LANGUAGES C
)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CADB_IS_TOP_LEVEL ON)
else()
    set(CADB_IS_TOP_LEVEL OFF)
endif()

option(BUILD_SHARED_LIBS "Build cadb as a shared library" OFF)
option(CADB_BUILD_TESTS "Build cadb unit tests" ${CADB_IS_TOP_LEVEL})
option(CADB_BUILD_EXAMPLES "Build cadb example programs" ${CADB_IS_TOP_LEVEL})
option(CADB_ENABLE_INSTALL "Generate install and package config rules" ${CADB_IS_TOP_LEVEL})
option(CADB_STRICT_WARNINGS "Enable strict compiler warnings" ${CADB_IS_TOP_LEVEL})
option(CADB_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(CADB_BUILD_PAIRING "Build the optional cadb-pairing protocol layer" OFF)
option(CADB_BUILD_CLI "Build the cadb command line tool" ${CADB_IS_TOP_LEVEL})
option(CADB_COVERAGE "Build with gcov coverage instrumentation (GCC/Clang)" OFF)
option(CADB_BUILD_DEVICE_TESTS "Build the real-device test suite (needs hardware to run; CI only compiles it)" OFF)

if(WIN32)
    # Keep DLLs beside test/example executables so CTest can load them.
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

if(CADB_COVERAGE)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang" AND NOT MSVC)
        add_compile_options(--coverage -O0 -g)
        add_link_options(--coverage)
    else()
        message(FATAL_ERROR
            "CADB_COVERAGE requires GCC or Clang using a non-MSVC driver")
    endif()
endif()

if(WIN32)
    # Keep DLLs beside test/example executables so CTest can load them.
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

if(CADB_ENABLE_SANITIZERS)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang" AND NOT MSVC)
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
    else()
        message(FATAL_ERROR
            "CADB_ENABLE_SANITIZERS requires GCC or Clang using a non-MSVC driver")
    endif()
endif()

if(WIN32)
    option(CADB_WITH_POSIX_NET "Enable built-in POSIX TCP backend" OFF)
    option(CADB_WITH_WINSOCK_NET "Enable built-in Winsock TCP backend" ON)
else()
    option(CADB_WITH_POSIX_NET "Enable built-in POSIX TCP backend" ON)
    option(CADB_WITH_WINSOCK_NET "Enable built-in Winsock TCP backend" OFF)
endif()

if(CADB_WITH_POSIX_NET AND CADB_WITH_WINSOCK_NET)
    message(FATAL_ERROR
        "Enable only one built-in TCP backend: CADB_WITH_POSIX_NET or CADB_WITH_WINSOCK_NET")
endif()
if(CADB_WITH_WINSOCK_NET AND NOT WIN32)
    message(FATAL_ERROR "CADB_WITH_WINSOCK_NET requires Windows")
endif()

set(CADB_SOURCES
    src/cadb_types.c
    src/cadb_net.c
    src/cadb_adb_packet.c
    src/cadb_adb.c
    src/cadb_sync.c
    src/cadb_task.c
    src/cadb_discovery.c
    src/cadb_forward.c
    src/cadb_transfer.c
)

if(CADB_WITH_POSIX_NET)
    list(APPEND CADB_SOURCES src/cadb_net_posix.c)
endif()
if(CADB_WITH_WINSOCK_NET)
    list(APPEND CADB_SOURCES src/cadb_net_winsock.c)
endif()

# ABI epoch for SOVERSION: major.minor while pre-1.0 (minor may break ABI),
# major from 1.0 on. See docs/api-stability.md.
if(PROJECT_VERSION_MAJOR EQUAL 0)
    set(CADB_SOVERSION "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}")
else()
    set(CADB_SOVERSION "${PROJECT_VERSION_MAJOR}")
endif()

add_library(cadb ${CADB_SOURCES})
add_library(cadb::cadb ALIAS cadb)

target_include_directories(cadb
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_features(cadb PUBLIC c_std_11)
set_target_properties(cadb PROPERTIES
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    VERSION ${PROJECT_VERSION}
    SOVERSION ${CADB_SOVERSION}
)

target_compile_definitions(cadb PRIVATE CADB_BUILDING_LIB)
if(NOT BUILD_SHARED_LIBS)
    target_compile_definitions(cadb PUBLIC CADB_STATIC)
endif()
if(CADB_WITH_POSIX_NET)
    target_compile_definitions(cadb PRIVATE CADB_WITH_POSIX_NET=1)
endif()
if(CADB_WITH_WINSOCK_NET)
    target_compile_definitions(cadb PRIVATE CADB_WITH_WINSOCK_NET=1)
    target_link_libraries(cadb PRIVATE ws2_32)
endif()
if(MSVC)
    # cadb_cancel_t uses C11 <stdatomic.h>; MSVC exposes it behind this flag.
    target_compile_options(cadb PRIVATE /experimental:c11atomics)
endif()

if(CADB_STRICT_WARNINGS)
    if(MSVC)
        target_compile_options(cadb PRIVATE /W4)
    else()
        target_compile_options(cadb PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
    endif()
endif()

if(CADB_BUILD_PAIRING)
    add_library(cadb_pairing src/cadb_pairing.c)
    add_library(cadb::pairing ALIAS cadb_pairing)
    target_include_directories(cadb_pairing
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_compile_features(cadb_pairing PUBLIC c_std_11)
    set_target_properties(cadb_pairing PROPERTIES
        C_EXTENSIONS OFF
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        VERSION ${PROJECT_VERSION}
        SOVERSION ${CADB_SOVERSION}
        EXPORT_NAME pairing
    )
    target_compile_definitions(cadb_pairing PRIVATE CADB_BUILDING_LIB)
    if(NOT BUILD_SHARED_LIBS)
        target_compile_definitions(cadb_pairing PUBLIC CADB_STATIC)
    endif()
    target_link_libraries(cadb_pairing PUBLIC cadb::cadb)
    if(CADB_STRICT_WARNINGS)
        if(MSVC)
            target_compile_options(cadb_pairing PRIVATE /W4)
        else()
            target_compile_options(cadb_pairing PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
        endif()
    endif()
endif()

if(CADB_BUILD_CLI)
    add_subdirectory(cli)
endif()

if(CADB_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(CADB_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(CADB_BUILD_DEVICE_TESTS)
    add_subdirectory(tests/device)
endif()

if(CADB_ENABLE_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    set(CADB_INSTALL_TARGETS cadb)
    if(CADB_BUILD_PAIRING)
        list(APPEND CADB_INSTALL_TARGETS cadb_pairing)
    endif()
    install(TARGETS ${CADB_INSTALL_TARGETS}
        EXPORT cadbTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )

    install(DIRECTORY include/cadb
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    )

    install(EXPORT cadbTargets
        FILE cadbTargets.cmake
        NAMESPACE cadb::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cadb
    )

    configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/cadbConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/cadbConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cadb
    )

    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/cadbConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
    )

    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/cadbConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/cadbConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cadb
    )

    # pkg-config files. libdir/includedir may be absolute (e.g. Debian
    # multiarch); only prefix-relative values get the ${prefix} treatment.
    foreach(dir LIBDIR INCLUDEDIR)
        if(IS_ABSOLUTE "${CMAKE_INSTALL_${dir}}")
            set(CADB_PC_${dir} "${CMAKE_INSTALL_${dir}}")
        else()
            set(CADB_PC_${dir} "\${prefix}/${CMAKE_INSTALL_${dir}}")
        endif()
    endforeach()
    if(BUILD_SHARED_LIBS)
        set(CADB_PC_CFLAGS "")
        set(CADB_PC_LIBS_PRIVATE "")
    else()
        # Static consumers must not see __declspec(dllimport) declarations.
        set(CADB_PC_CFLAGS " -DCADB_STATIC")
        if(WIN32 AND CADB_WITH_WINSOCK_NET)
            set(CADB_PC_LIBS_PRIVATE "\nLibs.private: -lws2_32")
        else()
            set(CADB_PC_LIBS_PRIVATE "")
        endif()
    endif()

    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/cadb.pc.in
        ${CMAKE_CURRENT_BINARY_DIR}/cadb.pc
        @ONLY
    )
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/cadb.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
    )
    if(CADB_BUILD_PAIRING)
        configure_file(
            ${CMAKE_CURRENT_SOURCE_DIR}/cmake/cadb-pairing.pc.in
            ${CMAKE_CURRENT_BINARY_DIR}/cadb-pairing.pc
            @ONLY
        )
        install(FILES ${CMAKE_CURRENT_BINARY_DIR}/cadb-pairing.pc
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
        )
    endif()
endif()

option(CADB_BUILD_DOCS "Build Doxygen API documentation (docs target)" OFF)
if(CADB_BUILD_DOCS)
    find_package(Doxygen)
    if(DOXYGEN_FOUND)
        configure_file(
            ${CMAKE_CURRENT_SOURCE_DIR}/docs/Doxyfile.in
            ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile
            @ONLY
        )
        add_custom_target(docs
            COMMAND ${DOXYGEN_EXECUTABLE} ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            COMMENT "Generating libcadb API documentation with Doxygen"
            VERBATIM
        )
    else()
        message(WARNING "CADB_BUILD_DOCS=ON but Doxygen was not found; docs target not created")
    endif()
endif()

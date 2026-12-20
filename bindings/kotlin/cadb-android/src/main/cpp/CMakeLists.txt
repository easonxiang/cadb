# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.22.1)
project(cadb_jni C)

# Reuse the repository C core as-is; no copied sources.
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../
                 ${CMAKE_CURRENT_BINARY_DIR}/cadb-core)

add_library(cadb_jni SHARED cadb_jni.c)
target_compile_features(cadb_jni PRIVATE c_std_11)
target_link_libraries(cadb_jni PRIVATE cadb)

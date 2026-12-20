/* SPDX-License-Identifier: MIT */
#ifndef CADB_EXPORT_H
#define CADB_EXPORT_H

/*
 * CADB_API marks the public ABI surface (see docs/api-stability.md).
 * CADB_BUILDING_LIB is defined only when building libcadb itself;
 * CADB_STATIC must be defined by consumers linking the static library
 * (CMake and pkg-config propagate it automatically).
 */

#if defined(CADB_STATIC)
#  define CADB_API
#elif defined(_WIN32) || defined(__CYGWIN__)
#  if defined(CADB_BUILDING_LIB)
#    define CADB_API __declspec(dllexport)
#  else
#    define CADB_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define CADB_API __attribute__((visibility("default")))
#else
#  define CADB_API
#endif

#endif /* CADB_EXPORT_H */

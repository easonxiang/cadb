/* SPDX-License-Identifier: MIT */
#ifndef CADB_VERSION_H
#define CADB_VERSION_H

#include "cadb/export.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CADB_VERSION_MAJOR 0
#define CADB_VERSION_MINOR 2
#define CADB_VERSION_PATCH 0
#define CADB_VERSION_STRING "0.2.0"

/**
 * Returns the library version string (e.g. "0.1.0").
 */
CADB_API const char *cadb_version_string(void);

/**
 * Returns the packed numeric version: (major << 16) | (minor << 8) | patch.
 */
CADB_API unsigned int cadb_version_number(void);

#ifdef __cplusplus
}
#endif

#endif /* CADB_VERSION_H */

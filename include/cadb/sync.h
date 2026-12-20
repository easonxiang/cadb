/* SPDX-License-Identifier: MIT */
#ifndef CADB_SYNC_H
#define CADB_SYNC_H

#include "cadb/adb.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CADB_SYNC_MAX_CHUNK_SIZE 65536u

/* Remote push/remove paths must be absolute, use the safe path character set,
 * and contain no empty, ".", or ".." segments. */

typedef struct cadb_sync cadb_sync_t;
typedef cadb_err_t (*cadb_progress_fn)(void *context,
                                       const cadb_progress_t *progress);

/**
 * ADB SYNC client configuration.
 * - adb and progress_context are borrowed and must outlive cadb_sync_t.
 * - chunk_size == 0 selects CADB_SYNC_MAX_CHUNK_SIZE; valid range: 1..65536.
 * - A non-CADB_OK progress callback return value cancels the transfer and is
 *   propagated to the caller.
 * - On push failure or cancellation, best-effort remote cleanup is performed;
 *   the original transfer error takes precedence over cleanup errors.
 */
typedef struct cadb_sync_config {
    cadb_t *adb;
    size_t chunk_size;
    cadb_progress_fn progress;
    void *progress_context;
} cadb_sync_config_t;

CADB_API cadb_err_t cadb_sync_create(const cadb_sync_config_t *config,
                                     cadb_sync_t **out_sync);
CADB_API void cadb_sync_destroy(cadb_sync_t *sync);
CADB_API cadb_err_t cadb_sync_push_file(cadb_sync_t *sync,
                                        const char *local_path,
                                        const char *remote_path, uint32_t mode,
                                        const cadb_cancel_t *cancel);
/* Uses shell v2 to observe the remote exit code; nonzero exits return
 * CADB_ERR_COMMAND_FAILED. */
CADB_API cadb_err_t cadb_sync_remove_remote(cadb_sync_t *sync,
                                            const char *remote_path,
                                            const cadb_cancel_t *cancel);

#ifdef __cplusplus
}
#endif

#endif /* CADB_SYNC_H */

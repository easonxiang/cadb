/* SPDX-License-Identifier: MIT */
#ifndef CADB_SYNC_H
#define CADB_SYNC_H

#include "cadb/adb.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CADB_SYNC_MAX_CHUNK_SIZE 65536u
/* Directory entry names are stored NUL-terminated; longer names are
 * truncated and flagged in cadb_sync_entry_t. */
#define CADB_SYNC_NAME_CAPACITY 256u
#define CADB_SYNC_LIST_MAX_LIMIT 4096u

/* Remote paths must be absolute, use the safe path character set, and
 * contain no empty, ".", or ".." segments. stat/list also accept "/".
 * stat/list/pull paths are limited to 1024 bytes by the SYNC protocol. */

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
 * - On pull failure or cancellation, the partial local file is removed;
 *   the original transfer error takes precedence over removal errors.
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
/** Remote file metadata from SYNC STAT (lstat semantics on the device).
 * mode is the raw st_mode value; size is in bytes; mtime is seconds since
 * the Unix epoch. When the path does not exist, cadb_sync_stat returns
 * CADB_OK with exists == false and the other fields zero. */
typedef struct cadb_sync_stat {
    uint32_t mode;
    uint64_t size;
    uint32_t mtime;
    bool exists;
} cadb_sync_stat_t;

/** One SYNC LIST directory entry. name is NUL-terminated; name_length is
 * the number of name bytes stored (excluding the NUL) and name_truncated
 * is true when the device name did not fit CADB_SYNC_NAME_CAPACITY. */
typedef struct cadb_sync_entry {
    char name[CADB_SYNC_NAME_CAPACITY];
    size_t name_length;
    bool name_truncated;
    uint32_t mode;
    uint64_t size;
    uint32_t mtime;
} cadb_sync_entry_t;

CADB_API cadb_err_t cadb_sync_stat(cadb_sync_t *sync,
                                   const char *remote_path,
                                   cadb_sync_stat_t *out_stat,
                                   const cadb_cancel_t *cancel);
/**
 * Lists a remote directory into the caller-owned entries array.
 * entries may be NULL only when entries_capacity is zero;
 * entries_capacity must not exceed CADB_SYNC_LIST_MAX_LIMIT.
 * *out_count is the number of entries stored. When more entries exist
 * than fit, the call still returns CADB_OK, drains the rest, and sets
 * *out_truncated (when non-NULL) to true. On error *out_count is zero.
 * A device FAIL response (for example a missing directory) returns
 * CADB_ERR_IO, or CADB_ERR_PERMISSION_DENIED when the device reports a
 * permission error.
 */
CADB_API cadb_err_t cadb_sync_list(cadb_sync_t *sync,
                                   const char *remote_path,
                                   cadb_sync_entry_t *entries,
                                   size_t entries_capacity,
                                   size_t *out_count, bool *out_truncated,
                                   const cadb_cancel_t *cancel);
/**
 * Pulls a remote file to local_path, reporting progress through the
 * configured progress callback. The total is taken from a preceding
 * SYNC STAT; directories and missing paths fail before local_path is
 * created. local_path is created or truncated once data arrives (or
 * immediately for an empty file) and removed on failure/cancellation.
 * A device FAIL response returns CADB_ERR_IO, or
 * CADB_ERR_PERMISSION_DENIED when the device reports a permission error.
 */
CADB_API cadb_err_t cadb_sync_pull_file(cadb_sync_t *sync,
                                        const char *remote_path,
                                        const char *local_path,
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

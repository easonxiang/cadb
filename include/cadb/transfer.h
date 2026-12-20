/* SPDX-License-Identifier: MIT */
#ifndef CADB_TRANSFER_H
#define CADB_TRANSFER_H

#include "cadb/sync.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * High-level file/directory transfer built on shell v2 streaming and
 * the SYNC protocol.
 *
 * cadb_transfer_push() copies a local file or directory tree to the
 * exact remote path given (the destination is the copy, not a parent
 * directory the copy is placed inside); cadb_transfer_pull() mirrors
 * that for a remote file or directory tree. Remote paths follow the
 * same safe-path rules as SYNC (absolute, [A-Za-z0-9/_.-], no empty,
 * "." or ".." segments). Entry names inside a transferred directory
 * may contain other characters except '/' and '\\' on the tar path;
 * the SYNC fallback additionally requires every remote path it builds
 * to satisfy the safe-path rules.
 *
 * Method selection (cadb_transfer_options_t.method):
 * - CADB_TRANSFER_AUTO: stream a ustar archive through the device
 *   `tar` command over shell v2 (one stream for a whole tree, no
 *   per-file SYNC round trips). When tar is missing on the device or
 *   the tar stream fails, fall back to recursive SYNC push/pull and
 *   report fell_back in the result. Cancellation never falls back.
 * - CADB_TRANSFER_TAR: tar only; failures are returned, no fallback.
 * - CADB_TRANSFER_SYNC: recursive SYNC only.
 *
 * Resumable single-file transfer (CADB_TRANSFER_FLAG_RESUME, files
 * only): data lands in a staging file ("<destination>.cadb-part")
 * and is renamed over the destination only after the final size is
 * verified, so an interrupted transfer leaves the staging file for
 * the next run instead of a truncated destination. On the next run
 * the staging size becomes the resume offset after chunk
 * verification: the first and last chunks already present are read
 * back (push) or compared against the device (pull) byte for byte;
 * a mismatch restarts from offset 0. The remaining bytes are then
 * appended through a shell v2 stream (`cat >>` on push, `dd` on
 * pull). When the device shell tools are unavailable, AUTO falls
 * back to a plain SYNC file transfer. Directory transfers do not
 * support resume and return CADB_ERR_INVALID_ARGUMENT with the flag.
 *
 * Tar extraction never creates symlinks or hardlinks (such entries
 * are skipped), rejects absolute or ".." entry names, and applies
 * entry permission bits masked to 0777 on POSIX hosts.
 */

typedef enum cadb_transfer_method {
    CADB_TRANSFER_AUTO = 0,
    CADB_TRANSFER_TAR = 1,
    CADB_TRANSFER_SYNC = 2
} cadb_transfer_method_t;

/* What actually moved the bytes; reported in cadb_transfer_result_t. */
typedef enum cadb_transfer_used {
    CADB_TRANSFER_USED_NONE = 0,
    CADB_TRANSFER_USED_TAR = 1,
    CADB_TRANSFER_USED_SYNC = 2,
    CADB_TRANSFER_USED_RESUME = 3
} cadb_transfer_used_t;

#define CADB_TRANSFER_FLAG_RESUME 0x01u

/* Resume verification/append chunk: 0 selects the default. */
#define CADB_TRANSFER_DEFAULT_CHUNK_SIZE (256u * 1024u)
#define CADB_TRANSFER_MIN_CHUNK_SIZE 4096u
#define CADB_TRANSFER_MAX_CHUNK_SIZE (1024u * 1024u)

typedef struct cadb_transfer_options {
    cadb_transfer_method_t method;
    uint32_t flags;
    /* File mode for pushed files; 0 selects 0644. Directory entries
     * keep their local mode on POSIX hosts (0755 otherwise). Pull
     * ignores this field. */
    uint32_t mode;
    /* Resume chunk size; 0 selects CADB_TRANSFER_DEFAULT_CHUNK_SIZE,
     * valid range CADB_TRANSFER_MIN_CHUNK_SIZE..MAX. */
    size_t chunk_size;
    /* Progress callback; a non-CADB_OK return cancels the transfer
     * and is propagated. total_bytes is 0 when the total is not
     * known up front (tar/SYNC directory pull). */
    cadb_progress_fn progress;
    void *progress_context;
} cadb_transfer_options_t;

typedef struct cadb_transfer_result {
    cadb_transfer_used_t method_used;
    /* True when AUTO tried tar/resume first and finished via SYNC. */
    bool fell_back;
    /* Payload bytes moved by this call (archive framing excluded). */
    uint64_t bytes_transferred;
    /* Bytes already present in the staging file and verified. */
    uint64_t resumed_bytes;
    /* Total payload bytes of the file/tree when known, else 0. */
    uint64_t total_bytes;
    uint32_t files_transferred;
} cadb_transfer_result_t;

/**
 * Pushes a local file or directory tree to remote_path. options may
 * be NULL for AUTO defaults; result may be NULL.
 */
CADB_API cadb_err_t cadb_transfer_push(cadb_t *adb, const char *local_path,
                                       const char *remote_path,
                                       const cadb_transfer_options_t *options,
                                       const cadb_cancel_t *cancel,
                                       cadb_transfer_result_t *result);

/**
 * Pulls a remote file or directory tree to local_path. options may
 * be NULL for AUTO defaults; result may be NULL.
 */
CADB_API cadb_err_t cadb_transfer_pull(cadb_t *adb, const char *remote_path,
                                       const char *local_path,
                                       const cadb_transfer_options_t *options,
                                       const cadb_cancel_t *cancel,
                                       cadb_transfer_result_t *result);

#ifdef __cplusplus
}
#endif

#endif /* CADB_TRANSFER_H */

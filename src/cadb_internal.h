/* SPDX-License-Identifier: MIT */
#ifndef CADB_INTERNAL_H
#define CADB_INTERNAL_H

#include "cadb/types.h"
#include "cadb/net.h"
#include "cadb/sync.h"

static inline uint32_t cadb_load_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

static inline void cadb_store_le32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)(value & 0xffu);
    bytes[1] = (uint8_t)((value >> 8) & 0xffu);
    bytes[2] = (uint8_t)((value >> 16) & 0xffu);
    bytes[3] = (uint8_t)((value >> 24) & 0xffu);
}

bool cadb_is_safe_remote_path(const char *path);

cadb_err_t cadb_sync_push_file_with_progress(
    cadb_sync_t *sync, const char *local_path, const char *remote_path,
    uint32_t mode, cadb_progress_fn extra_progress,
    void *extra_progress_context, const cadb_cancel_t *cancel);
cadb_err_t cadb_sync_push_file_with_progress_ex(
    cadb_sync_t *sync, const char *local_path, const char *remote_path,
    uint32_t mode, cadb_progress_fn extra_progress,
    void *extra_progress_context, const cadb_cancel_t *cancel,
    cadb_err_t *out_cleanup_result, bool *out_cleanup_attempted);
cadb_err_t cadb_sync_push_bytes(
    cadb_sync_t *sync, const uint8_t *data, size_t length,
    const char *remote_path, uint32_t mode, const cadb_cancel_t *cancel,
    cadb_err_t *out_cleanup_result, bool *out_cleanup_attempted);
bool cadb_sync_uses_adb(const cadb_sync_t *sync, const cadb_t *adb);

#if defined(CADB_WITH_POSIX_NET)
const cadb_net_ops_t *cadb_net_posix_ops(void);
#endif

#endif /* CADB_INTERNAL_H */

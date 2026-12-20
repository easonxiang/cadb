/* SPDX-License-Identifier: MIT */
#include "cadb/sync.h"
#include "cadb_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct cadb_sync {
    cadb_sync_config_t config;
};

bool cadb_sync_uses_adb(const cadb_sync_t *sync, const cadb_t *adb)
{
    return sync != NULL && adb != NULL && sync->config.adb == adb;
}

static cadb_err_t send_sync_record(cadb_stream_t *stream, const char tag[4],
                                   const uint8_t *data, uint32_t length,
                                   const cadb_cancel_t *cancel)
{
    uint8_t header[8];
    cadb_err_t err;

    memcpy(header, tag, 4);
    cadb_store_le32(header + 4, length);

    err = cadb_stream_write(stream, header, sizeof(header), cancel);
    if (err == CADB_OK && length > 0u) {
        err = cadb_stream_write(stream, data, length, cancel);
    }
    return err;
}

cadb_err_t cadb_sync_create(const cadb_sync_config_t *config,
                            cadb_sync_t **out_sync)
{
    cadb_sync_t *sync;

    if (config == NULL || out_sync == NULL || config->adb == NULL ||
        config->chunk_size > CADB_SYNC_MAX_CHUNK_SIZE) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_sync = NULL;

    sync = calloc(1, sizeof(*sync));
    if (sync == NULL) {
        return CADB_ERR_NO_MEMORY;
    }

    sync->config = *config;
    if (sync->config.chunk_size == 0u) {
        sync->config.chunk_size = CADB_SYNC_MAX_CHUNK_SIZE;
    }

    *out_sync = sync;
    return CADB_OK;
}

void cadb_sync_destroy(cadb_sync_t *sync)
{
    free(sync);
}

cadb_err_t cadb_sync_remove_remote(cadb_sync_t *sync, const char *remote_path,
                                   const cadb_cancel_t *cancel)
{
    char command[1200];
    cadb_shell_v2_result_t result = {0};
    cadb_err_t err;

    if (sync == NULL || !cadb_is_safe_remote_path(remote_path)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (snprintf(command, sizeof(command), "rm -f -- %s", remote_path) >=
        (int)sizeof(command)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    err = cadb_exec_shell_v2(sync->config.adb, command, NULL, 0u, NULL, 0u,
                             &result, cancel);
    if (err != CADB_OK) {
        return err;
    }
    if (result.exit_code < 0) {
        return CADB_ERR_PROTOCOL;
    }
    return result.exit_code == 0 ? CADB_OK : CADB_ERR_COMMAND_FAILED;
}

cadb_err_t cadb_sync_push_file_with_progress_ex(
    cadb_sync_t *sync, const char *local_path, const char *remote_path,
    uint32_t mode, cadb_progress_fn extra_progress,
    void *extra_progress_context, const cadb_cancel_t *cancel,
    cadb_err_t *out_cleanup_result, bool *out_cleanup_attempted)
{
    FILE *file = NULL;
    uint8_t *buffer = NULL;
    cadb_stream_t *stream = NULL;
    cadb_err_t err = CADB_OK;
    long file_size;
    size_t path_len;
    cadb_progress_t progress = {0};

    if (out_cleanup_result != NULL) {
        *out_cleanup_result = CADB_OK;
    }
    if (out_cleanup_attempted != NULL) {
        *out_cleanup_attempted = false;
    }

    if (sync == NULL || local_path == NULL ||
        !cadb_is_safe_remote_path(remote_path)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    path_len = strlen(remote_path);
    if (path_len > CADB_MAX_PAYLOAD - 16u) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }

    file = fopen(local_path, "rb");
    if (file == NULL) {
        return CADB_ERR_IO;
    }
    if (fseek(file, 0, SEEK_END) != 0 || (file_size = ftell(file)) < 0 ||
        (uint64_t)file_size > UINT32_MAX || fseek(file, 0, SEEK_SET) != 0) {
        err = CADB_ERR_IO;
        goto cleanup;
    }

    progress.total_bytes = (uint64_t)file_size;
    buffer = malloc(sync->config.chunk_size);
    if (buffer == NULL) {
        err = CADB_ERR_NO_MEMORY;
        goto cleanup;
    }

    err = cadb_open_stream(sync->config.adb, "sync:", cancel, &stream);
    if (err != CADB_OK) {
        goto cleanup;
    }

    {
        char mode_text[16];
        int mode_len = snprintf(mode_text, sizeof(mode_text), "%u",
                                (unsigned int)mode);
        size_t arg_len;
        uint8_t *arg;

        if (mode_len <= 0 || (size_t)mode_len >= sizeof(mode_text)) {
            err = CADB_ERR_INVALID_ARGUMENT;
            goto cleanup;
        }
        arg_len = path_len + 1u + (size_t)mode_len;
        arg = malloc(arg_len);
        if (arg == NULL) {
            err = CADB_ERR_NO_MEMORY;
            goto cleanup;
        }
        memcpy(arg, remote_path, path_len);
        arg[path_len] = ',';
        memcpy(arg + path_len + 1u, mode_text, (size_t)mode_len);
        err = send_sync_record(stream, "SEND", arg, (uint32_t)arg_len, cancel);
        free(arg);
    }

    while (err == CADB_OK) {
        size_t n = fread(buffer, 1u, sync->config.chunk_size, file);
        if (n > 0u) {
            err = send_sync_record(stream, "DATA", buffer, (uint32_t)n, cancel);
            if (err != CADB_OK) {
                break;
            }
            progress.completed_bytes += n;
            progress.percent = progress.total_bytes > 0u
                                   ? (uint32_t)(progress.completed_bytes *
                                                100u / progress.total_bytes)
                                   : 100u;
            if (sync->config.progress != NULL) {
                err = sync->config.progress(sync->config.progress_context,
                                            &progress);
            }
            if (err == CADB_OK && extra_progress != NULL) {
                err = extra_progress(extra_progress_context, &progress);
            }
        } else {
            if (ferror(file) != 0) {
                err = CADB_ERR_IO;
            }
            break;
        }
    }

    if (err == CADB_OK) {
        uint8_t done[8] = {'D', 'O', 'N', 'E', 0u, 0u, 0u, 0u};

        cadb_store_le32(done + 4, (uint32_t)file_size);
        err = cadb_stream_write(stream, done, sizeof(done), cancel);
    }

    if (err == CADB_OK) {
        uint8_t reply[8];
        size_t reply_len = 0;

        err = cadb_stream_read(stream, reply, sizeof(reply), &reply_len,
                               cancel);
        if (err == CADB_OK &&
            (reply_len < 8u || memcmp(reply, "OKAY", 4) != 0)) {
            err = CADB_ERR_IO;
        }
    }

cleanup:
    if (stream != NULL) {
        cadb_stream_close(stream);
    }
    if (file != NULL) {
        (void)fclose(file);
    }
    free(buffer);

    if (err != CADB_OK && cadb_is_safe_remote_path(remote_path)) {
        cadb_err_t original = err;
        cadb_err_t cleanup_err;
        if (out_cleanup_attempted != NULL) {
            *out_cleanup_attempted = true;
        }
        cleanup_err = cadb_sync_remove_remote(sync, remote_path, NULL);
        if (out_cleanup_result != NULL) {
            *out_cleanup_result = cleanup_err;
        }
        err = original;
    }
    return err;
}

cadb_err_t cadb_sync_push_file_with_progress(
    cadb_sync_t *sync, const char *local_path, const char *remote_path,
    uint32_t mode, cadb_progress_fn extra_progress,
    void *extra_progress_context, const cadb_cancel_t *cancel)
{
    return cadb_sync_push_file_with_progress_ex(
        sync, local_path, remote_path, mode, extra_progress,
        extra_progress_context, cancel, NULL, NULL);
}

cadb_err_t cadb_sync_push_file(cadb_sync_t *sync, const char *local_path,
                               const char *remote_path, uint32_t mode,
                               const cadb_cancel_t *cancel)
{
    return cadb_sync_push_file_with_progress(sync, local_path, remote_path,
                                             mode, NULL, NULL, cancel);
}

cadb_err_t cadb_sync_push_bytes(
    cadb_sync_t *sync, const uint8_t *data, size_t length,
    const char *remote_path, uint32_t mode, const cadb_cancel_t *cancel,
    cadb_err_t *out_cleanup_result, bool *out_cleanup_attempted)
{
    cadb_stream_t *stream = NULL;
    cadb_err_t err = CADB_OK;
    size_t offset = 0u;
    size_t path_len;
    cadb_progress_t progress = {0};

    if (out_cleanup_result != NULL) *out_cleanup_result = CADB_OK;
    if (out_cleanup_attempted != NULL) *out_cleanup_attempted = false;
    if (sync == NULL || data == NULL || length == 0u || length > UINT32_MAX ||
        !cadb_is_safe_remote_path(remote_path)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    path_len = strlen(remote_path);
    if (path_len > CADB_MAX_PAYLOAD - 16u) return CADB_ERR_INVALID_ARGUMENT;
    if (cadb_cancel_is_triggered(cancel)) return CADB_ERR_CANCELLED;

    err = cadb_open_stream(sync->config.adb, "sync:", cancel, &stream);
    if (err != CADB_OK) goto cleanup;
    {
        char mode_text[16];
        int mode_len = snprintf(mode_text, sizeof(mode_text), "%u",
                                (unsigned int)mode);
        size_t arg_len;
        uint8_t *arg;
        if (mode_len <= 0 || (size_t)mode_len >= sizeof(mode_text)) {
            err = CADB_ERR_INVALID_ARGUMENT;
            goto cleanup;
        }
        arg_len = path_len + 1u + (size_t)mode_len;
        arg = malloc(arg_len);
        if (arg == NULL) {
            err = CADB_ERR_NO_MEMORY;
            goto cleanup;
        }
        memcpy(arg, remote_path, path_len);
        arg[path_len] = ',';
        memcpy(arg + path_len + 1u, mode_text, (size_t)mode_len);
        err = send_sync_record(stream, "SEND", arg, (uint32_t)arg_len, cancel);
        free(arg);
    }
    progress.total_bytes = length;
    while (err == CADB_OK && offset < length) {
        size_t n = length - offset;
        if (n > sync->config.chunk_size) n = sync->config.chunk_size;
        err = send_sync_record(stream, "DATA", data + offset, (uint32_t)n,
                               cancel);
        if (err != CADB_OK) break;
        offset += n;
        progress.completed_bytes = offset;
        progress.percent = (uint32_t)((uint64_t)offset * 100u / length);
        if (sync->config.progress != NULL)
            err = sync->config.progress(sync->config.progress_context,
                                        &progress);
    }
    if (err == CADB_OK) {
        uint8_t done[8] = {'D', 'O', 'N', 'E', 0u, 0u, 0u, 0u};
        cadb_store_le32(done + 4, (uint32_t)length);
        err = cadb_stream_write(stream, done, sizeof(done), cancel);
    }
    if (err == CADB_OK) {
        uint8_t reply[8];
        size_t reply_len = 0u;
        err = cadb_stream_read(stream, reply, sizeof(reply), &reply_len, cancel);
        if (err == CADB_OK &&
            (reply_len < 8u || memcmp(reply, "OKAY", 4u) != 0))
            err = CADB_ERR_IO;
    }

cleanup:
    if (stream != NULL) cadb_stream_close(stream);
    if (err != CADB_OK && cadb_is_safe_remote_path(remote_path)) {
        cadb_err_t original = err;
        cadb_err_t cleanup_err;
        if (out_cleanup_attempted != NULL) *out_cleanup_attempted = true;
        cleanup_err = cadb_sync_remove_remote(sync, remote_path, NULL);
        if (out_cleanup_result != NULL) *out_cleanup_result = cleanup_err;
        err = original;
    }
    return err;
}

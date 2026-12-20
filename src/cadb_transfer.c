/* SPDX-License-Identifier: MIT */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#define _FILE_OFFSET_BITS 64
#endif

#include "cadb/transfer.h"
#include "cadb_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#define TRANSFER_IO_CHUNK (64u * 1024u)
#define TAR_BLOCK 512u
#define MODE_TYPE_MASK 0170000u
#define MODE_DIRECTORY 0040000u
#define MODE_REGULAR 0100000u
#define MODE_LINK 0120000u

typedef struct transfer_ctx {
    cadb_t *adb;
    cadb_transfer_options_t options;
    const cadb_cancel_t *cancel;
    cadb_transfer_result_t *result;
    uint64_t progress_completed;
    uint64_t progress_total;
    uint64_t sync_base;
} transfer_ctx_t;

static cadb_err_t report_progress(transfer_ctx_t *ctx, uint64_t completed,
                                  uint64_t total)
{
    cadb_progress_t progress;

    ctx->progress_completed = completed;
    ctx->progress_total = total;
    if (ctx->options.progress == NULL) {
        return CADB_OK;
    }
    progress.completed_bytes = completed;
    progress.total_bytes = total;
    progress.percent =
        total > 0u ? (uint32_t)(completed * 100u / total) : 0u;
    if (progress.percent > 100u) {
        progress.percent = 100u;
    }
    return ctx->options.progress(ctx->options.progress_context, &progress);
}

static char *dup_range(const char *text, size_t length)
{
    char *copy = malloc(length + 1u);

    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static char *dup_str(const char *text)
{
    return dup_range(text, strlen(text));
}

static char *join_path(const char *base, const char *name)
{
    size_t base_length = strlen(base);
    size_t name_length = strlen(name);
    bool slash = base_length == 0u || base[base_length - 1u] == '/';
    char *joined = malloc(base_length + (slash ? 0u : 1u) + name_length + 1u);

    if (joined == NULL) {
        return NULL;
    }
    memcpy(joined, base, base_length);
    if (!slash) {
        joined[base_length++] = '/';
    }
    memcpy(joined + base_length, name, name_length + 1u);
    return joined;
}

static char *with_suffix(const char *path, const char *suffix)
{
    size_t length = strlen(path);
    size_t suffix_length = strlen(suffix);
    char *out = malloc(length + suffix_length + 1u);

    if (out == NULL) {
        return NULL;
    }
    memcpy(out, path, length);
    memcpy(out + length, suffix, suffix_length + 1u);
    return out;
}

/* Parent of an absolute remote path; "/" when the parent is the root. */
static char *remote_parent(const char *path)
{
    const char *slash = strrchr(path, '/');

    if (slash == NULL || slash == path) {
        return dup_str("/");
    }
    return dup_range(path, (size_t)(slash - path));
}

static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');
    const char *base = path;

    if (slash != NULL && slash + 1 > base) {
        base = slash + 1;
    }
    if (backslash != NULL && backslash + 1 > base) {
        base = backslash + 1;
    }
    return base;
}

/* Parent of a local path, or "." when there is no directory part. */
static char *local_parent(const char *path)
{
    const char *base = path_basename(path);
    size_t length;

    if (base == path) {
        return dup_str(".");
    }
    length = (size_t)(base - path);
    while (length > 1u && (path[length - 1u] == '/' ||
                           path[length - 1u] == '\\')) {
        length--;
    }
    return dup_range(path, length);
}

typedef struct local_info {
    bool exists;
    bool is_dir;
    bool is_file;
    bool is_link;
    uint64_t size;
    uint32_t mode;
    int64_t mtime;
} local_info_t;

static void local_stat(const char *path, bool follow_link, local_info_t *info)
{
    memset(info, 0, sizeof(*info));
    info->mode = 0644u;
#if defined(_WIN32)
    {
        WIN32_FILE_ATTRIBUTE_DATA data;

        (void)follow_link;
        if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data)) {
            return;
        }
        info->exists = true;
        info->is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        info->is_link =
            (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        info->is_file = !info->is_dir;
        info->size = ((uint64_t)data.nFileSizeHigh << 32) |
                     (uint64_t)data.nFileSizeLow;
        info->mode = info->is_dir ? 0755u : 0644u;
    }
#else
    {
        struct stat st;
        int rc = follow_link ? stat(path, &st) : lstat(path, &st);

        if (rc != 0) {
            return;
        }
        info->exists = true;
        info->is_dir = S_ISDIR(st.st_mode);
        info->is_file = S_ISREG(st.st_mode);
        info->is_link = S_ISLNK(st.st_mode);
        info->size = st.st_size > 0 ? (uint64_t)st.st_size : 0u;
        info->mode = (uint32_t)st.st_mode & 0777u;
        info->mtime = (int64_t)st.st_mtime;
    }
#endif
}

static cadb_err_t mkdir_one_local(const char *path)
{
    local_info_t info;

    local_stat(path, true, &info);
    if (info.exists) {
        return info.is_dir ? CADB_OK : CADB_ERR_IO;
    }
#if defined(_WIN32)
    return CreateDirectoryA(path, NULL) ? CADB_OK : CADB_ERR_IO;
#else
    return mkdir(path, 0777) == 0 ? CADB_OK : CADB_ERR_IO;
#endif
}

static cadb_err_t mkdir_p_local(const char *path)
{
    char *copy;
    size_t i;
    size_t length;
    cadb_err_t err = CADB_OK;

    if (path == NULL || path[0] == '\0' || strcmp(path, ".") == 0) {
        return CADB_OK;
    }
    copy = dup_str(path);
    if (copy == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    length = strlen(copy);
    for (i = 1u; i <= length; ++i) {
        if (copy[i] == '/' || copy[i] == '\\' || copy[i] == '\0') {
            char saved = copy[i];

            copy[i] = '\0';
            if (copy[0] != '\0' && strcmp(copy, ".") != 0 &&
                !(length >= 2u && copy[1] == ':' && i == 2u)) {
                err = mkdir_one_local(copy);
                if (err != CADB_OK) {
                    break;
                }
            }
            copy[i] = saved;
        }
    }
    free(copy);
    return err;
}

static cadb_err_t rename_local(const char *from, const char *to)
{
#if defined(_WIN32)
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING)
               ? CADB_OK
               : CADB_ERR_IO;
#else
    return rename(from, to) == 0 ? CADB_OK : CADB_ERR_IO;
#endif
}

static cadb_err_t truncate_local(const char *path, uint64_t size)
{
    FILE *file = fopen(path, "ab");
    cadb_err_t err = CADB_OK;

    if (file == NULL) {
        return CADB_ERR_IO;
    }
    if (fclose(file) != 0) {
        return CADB_ERR_IO;
    }
#if defined(_WIN32)
    {
        HANDLE handle = CreateFileA(path, GENERIC_WRITE, 0, NULL,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                    NULL);
        LARGE_INTEGER offset;

        if (handle == INVALID_HANDLE_VALUE) {
            return CADB_ERR_IO;
        }
        offset.QuadPart = (LONGLONG)size;
        if (!SetFilePointerEx(handle, offset, NULL, FILE_BEGIN) ||
            !SetEndOfFile(handle)) {
            err = CADB_ERR_IO;
        }
        CloseHandle(handle);
    }
#else
    if (truncate(path, (off_t)size) != 0) {
        err = CADB_ERR_IO;
    }
#endif
    return err;
}

static void apply_local_mode_mtime(const char *path, uint32_t mode,
                                   int64_t mtime)
{
#if defined(_WIN32)
    (void)path;
    (void)mode;
    (void)mtime;
#else
    if (mode != 0u) {
        (void)chmod(path, (mode_t)(mode & 0777u));
    }
    if (mtime > 0) {
        struct timespec times[2];

        times[0].tv_sec = (time_t)mtime;
        times[0].tv_nsec = 0;
        times[1] = times[0];
        (void)utimensat(AT_FDCWD, path, times, 0);
    }
#endif
}

/* Lists one local directory. Caller frees each name and the array. */
static cadb_err_t list_local_dir(const char *path, char ***out_names,
                                 size_t *out_count)
{
    char **names = NULL;
    size_t count = 0u;
    size_t capacity = 0u;
    cadb_err_t err = CADB_OK;

    *out_names = NULL;
    *out_count = 0u;
#if defined(_WIN32)
    {
        char *pattern = join_path(path, "*");
        WIN32_FIND_DATAA found;
        HANDLE handle;

        if (pattern == NULL) {
            return CADB_ERR_NO_MEMORY;
        }
        handle = FindFirstFileA(pattern, &found);
        free(pattern);
        if (handle == INVALID_HANDLE_VALUE) {
            return CADB_ERR_IO;
        }
        do {
            if (strcmp(found.cFileName, ".") != 0 &&
                strcmp(found.cFileName, "..") != 0) {
                if (count == capacity) {
                    size_t grown = capacity > 0u ? capacity * 2u : 16u;
                    char **next = realloc(names, grown * sizeof(*next));

                    if (next == NULL) {
                        err = CADB_ERR_NO_MEMORY;
                        break;
                    }
                    names = next;
                    capacity = grown;
                }
                names[count] = dup_str(found.cFileName);
                if (names[count] == NULL) {
                    err = CADB_ERR_NO_MEMORY;
                    break;
                }
                count++;
            }
        } while (FindNextFileA(handle, &found));
        FindClose(handle);
    }
#else
    {
        DIR *dir = opendir(path);
        struct dirent *entry;

        if (dir == NULL) {
            return CADB_ERR_IO;
        }
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            if (count == capacity) {
                size_t grown = capacity > 0u ? capacity * 2u : 16u;
                char **next = realloc(names, grown * sizeof(*next));

                if (next == NULL) {
                    err = CADB_ERR_NO_MEMORY;
                    break;
                }
                names = next;
                capacity = grown;
            }
            names[count] = dup_str(entry->d_name);
            if (names[count] == NULL) {
                err = CADB_ERR_NO_MEMORY;
                break;
            }
            count++;
        }
        closedir(dir);
    }
#endif
    if (err != CADB_OK) {
        size_t i;

        for (i = 0u; i < count; ++i) {
            free(names[i]);
        }
        free(names);
        return err;
    }
    *out_names = names;
    *out_count = count;
    return CADB_OK;
}

static void free_names(char **names, size_t count)
{
    size_t i;

    for (i = 0u; i < count; ++i) {
        free(names[i]);
    }
    free(names);
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* ------------------------------------------------------------------ */
/* Shell v2 streaming                                                  */
/* ------------------------------------------------------------------ */

#define SHELL_V2_CLOSE_STDIN 4u

typedef cadb_err_t (*producer_fn)(void *context, uint8_t *buffer,
                                  size_t capacity, size_t *out_length);
typedef cadb_err_t (*consumer_fn)(void *context, const uint8_t *data,
                                  size_t length);

typedef struct shell_stream_state {
    consumer_fn consumer;
    void *consumer_context;
    uint8_t header[5];
    size_t header_have;
    uint32_t payload_remaining;
    uint8_t record_id;
    bool in_payload;
    int exit_code;
    char stderr_text[512];
    size_t stderr_length;
} shell_stream_state_t;

static cadb_err_t shell_feed(shell_stream_state_t *state, const uint8_t *data,
                             size_t length)
{
    size_t offset = 0u;

    while (offset < length) {
        if (!state->in_payload) {
            size_t take = 5u - state->header_have;

            if (take > length - offset) {
                take = length - offset;
            }
            memcpy(state->header + state->header_have, data + offset, take);
            state->header_have += take;
            offset += take;
            if (state->header_have == 5u) {
                state->record_id = state->header[0];
                state->payload_remaining = cadb_load_le32(state->header + 1);
                state->header_have = 0u;
                state->in_payload = true;
                if (state->payload_remaining > 64u * 1024u * 1024u) {
                    return CADB_ERR_PROTOCOL;
                }
            }
            continue;
        }
        if (state->payload_remaining == 0u) {
            state->in_payload = false;
            continue;
        }
        {
            size_t take = state->payload_remaining;

            if (take > length - offset) {
                take = length - offset;
            }
            if (state->record_id == CADB_SHELL_V2_STDOUT &&
                state->consumer != NULL) {
                cadb_err_t err = state->consumer(state->consumer_context,
                                                 data + offset, take);

                if (err != CADB_OK) {
                    return err;
                }
            } else if (state->record_id == CADB_SHELL_V2_STDERR) {
                size_t room = sizeof(state->stderr_text) - 1u -
                              state->stderr_length;
                size_t copy = take < room ? take : room;

                memcpy(state->stderr_text + state->stderr_length,
                       data + offset, copy);
                state->stderr_length += copy;
                state->stderr_text[state->stderr_length] = '\0';
            } else if (state->record_id == CADB_SHELL_V2_EXIT && take >= 1u) {
                state->exit_code = data[offset];
            }
            state->payload_remaining -= (uint32_t)take;
            offset += take;
            if (state->payload_remaining == 0u) {
                state->in_payload = false;
            }
        }
    }
    return CADB_OK;
}

/**
 * Runs a shell v2 command, streaming producer bytes to its stdin
 * (NULL producer sends immediate close-stdin) and stdout bytes to the
 * consumer (NULL discards). Returns CADB_OK when the exchange
 * completed; the exit code is reported separately. Note the producer
 * runs to completion before stdout is drained, which suits the
 * transfer commands used here (tar extract / cat produce little
 * output); stdout-heavy commands use a NULL producer.
 */
static cadb_err_t run_shell_stream(transfer_ctx_t *ctx, const char *command,
                                   producer_fn producer,
                                   void *producer_context,
                                   consumer_fn consumer,
                                   void *consumer_context, int *out_exit)
{
    char *service;
    size_t service_length = strlen(command) + 10u;
    cadb_stream_t *stream = NULL;
    shell_stream_state_t state;
    uint8_t *buffer = NULL;
    cadb_err_t err;

    *out_exit = -1;
    service = malloc(service_length);
    buffer = malloc(TRANSFER_IO_CHUNK + 5u);
    if (service == NULL || buffer == NULL) {
        free(service);
        free(buffer);
        return CADB_ERR_NO_MEMORY;
    }
    (void)snprintf(service, service_length, "shell,v2:%s", command);
    err = cadb_open_stream(ctx->adb, service, ctx->cancel, &stream);
    free(service);
    if (err != CADB_OK) {
        free(buffer);
        return err;
    }

    if (producer != NULL) {
        for (;;) {
            size_t produced = 0u;

            if (cadb_cancel_is_triggered(ctx->cancel)) {
                err = CADB_ERR_CANCELLED;
                break;
            }
            err = producer(producer_context, buffer + 5, TRANSFER_IO_CHUNK,
                           &produced);
            if (err != CADB_OK || produced == 0u) {
                break;
            }
            buffer[0] = (uint8_t)CADB_SHELL_V2_STDIN;
            cadb_store_le32(buffer + 1, (uint32_t)produced);
            err = cadb_stream_write(stream, buffer, produced + 5u,
                                    ctx->cancel);
            if (err != CADB_OK) {
                break;
            }
        }
    }
    /* Only stdin-consuming commands get a close-stdin record: a
     * stdout-only command (tar -cf, dd) may exit and close the stream
     * before we could write it. */
    if (err == CADB_OK && producer != NULL) {
        uint8_t close_record[5];

        close_record[0] = (uint8_t)SHELL_V2_CLOSE_STDIN;
        cadb_store_le32(close_record + 1, 0u);
        err = cadb_stream_write(stream, close_record, sizeof(close_record),
                                ctx->cancel);
    }

    memset(&state, 0, sizeof(state));
    state.consumer = consumer;
    state.consumer_context = consumer_context;
    state.exit_code = -1;
    while (err == CADB_OK) {
        size_t got = 0u;

        err = cadb_stream_read(stream, buffer, TRANSFER_IO_CHUNK, &got,
                               ctx->cancel);
        if (err != CADB_OK) {
            break;
        }
        if (got == 0u) {
            break;
        }
        err = shell_feed(&state, buffer, got);
    }
    cadb_stream_close(stream);
    free(buffer);
    if (err == CADB_OK) {
        if (state.exit_code < 0) {
            return CADB_ERR_PROTOCOL;
        }
        *out_exit = state.exit_code;
        if (state.exit_code != 0 &&
            (strstr(state.stderr_text, "Permission denied") != NULL ||
             strstr(state.stderr_text, "permission denied") != NULL ||
             strstr(state.stderr_text, "Operation not permitted") != NULL)) {
            return CADB_ERR_PERMISSION_DENIED;
        }
    }
    return err;
}

static cadb_err_t run_simple_shell(transfer_ctx_t *ctx, const char *command)
{
    cadb_shell_v2_result_t result = {0};
    cadb_err_t err = cadb_exec_shell_v2(ctx->adb, command, NULL, 0u, NULL, 0u,
                                        &result, ctx->cancel);

    if (err != CADB_OK) {
        return err;
    }
    if (result.exit_code < 0) {
        return CADB_ERR_PROTOCOL;
    }
    return result.exit_code == 0 ? CADB_OK : CADB_ERR_COMMAND_FAILED;
}

static bool probe_shell(transfer_ctx_t *ctx, const char *command)
{
    return run_simple_shell(ctx, command) == CADB_OK;
}

static cadb_err_t mkdir_p_remote(transfer_ctx_t *ctx, const char *path)
{
    char *command;
    size_t length;
    cadb_err_t err;

    if (strcmp(path, "/") == 0) {
        return CADB_OK;
    }
    length = strlen(path) + 16u;
    command = malloc(length);
    if (command == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    (void)snprintf(command, length, "mkdir -p -- %s", path);
    err = run_simple_shell(ctx, command);
    free(command);
    return err;
}

/* ------------------------------------------------------------------ */
/* SYNC fallback                                                       */
/* ------------------------------------------------------------------ */

static cadb_err_t sync_progress_adapter(void *context,
                                        const cadb_progress_t *progress)
{
    transfer_ctx_t *ctx = context;

    return report_progress(ctx, ctx->sync_base + progress->completed_bytes,
                           ctx->progress_total);
}

static cadb_err_t make_sync(transfer_ctx_t *ctx, cadb_sync_t **out_sync)
{
    cadb_sync_config_t config;

    memset(&config, 0, sizeof(config));
    config.adb = ctx->adb;
    config.progress = sync_progress_adapter;
    config.progress_context = ctx;
    return cadb_sync_create(&config, out_sync);
}

static cadb_err_t push_sync_recursive(transfer_ctx_t *ctx, cadb_sync_t *sync,
                                      const char *local_path,
                                      const char *remote_path)
{
    local_info_t info;
    cadb_err_t err;

    local_stat(local_path, true, &info);
    if (!info.exists) {
        return CADB_ERR_IO;
    }
    if (cadb_cancel_is_triggered(ctx->cancel)) {
        return CADB_ERR_CANCELLED;
    }
    if (!info.is_dir) {
        uint32_t mode = ctx->options.mode != 0u ? ctx->options.mode : 0644u;

        err = cadb_sync_push_file(sync, local_path, remote_path, mode,
                                  ctx->cancel);
        if (err == CADB_OK) {
            ctx->sync_base += info.size;
            ctx->result->bytes_transferred += info.size;
            ctx->result->files_transferred++;
        }
        return err;
    }
    err = mkdir_p_remote(ctx, remote_path);
    if (err != CADB_OK) {
        return err;
    }
    {
        char **names = NULL;
        size_t count = 0u;
        size_t i;

        err = list_local_dir(local_path, &names, &count);
        if (err != CADB_OK) {
            return err;
        }
        qsort(names, count, sizeof(*names), compare_names);
        for (i = 0u; i < count && err == CADB_OK; ++i) {
            char *local_child = join_path(local_path, names[i]);
            char *remote_child = join_path(remote_path, names[i]);
            local_info_t child;

            if (local_child == NULL || remote_child == NULL) {
                err = CADB_ERR_NO_MEMORY;
            } else {
                local_stat(local_child, false, &child);
                if (child.exists && !child.is_link &&
                    (child.is_dir || child.is_file)) {
                    err = push_sync_recursive(ctx, sync, local_child,
                                              remote_child);
                }
            }
            free(local_child);
            free(remote_child);
        }
        free_names(names, count);
    }
    return err;
}

static cadb_err_t pull_sync_recursive(transfer_ctx_t *ctx, cadb_sync_t *sync,
                                      const char *remote_path,
                                      const char *local_path)
{
    cadb_sync_stat_t stat;
    cadb_err_t err;

    err = cadb_sync_stat(sync, remote_path, &stat, ctx->cancel);
    if (err != CADB_OK) {
        return err;
    }
    if (!stat.exists) {
        return CADB_ERR_IO;
    }
    if ((stat.mode & MODE_TYPE_MASK) != MODE_DIRECTORY) {
        if ((stat.mode & MODE_TYPE_MASK) != MODE_REGULAR &&
            (stat.mode & MODE_TYPE_MASK) != 0u) {
            return CADB_OK; /* links/devices are skipped */
        }
        {
            char *parent = local_parent(local_path);

            if (parent == NULL) {
                return CADB_ERR_NO_MEMORY;
            }
            err = mkdir_p_local(parent);
            free(parent);
            if (err != CADB_OK) {
                return err;
            }
        }
        err = cadb_sync_pull_file(sync, remote_path, local_path, ctx->cancel);
        if (err == CADB_OK) {
            ctx->sync_base += stat.size;
            ctx->result->bytes_transferred += stat.size;
            ctx->result->files_transferred++;
        }
        return err;
    }
    err = mkdir_p_local(local_path);
    if (err != CADB_OK) {
        return err;
    }
    {
        cadb_sync_entry_t *entries =
            malloc(CADB_SYNC_LIST_MAX_LIMIT * sizeof(*entries));
        size_t count = 0u;
        bool truncated = false;
        size_t i;

        if (entries == NULL) {
            return CADB_ERR_NO_MEMORY;
        }
        err = cadb_sync_list(sync, remote_path, entries,
                             CADB_SYNC_LIST_MAX_LIMIT, &count, &truncated,
                             ctx->cancel);
        if (err == CADB_OK && truncated) {
            err = CADB_ERR_NOT_SUPPORTED;
        }
        for (i = 0u; i < count && err == CADB_OK; ++i) {
            char *remote_child;
            char *local_child;

            if (entries[i].name_truncated ||
                strcmp(entries[i].name, ".") == 0 ||
                strcmp(entries[i].name, "..") == 0) {
                continue;
            }
            remote_child = join_path(remote_path, entries[i].name);
            local_child = join_path(local_path, entries[i].name);
            if (remote_child == NULL || local_child == NULL) {
                err = CADB_ERR_NO_MEMORY;
            } else {
                err = pull_sync_recursive(ctx, sync, remote_child,
                                          local_child);
            }
            free(remote_child);
            free(local_child);
        }
        free(entries);
    }
    return err;
}

static cadb_err_t run_sync_transfer(transfer_ctx_t *ctx, bool is_push,
                                    const char *local_path,
                                    const char *remote_path)
{
    cadb_sync_t *sync = NULL;
    cadb_err_t err = make_sync(ctx, &sync);

    if (err != CADB_OK) {
        return err;
    }
    ctx->sync_base = 0u;
    if (is_push) {
        err = push_sync_recursive(ctx, sync, local_path, remote_path);
    } else {
        err = pull_sync_recursive(ctx, sync, remote_path, local_path);
    }
    cadb_sync_destroy(sync);
    if (err == CADB_OK) {
        ctx->result->method_used = CADB_TRANSFER_USED_SYNC;
        if (ctx->result->total_bytes == 0u) {
            ctx->result->total_bytes = ctx->result->bytes_transferred;
        }
    }
    return err;
}

/* ------------------------------------------------------------------ */
/* ustar writer (push)                                                 */
/* ------------------------------------------------------------------ */

typedef struct tar_entry {
    char *local_path;
    char *arcname;
    bool is_dir;
    uint64_t size;
    uint32_t mode;
    int64_t mtime;
} tar_entry_t;

typedef struct tar_entry_list {
    tar_entry_t *entries;
    size_t count;
    size_t capacity;
    uint64_t total_bytes;
    uint32_t files;
} tar_entry_list_t;

static void free_tar_entries(tar_entry_list_t *list)
{
    size_t i;

    for (i = 0u; i < list->count; ++i) {
        free(list->entries[i].local_path);
        free(list->entries[i].arcname);
    }
    free(list->entries);
    memset(list, 0, sizeof(*list));
}

/* ustar name (100) + prefix (155) split at a '/'. */
static bool ustar_name_fits(const char *name)
{
    size_t length = strlen(name);
    size_t i;

    if (length <= 100u) {
        return true;
    }
    for (i = 1u; i < length; ++i) {
        if (name[i] == '/' && i <= 155u && length - i - 1u <= 100u &&
            length - i - 1u > 0u) {
            return true;
        }
    }
    return false;
}

static cadb_err_t add_tar_entry(tar_entry_list_t *list, const char *local_path,
                                const char *arcname, const local_info_t *info,
                                uint32_t file_mode)
{
    tar_entry_t *entry;

    if (!ustar_name_fits(arcname) || info->size > 077777777777ull) {
        return CADB_ERR_NOT_SUPPORTED;
    }
    if (list->count == list->capacity) {
        size_t grown = list->capacity > 0u ? list->capacity * 2u : 32u;
        tar_entry_t *next = realloc(list->entries, grown * sizeof(*next));

        if (next == NULL) {
            return CADB_ERR_NO_MEMORY;
        }
        list->entries = next;
        list->capacity = grown;
    }
    entry = &list->entries[list->count];
    memset(entry, 0, sizeof(*entry));
    entry->local_path = dup_str(local_path);
    entry->arcname = dup_str(arcname);
    if (entry->local_path == NULL || entry->arcname == NULL) {
        free(entry->local_path);
        free(entry->arcname);
        return CADB_ERR_NO_MEMORY;
    }
    entry->is_dir = info->is_dir;
    entry->size = info->is_dir ? 0u : info->size;
    entry->mode = info->is_dir ? (info->mode != 0u ? info->mode : 0755u)
                               : file_mode;
    entry->mtime = info->mtime;
    list->count++;
    if (!info->is_dir) {
        list->total_bytes += info->size;
        list->files++;
    }
    return CADB_OK;
}

static cadb_err_t collect_tar_dir(tar_entry_list_t *list,
                                  const char *local_dir, const char *arc_prefix,
                                  uint32_t file_mode)
{
    char **names = NULL;
    size_t count = 0u;
    size_t i;
    cadb_err_t err = list_local_dir(local_dir, &names, &count);

    if (err != CADB_OK) {
        return err;
    }
    qsort(names, count, sizeof(*names), compare_names);
    for (i = 0u; i < count && err == CADB_OK; ++i) {
        char *local_child = join_path(local_dir, names[i]);
        char *arc_child = arc_prefix[0] != '\0'
                              ? join_path(arc_prefix, names[i])
                              : dup_str(names[i]);
        local_info_t info;

        if (local_child == NULL || arc_child == NULL) {
            err = CADB_ERR_NO_MEMORY;
        } else {
            local_stat(local_child, false, &info);
            if (info.exists && !info.is_link &&
                (info.is_dir || info.is_file)) {
                err = add_tar_entry(list, local_child, arc_child, &info,
                                    file_mode);
                if (err == CADB_OK && info.is_dir) {
                    err = collect_tar_dir(list, local_child, arc_child,
                                          file_mode);
                }
            }
        }
        free(local_child);
        free(arc_child);
    }
    free_names(names, count);
    return err;
}

static void tar_octal(uint8_t *field, size_t width, uint64_t value)
{
    char text[32];
    size_t length;

    (void)snprintf(text, sizeof(text), "%0*llo", (int)(width - 1u),
                   (unsigned long long)value);
    length = strlen(text);
    if (length > width - 1u) {
        length = width - 1u;
    }
    memset(field, 0, width);
    memcpy(field, text, length);
}

static void tar_build_header(const tar_entry_t *entry,
                             uint8_t block[TAR_BLOCK])
{
    const char *name = entry->arcname;
    size_t length = strlen(name);
    uint32_t checksum = 0u;
    size_t i;

    memset(block, 0, TAR_BLOCK);
    if (length <= 100u) {
        memcpy(block, name, length);
    } else {
        size_t split = 0u;

        for (i = 1u; i < length; ++i) {
            if (name[i] == '/' && i <= 155u && length - i - 1u <= 100u &&
                length - i - 1u > 0u) {
                split = i;
                break;
            }
        }
        memcpy(block + 345, name, split);
        memcpy(block, name + split + 1u, length - split - 1u);
    }
    tar_octal(block + 100, 8u, entry->mode & 0777u);
    tar_octal(block + 108, 8u, 0u);
    tar_octal(block + 116, 8u, 0u);
    tar_octal(block + 124, 12u, entry->size);
    tar_octal(block + 136, 12u,
              entry->mtime > 0 ? (uint64_t)entry->mtime : 0u);
    memset(block + 148, ' ', 8u);
    block[156] = entry->is_dir ? (uint8_t)'5' : (uint8_t)'0';
    memcpy(block + 257, "ustar", 6u);
    memcpy(block + 263, "00", 2u);
    for (i = 0u; i < TAR_BLOCK; ++i) {
        checksum += block[i];
    }
    tar_octal(block + 148, 7u, checksum);
    block[155] = (uint8_t)' ';
}

typedef struct tar_writer {
    transfer_ctx_t *ctx;
    tar_entry_list_t *list;
    size_t index;
    int phase; /* 0 header, 1 data, 2 padding, 3 end blocks, 4 done */
    uint8_t block[TAR_BLOCK];
    size_t block_offset;
    size_t block_length;
    FILE *file;
    uint64_t remaining;
    uint64_t padding;
    uint64_t produced_payload;
} tar_writer_t;

static cadb_err_t tar_writer_produce(void *context, uint8_t *buffer,
                                     size_t capacity, size_t *out_length)
{
    tar_writer_t *writer = context;
    size_t filled = 0u;

    *out_length = 0u;
    while (filled < capacity) {
        if (writer->phase == 4) {
            break;
        }
        if (writer->block_offset < writer->block_length) {
            size_t take = writer->block_length - writer->block_offset;

            if (take > capacity - filled) {
                take = capacity - filled;
            }
            memcpy(buffer + filled, writer->block + writer->block_offset,
                   take);
            writer->block_offset += take;
            filled += take;
            continue;
        }
        if (writer->phase == 0) {
            tar_entry_t *entry;

            if (writer->index >= writer->list->count) {
                memset(writer->block, 0, TAR_BLOCK);
                writer->block_length = TAR_BLOCK;
                writer->block_offset = 0u;
                writer->phase = 3;
                writer->remaining = TAR_BLOCK; /* second zero block */
                continue;
            }
            entry = &writer->list->entries[writer->index];
            tar_build_header(entry, writer->block);
            writer->block_length = TAR_BLOCK;
            writer->block_offset = 0u;
            writer->remaining = entry->size;
            writer->padding =
                (TAR_BLOCK - (entry->size % TAR_BLOCK)) % TAR_BLOCK;
            if (!entry->is_dir && entry->size > 0u) {
                writer->file = fopen(entry->local_path, "rb");
                if (writer->file == NULL) {
                    return CADB_ERR_IO;
                }
            }
            writer->phase = 1;
            continue;
        }
        if (writer->phase == 1) {
            size_t want;
            size_t got;

            if (writer->remaining == 0u) {
                if (writer->file != NULL) {
                    (void)fclose(writer->file);
                    writer->file = NULL;
                }
                writer->phase = 2;
                continue;
            }
            want = capacity - filled;
            if ((uint64_t)want > writer->remaining) {
                want = (size_t)writer->remaining;
            }
            got = fread(buffer + filled, 1u, want, writer->file);
            if (got == 0u) {
                return CADB_ERR_IO;
            }
            filled += got;
            writer->remaining -= got;
            writer->produced_payload += got;
            {
                cadb_err_t err = report_progress(
                    writer->ctx, writer->produced_payload,
                    writer->list->total_bytes);

                if (err != CADB_OK) {
                    *out_length = filled;
                    return err;
                }
            }
            continue;
        }
        if (writer->phase == 2) {
            size_t take;

            if (writer->padding == 0u) {
                writer->index++;
                writer->phase = 0;
                continue;
            }
            take = capacity - filled;
            if ((uint64_t)take > writer->padding) {
                take = (size_t)writer->padding;
            }
            memset(buffer + filled, 0, take);
            filled += take;
            writer->padding -= take;
            continue;
        }
        /* phase 3: second zero block already queued via block buffer */
        if (writer->remaining > 0u) {
            memset(writer->block, 0, TAR_BLOCK);
            writer->block_length = TAR_BLOCK;
            writer->block_offset = 0u;
            writer->remaining = 0u;
            continue;
        }
        writer->phase = 4;
    }
    *out_length = filled;
    return CADB_OK;
}

static cadb_err_t push_tar(transfer_ctx_t *ctx, const char *local_path,
                           const char *remote_path, bool is_dir)
{
    tar_entry_list_t list;
    tar_writer_t writer;
    char *extract_dir = NULL;
    char *command = NULL;
    size_t command_length;
    int exit_code = -1;
    cadb_err_t err;
    uint32_t file_mode = ctx->options.mode != 0u ? ctx->options.mode : 0644u;

    memset(&list, 0, sizeof(list));
    if (is_dir) {
        err = collect_tar_dir(&list, local_path, "", file_mode);
        extract_dir = dup_str(remote_path);
    } else {
        local_info_t info;

        local_stat(local_path, true, &info);
        err = add_tar_entry(&list, local_path, path_basename(remote_path),
                            &info, file_mode);
        extract_dir = remote_parent(remote_path);
    }
    if (err == CADB_OK && extract_dir == NULL) {
        err = CADB_ERR_NO_MEMORY;
    }
    if (err == CADB_OK) {
        err = mkdir_p_remote(ctx, extract_dir);
    }
    if (err == CADB_OK) {
        command_length = strlen(extract_dir) + 24u;
        command = malloc(command_length);
        if (command == NULL) {
            err = CADB_ERR_NO_MEMORY;
        } else {
            (void)snprintf(command, command_length, "tar -xf - -C %s",
                           extract_dir);
            memset(&writer, 0, sizeof(writer));
            writer.ctx = ctx;
            writer.list = &list;
            err = run_shell_stream(ctx, command, tar_writer_produce, &writer,
                                   NULL, NULL, &exit_code);
            if (writer.file != NULL) {
                (void)fclose(writer.file);
            }
            if (err == CADB_OK && exit_code != 0) {
                err = CADB_ERR_COMMAND_FAILED;
            }
        }
    }
    if (err == CADB_OK) {
        ctx->result->method_used = CADB_TRANSFER_USED_TAR;
        ctx->result->bytes_transferred = list.total_bytes;
        ctx->result->total_bytes = list.total_bytes;
        ctx->result->files_transferred = list.files;
        err = report_progress(ctx, list.total_bytes, list.total_bytes);
    }
    free(command);
    free(extract_dir);
    free_tar_entries(&list);
    return err;
}

/* ------------------------------------------------------------------ */
/* ustar reader (pull)                                                 */
/* ------------------------------------------------------------------ */

typedef struct tar_reader {
    transfer_ctx_t *ctx;
    const char *dest_root; /* directory root, or exact file when single */
    bool single_file;
    uint8_t header[TAR_BLOCK];
    size_t header_have;
    uint64_t data_remaining;
    uint64_t padding;
    int phase; /* 0 header, 1 data, 2 padding, 3 done */
    FILE *file;
    char *dest_path;
    uint32_t mode;
    int64_t mtime;
    bool sink_memory;
    uint8_t *memory;
    size_t memory_length;
    size_t memory_capacity;
    char pending_type; /* 'L' or 'x' data being collected, else 0 */
    char *pending_name;
    uint64_t extracted_bytes;
    uint32_t files;
    bool saw_file;
} tar_reader_t;

static uint64_t tar_parse_octal(const uint8_t *field, size_t width, bool *ok)
{
    uint64_t value = 0u;
    size_t i = 0u;
    bool any = false;

    *ok = true;
    if ((field[0] & 0x80u) != 0u) {
        *ok = false; /* base-256 sizes are not supported */
        return 0u;
    }
    while (i < width && (field[i] == ' ' || field[i] == '\0')) {
        i++;
    }
    for (; i < width; ++i) {
        if (field[i] < '0' || field[i] > '7') {
            break;
        }
        value = value * 8u + (uint64_t)(field[i] - '0');
        any = true;
    }
    if (!any && i < width && field[i] != ' ' && field[i] != '\0') {
        *ok = false;
    }
    return value;
}

static bool tar_entry_name_safe(const char *name)
{
    const char *segment = name;
    const char *p;

    if (name[0] == '\0' || name[0] == '/') {
        return false;
    }
    for (p = name;; ++p) {
        if (*p == '\\' || *p == ':') {
            return false;
        }
        if (*p == '/' || *p == '\0') {
            size_t length = (size_t)(p - segment);

            if (length == 2u && segment[0] == '.' && segment[1] == '.') {
                return false;
            }
            if (*p == '\0') {
                return true;
            }
            segment = p + 1;
        }
    }
}

static cadb_err_t tar_reader_finish_entry(tar_reader_t *reader)
{
    cadb_err_t err = CADB_OK;

    if (reader->file != NULL) {
        if (fclose(reader->file) != 0) {
            err = CADB_ERR_IO;
        }
        reader->file = NULL;
        if (err == CADB_OK && reader->dest_path != NULL) {
            apply_local_mode_mtime(reader->dest_path, reader->mode,
                                   reader->mtime);
        }
    }
    free(reader->dest_path);
    reader->dest_path = NULL;
    if (reader->sink_memory) {
        reader->sink_memory = false;
        if (reader->pending_type == 'L') {
            free(reader->pending_name);
            reader->pending_name =
                dup_range((const char *)reader->memory, reader->memory_length);
            if (reader->pending_name == NULL) {
                err = CADB_ERR_NO_MEMORY;
            }
        } else if (reader->pending_type == 'x') {
            /* pax records: "<len> path=<name>\n" */
            const char *text = (const char *)reader->memory;
            const char *found = NULL;
            size_t i;

            for (i = 0u; i + 5u < reader->memory_length; ++i) {
                if (memcmp(text + i, " path=", 6u) == 0) {
                    found = text + i + 6u;
                    break;
                }
            }
            if (found != NULL) {
                const char *end = found;

                while ((size_t)(end - text) < reader->memory_length &&
                       *end != '\n') {
                    end++;
                }
                free(reader->pending_name);
                reader->pending_name =
                    dup_range(found, (size_t)(end - found));
                if (reader->pending_name == NULL) {
                    err = CADB_ERR_NO_MEMORY;
                }
            }
        }
        reader->pending_type = 0;
        reader->memory_length = 0u;
    }
    return err;
}

static cadb_err_t tar_reader_header(tar_reader_t *reader)
{
    const uint8_t *header = reader->header;
    char name[512];
    bool ok;
    uint64_t size;
    uint32_t checksum = 0u;
    uint64_t stored_checksum;
    size_t i;
    char type;
    const char *entry_name;

    for (i = 0u; i < TAR_BLOCK; ++i) {
        if (header[i] != 0u) {
            break;
        }
    }
    if (i == TAR_BLOCK) {
        reader->phase = 3;
        return CADB_OK;
    }
    for (i = 0u; i < TAR_BLOCK; ++i) {
        checksum += (i >= 148u && i < 156u) ? (uint32_t)' ' : header[i];
    }
    stored_checksum = tar_parse_octal(header + 148, 8u, &ok);
    if (!ok || stored_checksum != checksum) {
        return CADB_ERR_PROTOCOL;
    }
    size = tar_parse_octal(header + 124, 12u, &ok);
    if (!ok) {
        return CADB_ERR_NOT_SUPPORTED;
    }
    reader->mode = (uint32_t)tar_parse_octal(header + 100, 8u, &ok);
    reader->mtime = (int64_t)tar_parse_octal(header + 136, 12u, &ok);
    type = (char)header[156];

    if (reader->pending_name != NULL) {
        (void)snprintf(name, sizeof(name), "%s", reader->pending_name);
        free(reader->pending_name);
        reader->pending_name = NULL;
    } else if (memcmp(header + 257, "ustar", 5u) == 0 && header[345] != 0u) {
        char prefix[156];
        char short_name[101];

        memcpy(prefix, header + 345, 155u);
        prefix[155] = '\0';
        memcpy(short_name, header, 100u);
        short_name[100] = '\0';
        (void)snprintf(name, sizeof(name), "%s/%s", prefix, short_name);
    } else {
        memcpy(name, header, 100u);
        name[100] = '\0';
    }
    entry_name = name;
    while (strncmp(entry_name, "./", 2u) == 0) {
        entry_name += 2;
    }

    reader->data_remaining = size;
    reader->padding = (TAR_BLOCK - (size % TAR_BLOCK)) % TAR_BLOCK;
    reader->phase = 1;
    reader->sink_memory = false;
    reader->pending_type = 0;

    if (type == 'L' || type == 'x' || type == 'g') {
        if (size > 65536u) {
            return CADB_ERR_PROTOCOL;
        }
        reader->sink_memory = true;
        reader->pending_type = type == 'g' ? 0 : type;
        if (reader->memory_capacity < (size_t)size + 1u) {
            uint8_t *next = realloc(reader->memory, (size_t)size + 1u);

            if (next == NULL) {
                return CADB_ERR_NO_MEMORY;
            }
            reader->memory = next;
            reader->memory_capacity = (size_t)size + 1u;
        }
        reader->memory_length = 0u;
        return CADB_OK;
    }
    if (entry_name[0] == '\0' || strcmp(entry_name, ".") == 0) {
        return CADB_OK; /* archive root entry: skip its (empty) data */
    }
    if (!tar_entry_name_safe(entry_name)) {
        return CADB_ERR_PROTOCOL;
    }
    if (type == '5') {
        char *dest;
        cadb_err_t err;

        if (reader->single_file) {
            return CADB_OK;
        }
        dest = join_path(reader->dest_root, entry_name);
        if (dest == NULL) {
            return CADB_ERR_NO_MEMORY;
        }
        err = mkdir_p_local(dest);
        free(dest);
        return err;
    }
    if (type != '0' && type != '\0') {
        return CADB_OK; /* links/devices/fifos: skip data, create nothing */
    }
    {
        char *parent;
        cadb_err_t err;

        if (reader->single_file) {
            if (reader->saw_file) {
                return CADB_ERR_PROTOCOL;
            }
            reader->dest_path = dup_str(reader->dest_root);
        } else {
            reader->dest_path = join_path(reader->dest_root, entry_name);
        }
        if (reader->dest_path == NULL) {
            return CADB_ERR_NO_MEMORY;
        }
        parent = local_parent(reader->dest_path);
        if (parent == NULL) {
            return CADB_ERR_NO_MEMORY;
        }
        err = mkdir_p_local(parent);
        free(parent);
        if (err != CADB_OK) {
            return err;
        }
        reader->file = fopen(reader->dest_path, "wb");
        if (reader->file == NULL) {
            return CADB_ERR_IO;
        }
        reader->saw_file = true;
        reader->files++;
    }
    return CADB_OK;
}

static cadb_err_t tar_reader_consume(void *context, const uint8_t *data,
                                     size_t length)
{
    tar_reader_t *reader = context;
    size_t offset = 0u;

    while (offset < length) {
        if (reader->phase == 3) {
            return CADB_OK; /* trailing zero blocks/padding */
        }
        if (reader->phase == 0) {
            size_t take = TAR_BLOCK - reader->header_have;
            cadb_err_t err;

            if (take > length - offset) {
                take = length - offset;
            }
            memcpy(reader->header + reader->header_have, data + offset, take);
            reader->header_have += take;
            offset += take;
            if (reader->header_have == TAR_BLOCK) {
                reader->header_have = 0u;
                err = tar_reader_header(reader);
                if (err != CADB_OK) {
                    return err;
                }
            }
            continue;
        }
        if (reader->phase == 1) {
            size_t take;

            if (reader->data_remaining == 0u) {
                cadb_err_t err = tar_reader_finish_entry(reader);

                if (err != CADB_OK) {
                    return err;
                }
                reader->phase = 2;
                continue;
            }
            take = length - offset;
            if ((uint64_t)take > reader->data_remaining) {
                take = (size_t)reader->data_remaining;
            }
            if (reader->file != NULL) {
                if (fwrite(data + offset, 1u, take, reader->file) != take) {
                    return CADB_ERR_IO;
                }
                reader->extracted_bytes += take;
                {
                    cadb_err_t err = report_progress(
                        reader->ctx, reader->extracted_bytes,
                        reader->ctx->progress_total);

                    if (err != CADB_OK) {
                        return err;
                    }
                }
            } else if (reader->sink_memory) {
                memcpy(reader->memory + reader->memory_length, data + offset,
                       take);
                reader->memory_length += take;
                reader->memory[reader->memory_length] = 0u;
            }
            reader->data_remaining -= take;
            offset += take;
            continue;
        }
        /* phase 2: padding */
        {
            size_t take = length - offset;

            if (reader->padding == 0u) {
                reader->phase = 0;
                continue;
            }
            if ((uint64_t)take > reader->padding) {
                take = (size_t)reader->padding;
            }
            reader->padding -= take;
            offset += take;
            if (reader->padding == 0u) {
                reader->phase = 0;
            }
        }
    }
    return CADB_OK;
}

static cadb_err_t pull_tar(transfer_ctx_t *ctx, const char *remote_path,
                           const char *local_path, bool is_dir,
                           uint64_t file_size)
{
    tar_reader_t reader;
    char *command = NULL;
    size_t command_length;
    int exit_code = -1;
    cadb_err_t err;

    memset(&reader, 0, sizeof(reader));
    reader.ctx = ctx;
    reader.dest_root = local_path;
    reader.single_file = !is_dir;
    ctx->progress_total = is_dir ? 0u : file_size;

    if (is_dir) {
        err = mkdir_p_local(local_path);
        command_length = strlen(remote_path) + 24u;
        command = malloc(command_length);
        if (command != NULL) {
            (void)snprintf(command, command_length, "tar -cf - -C %s .",
                           remote_path);
        }
    } else {
        char *parent = local_parent(local_path);
        char *remote_dir = remote_parent(remote_path);

        err = parent != NULL ? mkdir_p_local(parent) : CADB_ERR_NO_MEMORY;
        free(parent);
        if (remote_dir == NULL) {
            err = CADB_ERR_NO_MEMORY;
        } else {
            command_length =
                strlen(remote_dir) + strlen(path_basename(remote_path)) + 24u;
            command = malloc(command_length);
            if (command != NULL) {
                (void)snprintf(command, command_length, "tar -cf - -C %s %s",
                               remote_dir, path_basename(remote_path));
            }
            free(remote_dir);
        }
    }
    if (err == CADB_OK && command == NULL) {
        err = CADB_ERR_NO_MEMORY;
    }
    if (err == CADB_OK) {
        err = run_shell_stream(ctx, command, NULL, NULL, tar_reader_consume,
                               &reader, &exit_code);
        if (err == CADB_OK && exit_code != 0) {
            err = CADB_ERR_COMMAND_FAILED;
        }
        if (err == CADB_OK &&
            (reader.phase == 1 || reader.header_have != 0u)) {
            err = CADB_ERR_PROTOCOL; /* truncated archive */
        }
        if (err == CADB_OK && !is_dir && !reader.saw_file) {
            err = CADB_ERR_PROTOCOL;
        }
    }
    if (reader.file != NULL) {
        (void)fclose(reader.file);
    }
    free(reader.dest_path);
    free(reader.memory);
    free(reader.pending_name);
    free(command);
    if (err == CADB_OK) {
        ctx->result->method_used = CADB_TRANSFER_USED_TAR;
        ctx->result->bytes_transferred = reader.extracted_bytes;
        ctx->result->total_bytes =
            is_dir ? reader.extracted_bytes : file_size;
        ctx->result->files_transferred = reader.files;
        err = report_progress(ctx, reader.extracted_bytes,
                              ctx->result->total_bytes);
    }
    return err;
}

/* ------------------------------------------------------------------ */
/* Resumable single-file transfer                                      */
/* ------------------------------------------------------------------ */

typedef struct file_slice_producer {
    transfer_ctx_t *ctx;
    FILE *file;
    uint64_t remaining;
    uint64_t sent;
    uint64_t base;
    uint64_t total;
} file_slice_producer_t;

static cadb_err_t file_slice_produce(void *context, uint8_t *buffer,
                                     size_t capacity, size_t *out_length)
{
    file_slice_producer_t *producer = context;
    size_t want = capacity;
    size_t got;

    *out_length = 0u;
    if (producer->remaining == 0u) {
        return CADB_OK;
    }
    if ((uint64_t)want > producer->remaining) {
        want = (size_t)producer->remaining;
    }
    got = fread(buffer, 1u, want, producer->file);
    if (got == 0u) {
        return CADB_ERR_IO;
    }
    producer->remaining -= got;
    producer->sent += got;
    *out_length = got;
    return report_progress(producer->ctx, producer->base + producer->sent,
                           producer->total);
}

typedef struct compare_consumer {
    const uint8_t *expected;
    size_t length;
    size_t received;
    bool mismatch;
} compare_consumer_t;

static cadb_err_t compare_consume(void *context, const uint8_t *data,
                                  size_t length)
{
    compare_consumer_t *consumer = context;
    size_t i;

    for (i = 0u; i < length; ++i) {
        if (consumer->received < consumer->length &&
            data[i] != consumer->expected[consumer->received]) {
            consumer->mismatch = true;
        }
        consumer->received++;
    }
    return CADB_OK;
}

/**
 * Reads back remote bytes [start, start+length) with dd and compares
 * them with expected. start must be a multiple of 4096. Returns
 * CADB_OK with *out_match set, or a transport/command error.
 */
static cadb_err_t verify_remote_chunk(transfer_ctx_t *ctx,
                                      const char *remote_path, uint64_t start,
                                      const uint8_t *expected, size_t length,
                                      bool *out_match)
{
    char *command;
    size_t command_length = strlen(remote_path) + 96u;
    compare_consumer_t consumer;
    int exit_code = -1;
    cadb_err_t err;
    uint64_t blocks = (length + 4095u) / 4096u;

    *out_match = false;
    command = malloc(command_length);
    if (command == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    (void)snprintf(command, command_length,
                   "dd if=%s bs=4096 skip=%llu count=%llu 2>/dev/null",
                   remote_path, (unsigned long long)(start / 4096u),
                   (unsigned long long)blocks);
    memset(&consumer, 0, sizeof(consumer));
    consumer.expected = expected;
    consumer.length = length;
    err = run_shell_stream(ctx, command, NULL, NULL, compare_consume,
                           &consumer, &exit_code);
    free(command);
    if (err != CADB_OK) {
        return err;
    }
    if (exit_code != 0) {
        return CADB_ERR_COMMAND_FAILED;
    }
    *out_match = !consumer.mismatch && consumer.received >= length;
    return CADB_OK;
}

static cadb_err_t read_local_range(const char *path, uint64_t start,
                                   uint8_t *buffer, size_t length)
{
    FILE *file = fopen(path, "rb");
    cadb_err_t err = CADB_OK;

    if (file == NULL) {
        return CADB_ERR_IO;
    }
#if defined(_WIN32)
    if (_fseeki64(file, (long long)start, SEEK_SET) != 0) {
        err = CADB_ERR_IO;
    }
#else
    if (fseeko(file, (off_t)start, SEEK_SET) != 0) {
        err = CADB_ERR_IO;
    }
#endif
    if (err == CADB_OK && length > 0u &&
        fread(buffer, 1u, length, file) != length) {
        err = CADB_ERR_IO;
    }
    (void)fclose(file);
    return err;
}

/**
 * Verifies the first and last chunks of an existing partial copy.
 * local_reference holds the expected bytes (the source file on push,
 * the local staging file on pull -- in both cases the bytes that
 * should already be on the device at remote_path).
 */
static cadb_err_t verify_partial(transfer_ctx_t *ctx, const char *remote_path,
                                 const char *local_reference,
                                 uint64_t partial_size, size_t chunk,
                                 bool *out_match)
{
    uint8_t *buffer = malloc(chunk);
    cadb_err_t err = CADB_OK;
    bool match = true;

    *out_match = false;
    if (buffer == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    if (partial_size > 0u) {
        size_t first = partial_size < chunk ? (size_t)partial_size : chunk;

        err = read_local_range(local_reference, 0u, buffer, first);
        if (err == CADB_OK) {
            err = verify_remote_chunk(ctx, remote_path, 0u, buffer, first,
                                      &match);
        }
    }
    if (err == CADB_OK && match && partial_size > chunk) {
        /* Last chunk ending at partial_size, start aligned up to a
         * 4096 boundary so dd can address it and length stays within
         * one chunk. */
        uint64_t last_start =
            (partial_size - chunk + 4095u) & ~(uint64_t)4095u;
        size_t last_length = (size_t)(partial_size - last_start);

        if (last_length <= chunk && last_start > 0u) {
            err = read_local_range(local_reference, last_start, buffer,
                                   last_length);
            if (err == CADB_OK) {
                err = verify_remote_chunk(ctx, remote_path, last_start, buffer,
                                          last_length, &match);
            }
        }
    }
    free(buffer);
    if (err == CADB_OK) {
        *out_match = match;
    }
    return err;
}

static size_t normalized_chunk(const transfer_ctx_t *ctx)
{
    size_t chunk = ctx->options.chunk_size;

    if (chunk == 0u) {
        chunk = CADB_TRANSFER_DEFAULT_CHUNK_SIZE;
    }
    chunk &= ~(size_t)4095u;
    if (chunk < CADB_TRANSFER_MIN_CHUNK_SIZE) {
        chunk = CADB_TRANSFER_MIN_CHUNK_SIZE;
    }
    return chunk;
}

static cadb_err_t push_resume(transfer_ctx_t *ctx, const char *local_path,
                              const char *remote_path, uint64_t total)
{
    char *staging = with_suffix(remote_path, ".cadb-part");
    char *parent = remote_parent(remote_path);
    cadb_sync_t *sync = NULL;
    cadb_sync_stat_t stat;
    uint64_t offset = 0u;
    size_t chunk = normalized_chunk(ctx);
    cadb_err_t err;

    if (staging == NULL || parent == NULL) {
        free(staging);
        free(parent);
        return CADB_ERR_NO_MEMORY;
    }
    if (!probe_shell(ctx, "command -v dd >/dev/null 2>&1") ||
        !probe_shell(ctx, "command -v cat >/dev/null 2>&1")) {
        free(staging);
        free(parent);
        return CADB_ERR_NOT_SUPPORTED;
    }
    err = mkdir_p_remote(ctx, parent);
    if (err == CADB_OK) {
        err = make_sync(ctx, &sync);
    }
    if (err == CADB_OK) {
        err = cadb_sync_stat(sync, staging, &stat, ctx->cancel);
    }
    if (err == CADB_OK && stat.exists &&
        (stat.mode & MODE_TYPE_MASK) == MODE_REGULAR && stat.size > 0u &&
        stat.size <= total) {
        bool match = false;

        err = verify_partial(ctx, staging, local_path, stat.size, chunk,
                             &match);
        if (err == CADB_OK && match) {
            offset = stat.size;
        }
    }
    if (err == CADB_OK && offset < total) {
        char *command;
        size_t command_length = strlen(staging) + 16u;
        file_slice_producer_t producer;
        int exit_code = -1;

        command = malloc(command_length);
        if (command == NULL) {
            err = CADB_ERR_NO_MEMORY;
        } else {
            (void)snprintf(command, command_length, "cat %s %s",
                           offset > 0u ? ">>" : ">", staging);
            memset(&producer, 0, sizeof(producer));
            producer.ctx = ctx;
            producer.file = fopen(local_path, "rb");
            producer.remaining = total - offset;
            producer.base = offset;
            producer.total = total;
            if (producer.file == NULL) {
                err = CADB_ERR_IO;
            } else {
#if defined(_WIN32)
                if (_fseeki64(producer.file, (long long)offset, SEEK_SET) !=
                    0) {
                    err = CADB_ERR_IO;
                }
#else
                if (fseeko(producer.file, (off_t)offset, SEEK_SET) != 0) {
                    err = CADB_ERR_IO;
                }
#endif
                if (err == CADB_OK) {
                    err = run_shell_stream(ctx, command, file_slice_produce,
                                           &producer, NULL, NULL, &exit_code);
                    if (err == CADB_OK && exit_code != 0) {
                        err = CADB_ERR_COMMAND_FAILED;
                    }
                }
                (void)fclose(producer.file);
            }
            free(command);
        }
    }
    if (err == CADB_OK) {
        err = cadb_sync_stat(sync, staging, &stat, ctx->cancel);
        if (err == CADB_OK &&
            (!stat.exists || stat.size != total)) {
            err = CADB_ERR_PROTOCOL;
        }
    }
    if (err == CADB_OK) {
        char *command;
        size_t command_length = strlen(staging) + strlen(remote_path) + 32u;
        uint32_t mode = ctx->options.mode != 0u ? ctx->options.mode : 0644u;

        command = malloc(command_length);
        if (command == NULL) {
            err = CADB_ERR_NO_MEMORY;
        } else {
            (void)snprintf(command, command_length, "chmod %o %s", mode,
                           staging);
            (void)run_simple_shell(ctx, command);
            (void)snprintf(command, command_length, "mv -f -- %s %s", staging,
                           remote_path);
            err = run_simple_shell(ctx, command);
            free(command);
        }
    }
    cadb_sync_destroy(sync);
    free(staging);
    free(parent);
    if (err == CADB_OK) {
        ctx->result->method_used = CADB_TRANSFER_USED_RESUME;
        ctx->result->resumed_bytes = offset;
        ctx->result->bytes_transferred = total - offset;
        ctx->result->total_bytes = total;
        ctx->result->files_transferred = 1u;
        err = report_progress(ctx, total, total);
    }
    return err;
}

typedef struct append_consumer {
    transfer_ctx_t *ctx;
    FILE *file;
    uint64_t received;
    uint64_t base;
    uint64_t total;
} append_consumer_t;

static cadb_err_t append_consume(void *context, const uint8_t *data,
                                 size_t length)
{
    append_consumer_t *consumer = context;

    if (fwrite(data, 1u, length, consumer->file) != length) {
        return CADB_ERR_IO;
    }
    consumer->received += length;
    return report_progress(consumer->ctx,
                           consumer->base + consumer->received,
                           consumer->total);
}

static cadb_err_t pull_resume(transfer_ctx_t *ctx, const char *remote_path,
                              const char *local_path, uint64_t total)
{
    char *staging = with_suffix(local_path, ".cadb-part");
    char *parent = local_parent(local_path);
    local_info_t info;
    uint64_t offset = 0u;
    size_t chunk = normalized_chunk(ctx);
    cadb_err_t err;

    if (staging == NULL || parent == NULL) {
        free(staging);
        free(parent);
        return CADB_ERR_NO_MEMORY;
    }
    if (!probe_shell(ctx, "command -v dd >/dev/null 2>&1")) {
        free(staging);
        free(parent);
        return CADB_ERR_NOT_SUPPORTED;
    }
    err = mkdir_p_local(parent);
    local_stat(staging, true, &info);
    if (err == CADB_OK && info.exists && info.is_file && info.size > 0u &&
        info.size <= total) {
        bool match = false;

        err = verify_partial(ctx, remote_path, staging, info.size, chunk,
                             &match);
        if (err == CADB_OK && match) {
            /* Resume at a 4096 boundary, not a chunk boundary: the
             * chunk size is the verification granularity, and rounding
             * down to it discarded a verified partial smaller than one
             * chunk (200 KiB staging with the 256 KiB default resumed
             * from zero on a real device). dd below addresses the
             * remainder in 4096 blocks. */
            offset = info.size == total
                         ? total
                         : info.size & ~(uint64_t)4095u;
        }
    }
    if (err == CADB_OK && offset < total) {
        char *command;
        size_t command_length = strlen(remote_path) + 96u;
        append_consumer_t consumer;
        int exit_code = -1;

        err = truncate_local(staging, offset);
        command = malloc(command_length);
        if (err == CADB_OK && command == NULL) {
            err = CADB_ERR_NO_MEMORY;
        }
        if (err == CADB_OK) {
            (void)snprintf(command, command_length,
                           "dd if=%s bs=4096 skip=%llu 2>/dev/null",
                           remote_path,
                           (unsigned long long)(offset / 4096u));
            memset(&consumer, 0, sizeof(consumer));
            consumer.ctx = ctx;
            consumer.file = fopen(staging, "ab");
            consumer.base = offset;
            consumer.total = total;
            if (consumer.file == NULL) {
                err = CADB_ERR_IO;
            } else {
                err = run_shell_stream(ctx, command, NULL, NULL,
                                       append_consume, &consumer, &exit_code);
                if (fclose(consumer.file) != 0 && err == CADB_OK) {
                    err = CADB_ERR_IO;
                }
                if (err == CADB_OK && exit_code != 0) {
                    err = CADB_ERR_COMMAND_FAILED;
                }
                if (err == CADB_OK && offset + consumer.received != total) {
                    err = CADB_ERR_PROTOCOL;
                }
            }
        }
        free(command);
    }
    if (err == CADB_OK) {
        local_stat(staging, true, &info);
        if (!info.exists || info.size != total) {
            err = CADB_ERR_PROTOCOL;
        } else {
            err = rename_local(staging, local_path);
        }
    }
    free(staging);
    free(parent);
    if (err == CADB_OK) {
        ctx->result->method_used = CADB_TRANSFER_USED_RESUME;
        ctx->result->resumed_bytes = offset;
        ctx->result->bytes_transferred = total - offset;
        ctx->result->total_bytes = total;
        ctx->result->files_transferred = 1u;
        err = report_progress(ctx, total, total);
    }
    return err;
}

/* ------------------------------------------------------------------ */
/* Public entry points                                                 */
/* ------------------------------------------------------------------ */

static cadb_err_t transfer_init(transfer_ctx_t *ctx, cadb_t *adb,
                                const cadb_transfer_options_t *options,
                                const cadb_cancel_t *cancel,
                                cadb_transfer_result_t *result,
                                cadb_transfer_result_t *scratch)
{
    memset(ctx, 0, sizeof(*ctx));
    memset(scratch, 0, sizeof(*scratch));
    if (adb == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    ctx->adb = adb;
    ctx->cancel = cancel;
    ctx->result = result != NULL ? result : scratch;
    memset(ctx->result, 0, sizeof(*ctx->result));
    if (options != NULL) {
        ctx->options = *options;
    }
    if (ctx->options.method != CADB_TRANSFER_AUTO &&
        ctx->options.method != CADB_TRANSFER_TAR &&
        ctx->options.method != CADB_TRANSFER_SYNC) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if ((ctx->options.flags & ~CADB_TRANSFER_FLAG_RESUME) != 0u ||
        ctx->options.mode > 07777u ||
        (ctx->options.chunk_size != 0u &&
         (ctx->options.chunk_size < CADB_TRANSFER_MIN_CHUNK_SIZE ||
          ctx->options.chunk_size > CADB_TRANSFER_MAX_CHUNK_SIZE))) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }
    return CADB_OK;
}

static bool fallback_worth_trying(cadb_err_t err)
{
    return err != CADB_OK && err != CADB_ERR_CANCELLED &&
           err != CADB_ERR_INVALID_ARGUMENT && err != CADB_ERR_NO_MEMORY;
}

cadb_err_t cadb_transfer_push(cadb_t *adb, const char *local_path,
                              const char *remote_path,
                              const cadb_transfer_options_t *options,
                              const cadb_cancel_t *cancel,
                              cadb_transfer_result_t *result)
{
    transfer_ctx_t ctx;
    cadb_transfer_result_t scratch;
    local_info_t info;
    cadb_err_t err = transfer_init(&ctx, adb, options, cancel, result,
                                   &scratch);

    if (err != CADB_OK) {
        return err;
    }
    if (local_path == NULL || !cadb_is_safe_remote_path(remote_path)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    local_stat(local_path, true, &info);
    if (!info.exists || (!info.is_dir && !info.is_file)) {
        return CADB_ERR_IO;
    }
    if ((ctx.options.flags & CADB_TRANSFER_FLAG_RESUME) != 0u) {
        if (info.is_dir) {
            return CADB_ERR_INVALID_ARGUMENT;
        }
        ctx.progress_total = info.size;
        err = push_resume(&ctx, local_path, remote_path, info.size);
        if (err == CADB_ERR_NOT_SUPPORTED &&
            ctx.options.method == CADB_TRANSFER_AUTO) {
            memset(ctx.result, 0, sizeof(*ctx.result));
            ctx.result->fell_back = true;
            ctx.progress_total = info.size;
            err = run_sync_transfer(&ctx, true, local_path, remote_path);
            if (err == CADB_OK) {
                ctx.result->fell_back = true;
            }
        }
        return err;
    }
    if (ctx.options.method == CADB_TRANSFER_SYNC) {
        if (!info.is_dir) {
            ctx.progress_total = info.size;
            ctx.result->total_bytes = info.size;
        }
        return run_sync_transfer(&ctx, true, local_path, remote_path);
    }
    if (!probe_shell(&ctx, "command -v tar >/dev/null 2>&1")) {
        if (ctx.options.method == CADB_TRANSFER_TAR) {
            return CADB_ERR_NOT_SUPPORTED;
        }
        ctx.result->fell_back = true;
        if (!info.is_dir) {
            ctx.progress_total = info.size;
            ctx.result->total_bytes = info.size;
        }
        err = run_sync_transfer(&ctx, true, local_path, remote_path);
        if (err == CADB_OK) {
            ctx.result->fell_back = true;
        }
        return err;
    }
    err = push_tar(&ctx, local_path, remote_path, info.is_dir);
    if (fallback_worth_trying(err) &&
        ctx.options.method == CADB_TRANSFER_AUTO) {
        memset(ctx.result, 0, sizeof(*ctx.result));
        ctx.result->fell_back = true;
        if (!info.is_dir) {
            ctx.progress_total = info.size;
            ctx.result->total_bytes = info.size;
        }
        err = run_sync_transfer(&ctx, true, local_path, remote_path);
        if (err == CADB_OK) {
            ctx.result->fell_back = true;
        }
    }
    return err;
}

cadb_err_t cadb_transfer_pull(cadb_t *adb, const char *remote_path,
                              const char *local_path,
                              const cadb_transfer_options_t *options,
                              const cadb_cancel_t *cancel,
                              cadb_transfer_result_t *result)
{
    transfer_ctx_t ctx;
    cadb_transfer_result_t scratch;
    cadb_sync_t *sync = NULL;
    cadb_sync_stat_t stat;
    bool is_dir;
    cadb_err_t err = transfer_init(&ctx, adb, options, cancel, result,
                                   &scratch);

    if (err != CADB_OK) {
        return err;
    }
    if (local_path == NULL || !cadb_is_safe_remote_path(remote_path)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    err = make_sync(&ctx, &sync);
    if (err != CADB_OK) {
        return err;
    }
    err = cadb_sync_stat(sync, remote_path, &stat, cancel);
    cadb_sync_destroy(sync);
    if (err != CADB_OK) {
        return err;
    }
    if (!stat.exists) {
        return CADB_ERR_IO;
    }
    is_dir = (stat.mode & MODE_TYPE_MASK) == MODE_DIRECTORY;
    if (!is_dir && (stat.mode & MODE_TYPE_MASK) != MODE_REGULAR &&
        (stat.mode & MODE_TYPE_MASK) != 0u) {
        return CADB_ERR_NOT_SUPPORTED;
    }
    if ((ctx.options.flags & CADB_TRANSFER_FLAG_RESUME) != 0u) {
        if (is_dir) {
            return CADB_ERR_INVALID_ARGUMENT;
        }
        ctx.progress_total = stat.size;
        err = pull_resume(&ctx, remote_path, local_path, stat.size);
        if (err == CADB_ERR_NOT_SUPPORTED &&
            ctx.options.method == CADB_TRANSFER_AUTO) {
            memset(ctx.result, 0, sizeof(*ctx.result));
            ctx.result->fell_back = true;
            ctx.progress_total = stat.size;
            ctx.result->total_bytes = stat.size;
            err = run_sync_transfer(&ctx, false, local_path, remote_path);
            if (err == CADB_OK) {
                ctx.result->fell_back = true;
            }
        }
        return err;
    }
    if (ctx.options.method == CADB_TRANSFER_SYNC) {
        if (!is_dir) {
            ctx.progress_total = stat.size;
            ctx.result->total_bytes = stat.size;
        }
        return run_sync_transfer(&ctx, false, local_path, remote_path);
    }
    if (!probe_shell(&ctx, "command -v tar >/dev/null 2>&1")) {
        if (ctx.options.method == CADB_TRANSFER_TAR) {
            return CADB_ERR_NOT_SUPPORTED;
        }
        ctx.result->fell_back = true;
        if (!is_dir) {
            ctx.progress_total = stat.size;
            ctx.result->total_bytes = stat.size;
        }
        err = run_sync_transfer(&ctx, false, local_path, remote_path);
        if (err == CADB_OK) {
            ctx.result->fell_back = true;
        }
        return err;
    }
    err = pull_tar(&ctx, remote_path, local_path, is_dir, stat.size);
    if (fallback_worth_trying(err) &&
        ctx.options.method == CADB_TRANSFER_AUTO) {
        memset(ctx.result, 0, sizeof(*ctx.result));
        ctx.result->fell_back = true;
        if (!is_dir) {
            ctx.progress_total = stat.size;
            ctx.result->total_bytes = stat.size;
        }
        err = run_sync_transfer(&ctx, false, local_path, remote_path);
        if (err == CADB_OK) {
            ctx.result->fell_back = true;
        }
    }
    return err;
}

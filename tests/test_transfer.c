/* SPDX-License-Identifier: MIT */
/*
 * Transfer integration test: a fake adbd on loopback with an
 * in-memory filesystem. It implements just enough of the device side
 * for cadb_transfer_push/pull: shell v2 commands (command -v, mkdir,
 * tar -cf/-xf with real ustar archives, cat > / >>, dd, chmod, mv,
 * rm) and the SYNC protocol (STAT/LIST/RECV/SEND). Flags can disable
 * tar or the shell tools to exercise the SYNC fallback.
 */
#undef NDEBUG
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#endif

#include "cadb/cadb.h"
#include "test_temp_file.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#endif

#define FAKE_MAX_ENTRIES 64u
#define FAKE_MAX_STREAMS 8u
#define CLIENT_TIMEOUT_MS 10000u

static void sock_close(sock_t sock)
{
    if (sock == SOCK_INVALID) {
        return;
    }
#if defined(_WIN32)
    closesocket(sock);
#else
    close(sock);
#endif
}

static int sock_send_all(sock_t sock, const uint8_t *data, size_t length)
{
    size_t done = 0u;

    while (done < length) {
#if defined(_WIN32)
        int n = send(sock, (const char *)(data + done), (int)(length - done),
                     0);
#else
        ssize_t n = send(sock, data + done, length - done,
#ifdef MSG_NOSIGNAL
                         MSG_NOSIGNAL
#else
                         0
#endif
        );
#endif
        if (n <= 0) {
            return 0;
        }
        done += (size_t)n;
    }
    return 1;
}

static int sock_recv_exact(sock_t sock, uint8_t *data, size_t length)
{
    size_t done = 0u;

    while (done < length) {
#if defined(_WIN32)
        int n = recv(sock, (char *)(data + done), (int)(length - done), 0);
#else
        ssize_t n = recv(sock, data + done, length - done, 0);
#endif
        if (n <= 0) {
            return 0;
        }
        done += (size_t)n;
    }
    return 1;
}

typedef void *(*thread_fn_t)(void *arg);
typedef struct test_thread {
    thread_fn_t fn;
    void *arg;
    int started;
#if defined(_WIN32)
    HANDLE handle;
#else
    pthread_t handle;
#endif
} test_thread_t;

#if defined(_WIN32)
static DWORD WINAPI thread_trampoline(LPVOID arg)
{
    test_thread_t *thread = (test_thread_t *)arg;

    (void)thread->fn(thread->arg);
    return 0;
}
#endif

static void thread_start(test_thread_t *thread, thread_fn_t fn, void *arg)
{
    memset(thread, 0, sizeof(*thread));
    thread->fn = fn;
    thread->arg = arg;
#if defined(_WIN32)
    thread->handle = CreateThread(NULL, 0, thread_trampoline, thread, 0, NULL);
    assert(thread->handle != NULL);
#else
    assert(pthread_create(&thread->handle, NULL, fn, arg) == 0);
#endif
    thread->started = 1;
}

static void thread_join(test_thread_t *thread)
{
    if (!thread->started) {
        return;
    }
#if defined(_WIN32)
    assert(WaitForSingleObject(thread->handle, INFINITE) == WAIT_OBJECT_0);
    CloseHandle(thread->handle);
#else
    assert(pthread_join(thread->handle, NULL) == 0);
#endif
    thread->started = 0;
}

static void store_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static uint32_t load_le32(const uint8_t *in)
{
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) |
           ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
}

static void buffer_append(uint8_t **buffer, size_t *length, size_t *capacity,
                          const uint8_t *data, size_t count)
{
    if (*length + count > *capacity) {
        size_t grown = *capacity > 0u ? *capacity : 4096u;

        while (grown < *length + count) {
            grown *= 2u;
        }
        *buffer = (uint8_t *)realloc(*buffer, grown);
        assert(*buffer != NULL);
        *capacity = grown;
    }
    memcpy(*buffer + *length, data, count);
    *length += count;
}

/* ---------------- in-memory device filesystem ---------------- */

typedef struct fake_entry {
    int used;
    int is_dir;
    char path[512];
    uint8_t *data;
    size_t length;
} fake_entry_t;

typedef struct fake_stream {
    int used;
    uint32_t local_id;
    uint32_t remote_id;
    int is_sync;
    char command[1200];
    uint8_t *stdin_data;
    size_t stdin_length;
    size_t stdin_capacity;
    uint8_t *sync_buffer;
    size_t sync_length;
    size_t sync_capacity;
    char send_path[512];
    uint8_t *send_data;
    size_t send_length;
    size_t send_capacity;
    int sending;
} fake_stream_t;

typedef struct fake_adbd {
    sock_t listener;
    uint16_t port;
    test_thread_t thread;
    fake_entry_t entries[FAKE_MAX_ENTRIES];
    fake_stream_t streams[FAKE_MAX_STREAMS];
    uint32_t next_remote_id;
    int disable_tar;
    int disable_tools;
    unsigned tar_commands;
    unsigned sync_sends;
} fake_adbd_t;

static fake_entry_t *find_entry(fake_adbd_t *server, const char *path)
{
    size_t i;

    for (i = 0u; i < FAKE_MAX_ENTRIES; ++i) {
        if (server->entries[i].used &&
            strcmp(server->entries[i].path, path) == 0) {
            return &server->entries[i];
        }
    }
    return NULL;
}

static fake_entry_t *new_entry(fake_adbd_t *server, const char *path)
{
    size_t i;

    for (i = 0u; i < FAKE_MAX_ENTRIES; ++i) {
        if (!server->entries[i].used) {
            fake_entry_t *entry = &server->entries[i];

            memset(entry, 0, sizeof(*entry));
            assert(strlen(path) < sizeof(entry->path));
            memcpy(entry->path, path, strlen(path) + 1u);
            entry->used = 1;
            return entry;
        }
    }
    assert(0 && "fake fs full");
    return NULL;
}

static void ensure_dir(fake_adbd_t *server, const char *path)
{
    char copy[512];
    size_t i;
    size_t length;

    assert(strlen(path) < sizeof(copy));
    memcpy(copy, path, strlen(path) + 1u);
    length = strlen(copy);
    for (i = 1u; i <= length; ++i) {
        if (copy[i] == '/' || copy[i] == '\0') {
            char saved = copy[i];
            fake_entry_t *entry;

            copy[i] = '\0';
            entry = find_entry(server, copy);
            if (entry == NULL) {
                entry = new_entry(server, copy);
                entry->is_dir = 1;
            }
            copy[i] = saved;
        }
    }
}

static void ensure_parent(fake_adbd_t *server, const char *path)
{
    char copy[512];
    char *slash;

    assert(strlen(path) < sizeof(copy));
    memcpy(copy, path, strlen(path) + 1u);
    slash = strrchr(copy, '/');
    if (slash != NULL && slash != copy) {
        *slash = '\0';
        ensure_dir(server, copy);
    }
}

static void store_file(fake_adbd_t *server, const char *path,
                       const uint8_t *data, size_t length)
{
    fake_entry_t *entry;

    ensure_parent(server, path);
    entry = find_entry(server, path);
    if (entry == NULL) {
        entry = new_entry(server, path);
    }
    entry->is_dir = 0;
    free(entry->data);
    entry->data = NULL;
    entry->length = length;
    if (length > 0u) {
        entry->data = (uint8_t *)malloc(length);
        assert(entry->data != NULL);
        memcpy(entry->data, data, length);
    }
}

static void append_file(fake_adbd_t *server, const char *path,
                        const uint8_t *data, size_t length)
{
    fake_entry_t *entry;

    ensure_parent(server, path);
    entry = find_entry(server, path);
    if (entry == NULL) {
        store_file(server, path, data, length);
        return;
    }
    entry->data = (uint8_t *)realloc(entry->data, entry->length + length);
    assert(entry->data != NULL || entry->length + length == 0u);
    memcpy(entry->data + entry->length, data, length);
    entry->length += length;
}

static void delete_entry(fake_adbd_t *server, const char *path)
{
    fake_entry_t *entry = find_entry(server, path);

    if (entry != NULL) {
        free(entry->data);
        memset(entry, 0, sizeof(*entry));
    }
}

/* ---------------- ustar on the fake device ---------------- */

static void tar_octal(uint8_t *field, size_t width, uint64_t value)
{
    char text[32];

    (void)snprintf(text, sizeof(text), "%0*llo", (int)(width - 1u),
                   (unsigned long long)value);
    memset(field, 0, width);
    memcpy(field, text, strlen(text) < width - 1u ? strlen(text)
                                                   : width - 1u);
}

static void tar_append_entry(uint8_t **out, size_t *length, size_t *capacity,
                             const char *name, int is_dir,
                             const uint8_t *data, size_t data_length)
{
    uint8_t header[512];
    uint32_t checksum = 0u;
    size_t i;
    size_t padding;

    memset(header, 0, sizeof(header));
    assert(strlen(name) <= 100u);
    memcpy(header, name, strlen(name));
    tar_octal(header + 100, 8u, is_dir ? 0755u : 0644u);
    tar_octal(header + 124, 12u, is_dir ? 0u : data_length);
    tar_octal(header + 136, 12u, 1700000000u);
    memset(header + 148, ' ', 8u);
    header[156] = is_dir ? (uint8_t)'5' : (uint8_t)'0';
    memcpy(header + 257, "ustar", 6u);
    memcpy(header + 263, "00", 2u);
    for (i = 0u; i < sizeof(header); ++i) {
        checksum += header[i];
    }
    tar_octal(header + 148, 7u, checksum);
    header[155] = (uint8_t)' ';
    buffer_append(out, length, capacity, header, sizeof(header));
    if (!is_dir && data_length > 0u) {
        buffer_append(out, length, capacity, data, data_length);
    }
    padding = (512u - ((is_dir ? 0u : data_length) % 512u)) % 512u;
    if (padding > 0u) {
        static const uint8_t zeros[512] = {0};

        buffer_append(out, length, capacity, zeros, padding);
    }
}

static int tar_extract(fake_adbd_t *server, const char *dest_dir,
                       const uint8_t *archive, size_t length)
{
    size_t offset = 0u;

    ensure_dir(server, dest_dir);
    while (offset + 512u <= length) {
        const uint8_t *header = archive + offset;
        char name[101];
        uint64_t size = 0u;
        size_t i;
        char type;

        for (i = 0u; i < 512u && header[i] == 0u; ++i) {
        }
        if (i == 512u) {
            return 0;
        }
        memcpy(name, header, 100u);
        name[100] = '\0';
        for (i = 124u; i < 136u && header[i] >= '0' && header[i] <= '7';
             ++i) {
            size = size * 8u + (uint64_t)(header[i] - '0');
        }
        type = (char)header[156];
        offset += 512u;
        if (offset + size > length) {
            return 1;
        }
        if (name[0] != '\0' && strcmp(name, ".") != 0) {
            char path[1024];

            (void)snprintf(path, sizeof(path), "%s/%s", dest_dir, name);
            if (type == '5') {
                ensure_dir(server, path);
            } else if (type == '0' || type == '\0') {
                store_file(server, path, archive + offset, (size_t)size);
            }
        }
        offset += (size_t)size;
        offset += (512u - (size_t)(size % 512u)) % 512u;
    }
    return 0;
}

static int tar_create(fake_adbd_t *server, const char *dir, const char *name,
                      uint8_t **out, size_t *out_length)
{
    size_t capacity = 0u;
    size_t i;
    int found = 0;
    char root[1600];
    size_t root_length;

    *out = NULL;
    *out_length = 0u;
    if (strcmp(name, ".") == 0) {
        (void)snprintf(root, sizeof(root), "%s", dir);
        tar_append_entry(out, out_length, &capacity, "./", 1, NULL, 0u);
        found = 1;
    } else {
        (void)snprintf(root, sizeof(root), "%s/%s", dir, name);
    }
    root_length = strlen(root);
    for (i = 0u; i < FAKE_MAX_ENTRIES; ++i) {
        fake_entry_t *entry = &server->entries[i];
        char arcname[1024];

        if (!entry->used) {
            continue;
        }
        if (strcmp(name, ".") == 0) {
            if (strncmp(entry->path, root, root_length) != 0 ||
                entry->path[root_length] != '/') {
                continue;
            }
            (void)snprintf(arcname, sizeof(arcname), "./%s",
                           entry->path + root_length + 1u);
        } else {
            if (strcmp(entry->path, root) != 0 &&
                !(strncmp(entry->path, root, root_length) == 0 &&
                  entry->path[root_length] == '/')) {
                continue;
            }
            (void)snprintf(arcname, sizeof(arcname), "%s",
                           entry->path + strlen(dir) + 1u);
        }
        found = 1;
        tar_append_entry(out, out_length, &capacity, arcname, entry->is_dir,
                         entry->data, entry->length);
    }
    if (!found) {
        free(*out);
        *out = NULL;
        *out_length = 0u;
        return 1;
    }
    {
        static const uint8_t zeros[1024] = {0};

        buffer_append(out, out_length, &capacity, zeros, sizeof(zeros));
    }
    return 0;
}

/* ---------------- shell command execution ---------------- */

typedef struct command_result {
    int exit_code;
    uint8_t *stdout_data;
    size_t stdout_length;
} command_result_t;

static command_result_t execute_command(fake_adbd_t *server,
                                        const char *command,
                                        const uint8_t *stdin_data,
                                        size_t stdin_length)
{
    command_result_t result;

    memset(&result, 0, sizeof(result));
    if (strncmp(command, "command -v ", 11u) == 0) {
        int is_tar = strstr(command, "tar") != NULL;

        result.exit_code =
            (is_tar ? server->disable_tar : server->disable_tools) ? 1 : 0;
        return result;
    }
    if (strncmp(command, "mkdir -p -- ", 12u) == 0) {
        ensure_dir(server, command + 12);
        return result;
    }
    if (strncmp(command, "tar -xf - -C ", 13u) == 0) {
        server->tar_commands++;
        if (server->disable_tar) {
            result.exit_code = 127;
            return result;
        }
        result.exit_code =
            tar_extract(server, command + 13, stdin_data, stdin_length);
        return result;
    }
    if (strncmp(command, "tar -cf - -C ", 13u) == 0) {
        char dir[1024];
        char name[512];
        const char *space = strrchr(command + 13, ' ');

        server->tar_commands++;
        if (server->disable_tar || space == NULL) {
            result.exit_code = 127;
            return result;
        }
        (void)snprintf(dir, sizeof(dir), "%.*s",
                       (int)(space - (command + 13)), command + 13);
        assert(strlen(space + 1) < sizeof(name));
        memcpy(name, space + 1, strlen(space + 1) + 1u);
        result.exit_code = tar_create(server, dir, name, &result.stdout_data,
                                      &result.stdout_length);
        return result;
    }
    if (strncmp(command, "cat >> ", 7u) == 0) {
        append_file(server, command + 7, stdin_data, stdin_length);
        return result;
    }
    if (strncmp(command, "cat > ", 6u) == 0) {
        store_file(server, command + 6, stdin_data, stdin_length);
        return result;
    }
    if (strncmp(command, "dd if=", 6u) == 0) {
        char path[1024];
        unsigned long long bs = 512u;
        unsigned long long skip = 0u;
        unsigned long long count = 0u;
        int have_count = 0;
        fake_entry_t *entry;
        uint64_t start;
        uint64_t available;
        uint64_t take;
        const char *p;

        assert(strlen(command + 6) < sizeof(path));
        memcpy(path, command + 6, strlen(command + 6) + 1u);
        p = strstr(path, " bs=");
        if (p != NULL) {
            path[p - path] = '\0';
        }
        p = strstr(command, "bs=");
        if (p != NULL) {
            bs = strtoull(p + 3, NULL, 10);
        }
        p = strstr(command, "skip=");
        if (p != NULL) {
            skip = strtoull(p + 5, NULL, 10);
        }
        p = strstr(command, "count=");
        if (p != NULL) {
            count = strtoull(p + 6, NULL, 10);
            have_count = 1;
        }
        entry = find_entry(server, path);
        if (entry == NULL || entry->is_dir) {
            result.exit_code = 1;
            return result;
        }
        start = bs * skip;
        available = start < entry->length ? entry->length - start : 0u;
        take = have_count && bs * count < available ? bs * count : available;
        if (take > 0u) {
            result.stdout_data = (uint8_t *)malloc((size_t)take);
            assert(result.stdout_data != NULL);
            memcpy(result.stdout_data, entry->data + start, (size_t)take);
            result.stdout_length = (size_t)take;
        }
        return result;
    }
    if (strncmp(command, "chmod ", 6u) == 0) {
        const char *space = strchr(command + 6, ' ');

        result.exit_code =
            space != NULL && find_entry(server, space + 1) != NULL ? 0 : 1;
        return result;
    }
    if (strncmp(command, "mv -f -- ", 9u) == 0) {
        char from[1024];
        const char *space = strchr(command + 9, ' ');
        fake_entry_t *entry;

        if (space == NULL) {
            result.exit_code = 1;
            return result;
        }
        (void)snprintf(from, sizeof(from), "%.*s",
                       (int)(space - (command + 9)), command + 9);
        entry = find_entry(server, from);
        if (entry == NULL) {
            result.exit_code = 1;
            return result;
        }
        delete_entry(server, space + 1);
        entry = find_entry(server, from);
        assert(strlen(space + 1) < sizeof(entry->path));
        memcpy(entry->path, space + 1, strlen(space + 1) + 1u);
        ensure_parent(server, entry->path);
        return result;
    }
    if (strncmp(command, "rm -f -- ", 9u) == 0) {
        delete_entry(server, command + 9);
        return result;
    }
    result.exit_code = 127;
    return result;
}

/* ---------------- packet plumbing ---------------- */

static int send_packet(sock_t sock, uint32_t command, uint32_t arg0,
                       uint32_t arg1, const uint8_t *payload, uint32_t length)
{
    cadb_packet_t packet = {command, arg0, arg1, payload, length, 0u};
    uint8_t *frame = (uint8_t *)malloc(CADB_HEADER_SIZE + (size_t)length);
    int ok;

    assert(frame != NULL);
    assert(cadb_encode_header(&packet, frame) == CADB_OK);
    if (length > 0u) {
        memcpy(frame + CADB_HEADER_SIZE, payload, length);
    }
    ok = sock_send_all(sock, frame, CADB_HEADER_SIZE + (size_t)length);
    free(frame);
    return ok;
}

static int send_stream_data(sock_t sock, fake_stream_t *stream,
                            const uint8_t *data, size_t length, int close_it)
{
    size_t offset = 0u;

    while (offset < length) {
        size_t take = length - offset < 32768u ? length - offset : 32768u;

        if (!send_packet(sock, CADB_CMD_WRTE, stream->remote_id,
                         stream->local_id, data + offset, (uint32_t)take)) {
            return 0;
        }
        offset += take;
    }
    if (close_it) {
        return send_packet(sock, CADB_CMD_CLSE, stream->remote_id,
                           stream->local_id, NULL, 0u);
    }
    return 1;
}

static int send_shell_result(sock_t sock, fake_stream_t *stream,
                             command_result_t *result)
{
    uint8_t *records = NULL;
    size_t length = 0u;
    size_t capacity = 0u;
    uint8_t header[5];
    int ok;

    if (result->stdout_length > 0u) {
        header[0] = (uint8_t)CADB_SHELL_V2_STDOUT;
        store_le32(header + 1, (uint32_t)result->stdout_length);
        buffer_append(&records, &length, &capacity, header, 5u);
        buffer_append(&records, &length, &capacity, result->stdout_data,
                      result->stdout_length);
    }
    header[0] = (uint8_t)CADB_SHELL_V2_EXIT;
    store_le32(header + 1, 1u);
    buffer_append(&records, &length, &capacity, header, 5u);
    buffer_append(&records, &length, &capacity,
                  (const uint8_t *)&result->exit_code, 1u);
    ok = send_stream_data(sock, stream, records, length, 1);
    free(records);
    free(result->stdout_data);
    return ok;
}

static int command_needs_stdin(const char *command)
{
    return strncmp(command, "tar -xf", 7u) == 0 ||
           strncmp(command, "cat >", 5u) == 0;
}

static fake_stream_t *find_stream(fake_adbd_t *server, uint32_t local_id)
{
    size_t i;

    for (i = 0u; i < FAKE_MAX_STREAMS; ++i) {
        if (server->streams[i].used &&
            server->streams[i].local_id == local_id) {
            return &server->streams[i];
        }
    }
    return NULL;
}

static void free_stream(fake_stream_t *stream)
{
    free(stream->stdin_data);
    free(stream->sync_buffer);
    free(stream->send_data);
    memset(stream, 0, sizeof(*stream));
}

static int handle_open(fake_adbd_t *server, sock_t sock, uint32_t local_id,
                       const char *service)
{
    fake_stream_t *stream = NULL;
    size_t i;

    for (i = 0u; i < FAKE_MAX_STREAMS; ++i) {
        if (!server->streams[i].used) {
            stream = &server->streams[i];
            break;
        }
    }
    assert(stream != NULL);
    memset(stream, 0, sizeof(*stream));
    stream->used = 1;
    stream->local_id = local_id;
    stream->remote_id = ++server->next_remote_id;
    if (!send_packet(sock, CADB_CMD_OKAY, stream->remote_id, local_id, NULL,
                     0u)) {
        return 0;
    }
    if (strncmp(service, "shell,v2:", 9u) == 0) {
        assert(strlen(service + 9) < sizeof(stream->command));
        memcpy(stream->command, service + 9, strlen(service + 9) + 1u);
        if (!command_needs_stdin(stream->command)) {
            command_result_t result =
                execute_command(server, stream->command, NULL, 0u);

            {
                int ok = send_shell_result(sock, stream, &result);

                free_stream(stream);
                return ok;
            }
        }
        return 1;
    }
    if (strcmp(service, "sync:") == 0) {
        stream->is_sync = 1;
        return 1;
    }
    return send_packet(sock, CADB_CMD_CLSE, stream->remote_id, local_id, NULL,
                       0u);
}

static int sync_fail(sock_t sock, fake_stream_t *stream, const char *message)
{
    uint8_t header[8];

    memcpy(header, "FAIL", 4);
    store_le32(header + 4, (uint32_t)strlen(message));
    return send_stream_data(sock, stream, header, 8u, 0) &&
           send_stream_data(sock, stream, (const uint8_t *)message,
                            strlen(message), 0);
}

static int handle_sync_record(fake_adbd_t *server, sock_t sock,
                              fake_stream_t *stream, const char tag[4],
                              const uint8_t *payload, uint32_t length)
{
    char path[512];
    fake_entry_t *entry;

    if (memcmp(tag, "DATA", 4) == 0) {
        buffer_append(&stream->send_data, &stream->send_length,
                      &stream->send_capacity, payload, length);
        return 1;
    }
    if (memcmp(tag, "DONE", 4) == 0) {
        uint8_t reply[8] = {'O', 'K', 'A', 'Y', 0, 0, 0, 0};

        store_file(server, stream->send_path, stream->send_data,
                   stream->send_length);
        server->sync_sends++;
        stream->sending = 0;
        stream->send_length = 0u;
        return send_stream_data(sock, stream, reply, 8u, 0);
    }
    assert(length < sizeof(path));
    memcpy(path, payload, length);
    path[length] = '\0';
    if (memcmp(tag, "SEND", 4) == 0) {
        char *comma = strrchr(path, ',');

        if (comma != NULL) {
            *comma = '\0';
        }
        assert(strlen(path) < sizeof(stream->send_path));
        memcpy(stream->send_path, path, strlen(path) + 1u);
        stream->send_length = 0u;
        stream->sending = 1;
        return 1;
    }
    entry = find_entry(server, path);
    if (memcmp(tag, "STAT", 4) == 0) {
        uint8_t reply[16];

        memset(reply, 0, sizeof(reply));
        memcpy(reply, "STAT", 4);
        if (entry != NULL) {
            store_le32(reply + 4, entry->is_dir ? 0040755u : 0100644u);
            store_le32(reply + 8,
                       entry->is_dir ? 0u : (uint32_t)entry->length);
            store_le32(reply + 12, 1700000000u);
        }
        return send_stream_data(sock, stream, reply, sizeof(reply), 0);
    }
    if (memcmp(tag, "LIST", 4) == 0) {
        size_t i;
        size_t root_length = strlen(path);
        uint8_t done[20];

        if (entry == NULL || !entry->is_dir) {
            return sync_fail(sock, stream, "No such file or directory");
        }
        for (i = 0u; i < FAKE_MAX_ENTRIES; ++i) {
            fake_entry_t *child = &server->entries[i];
            const char *name;
            uint8_t dent[20];

            if (!child->used || strncmp(child->path, path, root_length) != 0 ||
                child->path[root_length] != '/') {
                continue;
            }
            name = child->path + root_length + 1u;
            if (strchr(name, '/') != NULL) {
                continue;
            }
            memset(dent, 0, sizeof(dent));
            memcpy(dent, "DENT", 4);
            store_le32(dent + 4, child->is_dir ? 0040755u : 0100644u);
            store_le32(dent + 8,
                       child->is_dir ? 0u : (uint32_t)child->length);
            store_le32(dent + 12, 1700000000u);
            store_le32(dent + 16, (uint32_t)strlen(name));
            if (!send_stream_data(sock, stream, dent, sizeof(dent), 0) ||
                !send_stream_data(sock, stream, (const uint8_t *)name,
                                  strlen(name), 0)) {
                return 0;
            }
        }
        memset(done, 0, sizeof(done));
        memcpy(done, "DONE", 4);
        return send_stream_data(sock, stream, done, sizeof(done), 0);
    }
    if (memcmp(tag, "RECV", 4) == 0) {
        size_t offset = 0u;
        uint8_t done[8] = {'D', 'O', 'N', 'E', 0, 0, 0, 0};

        if (entry == NULL || entry->is_dir) {
            return sync_fail(sock, stream, "No such file or directory");
        }
        while (offset < entry->length) {
            size_t take = entry->length - offset < 32768u
                              ? entry->length - offset
                              : 32768u;
            uint8_t header[8];

            memcpy(header, "DATA", 4);
            store_le32(header + 4, (uint32_t)take);
            if (!send_stream_data(sock, stream, header, 8u, 0) ||
                !send_stream_data(sock, stream, entry->data + offset, take,
                                  0)) {
                return 0;
            }
            offset += take;
        }
        return send_stream_data(sock, stream, done, 8u, 0);
    }
    return sync_fail(sock, stream, "unknown sync request");
}

static int handle_sync_data(fake_adbd_t *server, sock_t sock,
                            fake_stream_t *stream, const uint8_t *data,
                            size_t length)
{
    buffer_append(&stream->sync_buffer, &stream->sync_length,
                  &stream->sync_capacity, data, length);
    while (stream->sync_length >= 8u) {
        /* DONE carries mtime in the length word, not a payload. */
        uint32_t record_length =
            memcmp(stream->sync_buffer, "DONE", 4) == 0
                ? 0u
                : load_le32(stream->sync_buffer + 4);
        char tag[4];

        if (stream->sync_length < 8u + record_length) {
            break;
        }
        memcpy(tag, stream->sync_buffer, 4);
        if (!handle_sync_record(server, sock, stream, tag,
                                stream->sync_buffer + 8, record_length)) {
            return 0;
        }
        memmove(stream->sync_buffer, stream->sync_buffer + 8 + record_length,
                stream->sync_length - 8u - record_length);
        stream->sync_length -= 8u + record_length;
    }
    return 1;
}

static int handle_shell_data(fake_adbd_t *server, sock_t sock,
                             fake_stream_t *stream, const uint8_t *data,
                             size_t length)
{
    /* Accumulate raw stdin records; execute once close-stdin arrives. */
    size_t offset = 0u;
    int saw_close = 0;
    uint8_t *payload = NULL;
    size_t payload_length = 0u;
    size_t payload_capacity = 0u;
    command_result_t result;

    buffer_append(&stream->stdin_data, &stream->stdin_length,
                  &stream->stdin_capacity, data, length);
    while (offset + 5u <= stream->stdin_length) {
        uint32_t chunk = load_le32(stream->stdin_data + offset + 1u);

        if (offset + 5u + chunk > stream->stdin_length) {
            break;
        }
        if (stream->stdin_data[offset] == 4u) {
            saw_close = 1;
            break;
        }
        offset += 5u + chunk;
    }
    if (!saw_close) {
        return 1;
    }
    offset = 0u;
    while (offset + 5u <= stream->stdin_length) {
        uint8_t record_id = stream->stdin_data[offset];
        uint32_t chunk = load_le32(stream->stdin_data + offset + 1u);

        if (offset + 5u + chunk > stream->stdin_length) {
            break;
        }
        if (record_id == 0u) {
            buffer_append(&payload, &payload_length, &payload_capacity,
                          stream->stdin_data + offset + 5u, chunk);
        }
        offset += 5u + chunk;
    }
    result = execute_command(server, stream->command, payload, payload_length);
    free(payload);
    {
        int ok = send_shell_result(sock, stream, &result);

        free_stream(stream);
        return ok;
    }
}

static void *server_main(void *arg)
{
    fake_adbd_t *server = arg;
    sock_t client = accept(server->listener, NULL, NULL);

    if (client == SOCK_INVALID) {
        return NULL;
    }
    for (;;) {
        uint8_t header[CADB_HEADER_SIZE];
        cadb_packet_t packet;
        uint8_t *payload = NULL;

        if (!sock_recv_exact(client, header, sizeof(header))) {
            break;
        }
        if (cadb_decode_header(header, &packet) != CADB_OK) {
            break;
        }
        if (packet.payload_length > 0u) {
            payload = (uint8_t *)malloc(packet.payload_length);
            assert(payload != NULL);
            if (!sock_recv_exact(client, payload, packet.payload_length)) {
                free(payload);
                break;
            }
        }
        if (packet.command == CADB_CMD_CNXN) {
            static const char banner[] =
                "device::ro.product.model=FakeTV;features=shell_v2,cmd";

            if (!send_packet(client, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION,
                             CADB_MAX_PAYLOAD, (const uint8_t *)banner,
                             (uint32_t)(sizeof(banner) - 1u))) {
                free(payload);
                break;
            }
        } else if (packet.command == CADB_CMD_OPEN) {
            char service[1200];
            size_t length = packet.payload_length;

            if (length >= sizeof(service)) {
                length = sizeof(service) - 1u;
            }
            memcpy(service, payload, length);
            service[length] = '\0';
            if (length > 0u && service[length - 1u] == '\0') {
                /* service strings arrive NUL-terminated */
            }
            if (!handle_open(server, client, packet.arg0, service)) {
                free(payload);
                break;
            }
        } else if (packet.command == CADB_CMD_WRTE) {
            fake_stream_t *stream = find_stream(server, packet.arg1);
            int ok = 1;

            if (stream != NULL) {
                ok = send_packet(client, CADB_CMD_OKAY, stream->remote_id,
                                 stream->local_id, NULL, 0u);
                if (ok && packet.payload_length > 0u) {
                    if (stream->is_sync) {
                        ok = handle_sync_data(server, client, stream, payload,
                                              packet.payload_length);
                    } else {
                        ok = handle_shell_data(server, client, stream, payload,
                                               packet.payload_length);
                    }
                }
            }
            if (!ok) {
                free(payload);
                break;
            }
        } else if (packet.command == CADB_CMD_CLSE) {
            fake_stream_t *stream = find_stream(server, packet.arg1);

            if (stream != NULL) {
                free_stream(stream);
            }
        }
        free(payload);
    }
    sock_close(client);
    return NULL;
}

typedef struct fixture {
    fake_adbd_t server;
    cadb_net_t *net;
    cadb_t *adb;
    cadb_socket_t handle;
} fixture_t;

static void fixture_start(fixture_t *fixture)
{
    struct sockaddr_in address;
    cadb_net_config_t net_config = {NULL, NULL, CLIENT_TIMEOUT_MS};
    cadb_endpoint_t endpoint;
    cadb_config_t adb_config = {0};
    socklen_t address_length = sizeof(address);

    memset(fixture, 0, sizeof(*fixture));
    fixture->handle = CADB_INVALID_SOCKET;
#if defined(_WIN32)
    {
        WSADATA wsa;

        assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    }
#endif
    fixture->server.listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(fixture->server.listener != SOCK_INVALID);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0u;
    assert(bind(fixture->server.listener, (struct sockaddr *)&address,
                sizeof(address)) == 0);
    assert(listen(fixture->server.listener, 1) == 0);
    assert(getsockname(fixture->server.listener,
                       (struct sockaddr *)&address, &address_length) == 0);
    fixture->server.port = ntohs(address.sin_port);
    thread_start(&fixture->server.thread, server_main, &fixture->server);

    assert(cadb_net_create(&net_config, &fixture->net) == CADB_OK);
    memset(&endpoint, 0, sizeof(endpoint));
    (void)snprintf(endpoint.host, sizeof(endpoint.host), "127.0.0.1");
    endpoint.port = fixture->server.port;
    assert(cadb_net_connect(fixture->net, &endpoint, CLIENT_TIMEOUT_MS, NULL,
                            &fixture->handle) == CADB_OK);
    adb_config.net = fixture->net;
    adb_config.socket_handle = fixture->handle;
    adb_config.timeout_ms = CLIENT_TIMEOUT_MS;
    assert(cadb_create(&adb_config, &fixture->adb) == CADB_OK);
    assert(cadb_connect(fixture->adb, NULL) == CADB_OK);
}

static void fixture_stop(fixture_t *fixture)
{
    size_t i;

    cadb_destroy(fixture->adb);
    cadb_net_close(fixture->net, fixture->handle);
    cadb_net_destroy(fixture->net);
    thread_join(&fixture->server.thread);
    sock_close(fixture->server.listener);
    for (i = 0u; i < FAKE_MAX_ENTRIES; ++i) {
        free(fixture->server.entries[i].data);
    }
    for (i = 0u; i < FAKE_MAX_STREAMS; ++i) {
        if (fixture->server.streams[i].used) {
            free_stream(&fixture->server.streams[i]);
        }
    }
#if defined(_WIN32)
    WSACleanup();
#endif
}

/* ---------------- local helpers ---------------- */

static void make_dir(const char *path)
{
#if defined(_WIN32)
    assert(CreateDirectoryA(path, NULL) ||
           GetLastError() == ERROR_ALREADY_EXISTS);
#else
    assert(mkdir(path, 0777) == 0);
#endif
}

static void write_file(const char *path, const void *data, size_t length)
{
    FILE *file = fopen(path, "wb");

    assert(file != NULL);
    assert(length == 0u || fwrite(data, 1u, length, file) == length);
    assert(fclose(file) == 0);
}

static void expect_file(const char *path, const void *data, size_t length)
{
    FILE *file = fopen(path, "rb");
    uint8_t *buffer = (uint8_t *)malloc(length + 1u);
    size_t got;

    assert(file != NULL);
    assert(buffer != NULL);
    got = fread(buffer, 1u, length + 1u, file);
    assert(fclose(file) == 0);
    assert(got == length);
    assert(length == 0u || memcmp(buffer, data, length) == 0);
    free(buffer);
}

static void fill_pattern(uint8_t *data, size_t length, unsigned seed)
{
    size_t i;

    for (i = 0u; i < length; ++i) {
        data[i] = (uint8_t)((i * 31u + seed * 17u + (i >> 8)) & 0xffu);
    }
}

static void remove_tree_file(const char *path)
{
    (void)remove(path);
#if defined(_WIN32)
    (void)RemoveDirectoryA(path);
#else
    (void)rmdir(path);
#endif
}

/* ---------------- scenarios ---------------- */

static void test_tar_directory_round_trip(void)
{
    fixture_t fixture;
    char root[512];
    char sub[600];
    char path_a[700];
    char path_b[700];
    char path_empty[700];
    char pulled[512];
    char pulled_a[700];
    char pulled_b[700];
    cadb_transfer_result_t result;
    uint8_t big[200000];
    fake_entry_t *entry;

    fixture_start(&fixture);
    cadb_test_make_temp_path(root, sizeof(root), "cadb-transfer-src");
    make_dir(root);
    (void)snprintf(sub, sizeof(sub), "%s/sub", root);
    make_dir(sub);
    (void)snprintf(path_a, sizeof(path_a), "%s/a.txt", root);
    (void)snprintf(path_b, sizeof(path_b), "%s/sub/big.bin", root);
    (void)snprintf(path_empty, sizeof(path_empty), "%s/empty", root);
    fill_pattern(big, sizeof(big), 3u);
    write_file(path_a, "hello tar\n", 10u);
    write_file(path_b, big, sizeof(big));
    write_file(path_empty, "", 0u);

    assert(cadb_transfer_push(fixture.adb, root, "/data/local/tmp/tree",
                              NULL, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_TAR);
    assert(!result.fell_back);
    assert(result.files_transferred == 3u);
    assert(result.bytes_transferred == sizeof(big) + 10u);
    entry = find_entry(&fixture.server, "/data/local/tmp/tree/sub/big.bin");
    assert(entry != NULL && entry->length == sizeof(big));
    assert(memcmp(entry->data, big, sizeof(big)) == 0);
    assert(find_entry(&fixture.server, "/data/local/tmp/tree/empty") !=
           NULL);

    cadb_test_make_temp_path(pulled, sizeof(pulled), "cadb-transfer-dst");
    assert(cadb_transfer_pull(fixture.adb, "/data/local/tmp/tree", pulled,
                              NULL, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_TAR);
    assert(result.files_transferred == 3u);
    (void)snprintf(pulled_a, sizeof(pulled_a), "%s/a.txt", pulled);
    (void)snprintf(pulled_b, sizeof(pulled_b), "%s/sub/big.bin", pulled);
    expect_file(pulled_a, "hello tar\n", 10u);
    expect_file(pulled_b, big, sizeof(big));

    fixture_stop(&fixture);
    remove_tree_file(path_a);
    remove_tree_file(path_b);
    remove_tree_file(path_empty);
    remove_tree_file(sub);
    remove_tree_file(root);
    remove_tree_file(pulled_a);
    remove_tree_file(pulled_b);
    (void)snprintf(pulled_b, sizeof(pulled_b), "%s/sub", pulled);
    remove_tree_file(pulled_b);
    (void)snprintf(pulled_b, sizeof(pulled_b), "%s/empty", pulled);
    remove_tree_file(pulled_b);
    remove_tree_file(pulled);
    puts("ok: tar directory push/pull round trip");
}

static void test_tar_single_file_and_sync_fallback(void)
{
    fixture_t fixture;
    char local[512];
    char pulled[512];
    cadb_transfer_result_t result;
    cadb_transfer_options_t options;
    uint8_t data[70000];
    fake_entry_t *entry;

    fixture_start(&fixture);
    cadb_test_make_temp_path(local, sizeof(local), "cadb-transfer-one");
    fill_pattern(data, sizeof(data), 9u);
    write_file(local, data, sizeof(data));

    /* Renamed destination through tar. */
    assert(cadb_transfer_push(fixture.adb, local, "/data/local/tmp/renamed.bin",
                              NULL, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_TAR);
    entry = find_entry(&fixture.server, "/data/local/tmp/renamed.bin");
    assert(entry != NULL && entry->length == sizeof(data));

    cadb_test_make_temp_path(pulled, sizeof(pulled), "cadb-transfer-one-out");
    assert(cadb_transfer_pull(fixture.adb, "/data/local/tmp/renamed.bin",
                              pulled, NULL, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_TAR);
    expect_file(pulled, data, sizeof(data));

    /* tar missing on device: AUTO falls back to SYNC. */
    fixture.server.disable_tar = 1;
    assert(cadb_transfer_push(fixture.adb, local, "/data/local/tmp/sync.bin",
                              NULL, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_SYNC);
    assert(result.fell_back);
    entry = find_entry(&fixture.server, "/data/local/tmp/sync.bin");
    assert(entry != NULL && memcmp(entry->data, data, sizeof(data)) == 0);

    /* Forced tar with tar missing fails instead of falling back. */
    memset(&options, 0, sizeof(options));
    options.method = CADB_TRANSFER_TAR;
    assert(cadb_transfer_push(fixture.adb, local, "/data/local/tmp/nope.bin",
                              &options, NULL, &result) ==
           CADB_ERR_NOT_SUPPORTED);

    /* Directory fallback walks SYNC recursively. */
    {
        char root[512];
        char child[700];

        cadb_test_make_temp_path(root, sizeof(root), "cadb-transfer-fb");
        make_dir(root);
        (void)snprintf(child, sizeof(child), "%s/x.txt", root);
        write_file(child, "fallback", 8u);
        assert(cadb_transfer_push(fixture.adb, root, "/data/local/tmp/fbtree",
                                  NULL, NULL, &result) == CADB_OK);
        assert(result.method_used == CADB_TRANSFER_USED_SYNC);
        assert(result.fell_back);
        entry = find_entry(&fixture.server, "/data/local/tmp/fbtree/x.txt");
        assert(entry != NULL && entry->length == 8u);
        remove_tree_file(child);
        remove_tree_file(root);
    }

    fixture_stop(&fixture);
    remove_tree_file(local);
    remove_tree_file(pulled);
    puts("ok: tar single file, SYNC fallback, forced tar failure");
}

static void test_resume_push_pull(void)
{
    fixture_t fixture;
    char local[512];
    char pulled[512];
    char staging_local[600];
    cadb_transfer_options_t options;
    cadb_transfer_result_t result;
    size_t total = 300000u;
    size_t partial = 100000u;
    uint8_t *data = (uint8_t *)malloc(total);
    fake_entry_t *entry;

    assert(data != NULL);
    fixture_start(&fixture);
    fill_pattern(data, total, 5u);
    cadb_test_make_temp_path(local, sizeof(local), "cadb-transfer-resume");
    write_file(local, data, total);
    memset(&options, 0, sizeof(options));
    options.flags = CADB_TRANSFER_FLAG_RESUME;
    options.chunk_size = 65536u;

    /* Interrupted earlier push left a verified staging prefix. */
    store_file(&fixture.server, "/data/local/tmp/big.bin.cadb-part", data,
               partial);
    assert(cadb_transfer_push(fixture.adb, local, "/data/local/tmp/big.bin",
                              &options, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_RESUME);
    assert(result.resumed_bytes == partial);
    assert(result.bytes_transferred == total - partial);
    entry = find_entry(&fixture.server, "/data/local/tmp/big.bin");
    assert(entry != NULL && entry->length == total);
    assert(memcmp(entry->data, data, total) == 0);
    assert(find_entry(&fixture.server, "/data/local/tmp/big.bin.cadb-part") ==
           NULL);

    /* Corrupt staging prefix: chunk verification restarts from zero. */
    {
        uint8_t *corrupt = (uint8_t *)malloc(partial);

        assert(corrupt != NULL);
        memcpy(corrupt, data, partial);
        corrupt[partial - 1u] ^= 0xffu;
        store_file(&fixture.server, "/data/local/tmp/big2.bin.cadb-part",
                   corrupt, partial);
        free(corrupt);
    }
    assert(cadb_transfer_push(fixture.adb, local, "/data/local/tmp/big2.bin",
                              &options, NULL, &result) == CADB_OK);
    assert(result.resumed_bytes == 0u);
    assert(result.bytes_transferred == total);
    entry = find_entry(&fixture.server, "/data/local/tmp/big2.bin");
    assert(entry != NULL && memcmp(entry->data, data, total) == 0);

    /* Pull resume: local staging prefix is verified and appended. */
    cadb_test_make_temp_path(pulled, sizeof(pulled), "cadb-transfer-resume-out");
    (void)snprintf(staging_local, sizeof(staging_local), "%s.cadb-part",
                   pulled);
    write_file(staging_local, data, partial);
    assert(cadb_transfer_pull(fixture.adb, "/data/local/tmp/big.bin", pulled,
                              &options, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_RESUME);
    /* Pull resumes at the last 4096 boundary of the verified prefix,
     * not the (larger) verification chunk boundary. */
    assert(result.resumed_bytes == 98304u);
    assert(result.bytes_transferred == total - 98304u);
    expect_file(pulled, data, total);
    assert(!cadb_test_file_exists(staging_local));

    /* Regression (Sony BRAVIA device test): with the default 256 KiB
     * chunk, a verified 200000-byte staging prefix must resume near
     * 200000, not restart from zero. */
    options.chunk_size = 0u;
    write_file(staging_local, data, 200000u);
    assert(cadb_transfer_pull(fixture.adb, "/data/local/tmp/big.bin", pulled,
                              &options, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_RESUME);
    assert(result.resumed_bytes == 196608u);
    assert(result.bytes_transferred == total - 196608u);
    expect_file(pulled, data, total);
    assert(!cadb_test_file_exists(staging_local));

    /* Resume on a directory is rejected. */
    assert(cadb_transfer_push(fixture.adb, ".", "/data/local/tmp/dir",
                              &options, NULL, &result) ==
           CADB_ERR_INVALID_ARGUMENT);

    fixture_stop(&fixture);
    remove_tree_file(local);
    remove_tree_file(pulled);
    free(data);
    puts("ok: resumable push/pull with chunk verification");
}

static void test_resume_fallback_without_tools(void)
{
    fixture_t fixture;
    char local[512];
    cadb_transfer_options_t options;
    cadb_transfer_result_t result;
    fake_entry_t *entry;

    fixture_start(&fixture);
    fixture.server.disable_tools = 1;
    cadb_test_make_temp_path(local, sizeof(local), "cadb-transfer-notools");
    write_file(local, "plain sync", 10u);
    memset(&options, 0, sizeof(options));
    options.flags = CADB_TRANSFER_FLAG_RESUME;
    assert(cadb_transfer_push(fixture.adb, local, "/data/local/tmp/plain.txt",
                              &options, NULL, &result) == CADB_OK);
    assert(result.method_used == CADB_TRANSFER_USED_SYNC);
    assert(result.fell_back);
    entry = find_entry(&fixture.server, "/data/local/tmp/plain.txt");
    assert(entry != NULL && entry->length == 10u);
    fixture_stop(&fixture);
    remove_tree_file(local);
    puts("ok: resume falls back to SYNC without device tools");
}

int main(void)
{
    test_tar_directory_round_trip();
    test_tar_single_file_and_sync_fallback();
    test_resume_push_pull();
    test_resume_fallback_without_tools();
    puts("all transfer tests passed");
    return 0;
}

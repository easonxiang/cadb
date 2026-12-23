/* SPDX-License-Identifier: MIT */
/*
 * CLI integration test: a fake adbd on loopback (no AUTH) plus the
 * built `cadb` binary run as a subprocess for every command. The fake
 * accepts a fresh connection per CLI invocation, like a real device.
 */
#undef NDEBUG
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "cadb/cadb.h"
#include "test_temp_file.h"

#include <assert.h>
#include <stdint.h>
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
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET
#define cli_popen _popen
#define cli_pclose _pclose
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#define cli_popen popen
#define cli_pclose pclose
#endif

#ifndef CADB_CLI_PATH
#error "CADB_CLI_PATH must point at the built cadb binary"
#endif

#define FAKE_MAX_FILES 16u
#define FAKE_MAX_STREAMS 8u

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
        int n = send(sock, (const char *)(data + done),
                     (int)(length - done), 0);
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

/* ---------------- fake adbd ---------------- */

typedef struct fake_file {
    int used;
    char path[256];
    uint8_t *data;
    size_t length;
} fake_file_t;

typedef struct fake_stream {
    int used;
    uint32_t local_id;
    uint32_t remote_id;
    int is_sync;
    int is_tcp;
    int is_pty;
    uint8_t *sync_buffer;
    size_t sync_length;
    size_t sync_capacity;
    char send_path[256];
    uint8_t *send_data;
    size_t send_length;
    size_t send_capacity;
} fake_stream_t;

typedef struct fake_adbd {
    sock_t listener;
    uint16_t port;
    test_thread_t thread;
    volatile int stop;
    fake_file_t files[FAKE_MAX_FILES];
    fake_stream_t streams[FAKE_MAX_STREAMS];
    uint32_t next_remote_id;
    unsigned connections;
    int pty_window_seen;
    char last_install[512];
} fake_adbd_t;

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

static int send_packet(sock_t sock, uint32_t command, uint32_t arg0,
                       uint32_t arg1, const uint8_t *payload, uint32_t length)
{
    cadb_packet_t packet = {command, arg0, arg1, payload, length, 0u};
    uint8_t *frame = (uint8_t *)malloc(CADB_HEADER_SIZE + (size_t)length);
    int ok;
    assert(frame != NULL);
    if (cadb_encode_header(&packet, frame) != CADB_OK) {
        free(frame);
        return 0;
    }
    if (length > 0u) {
        memcpy(frame + CADB_HEADER_SIZE, payload, length);
    }
    ok = sock_send_all(sock, frame, CADB_HEADER_SIZE + (size_t)length);
    free(frame);
    return ok;
}

static int send_stream_data(sock_t sock, uint32_t remote_id, uint32_t local_id,
                            const uint8_t *data, size_t length, int close_it)
{
    if (length > 0u &&
        !send_packet(sock, CADB_CMD_WRTE, remote_id, local_id, data,
                     (uint32_t)length)) {
        return 0;
    }
    if (close_it) {
        return send_packet(sock, CADB_CMD_CLSE, remote_id, local_id, NULL, 0u);
    }
    return 1;
}

static fake_file_t *find_file(fake_adbd_t *server, const char *path)
{
    size_t i;
    for (i = 0u; i < FAKE_MAX_FILES; ++i) {
        if (server->files[i].used && strcmp(server->files[i].path, path) == 0) {
            return &server->files[i];
        }
    }
    return NULL;
}

static void store_file(fake_adbd_t *server, const char *path,
                       const uint8_t *data, size_t length)
{
    fake_file_t *file = find_file(server, path);
    size_t i;
    if (file == NULL) {
        for (i = 0u; i < FAKE_MAX_FILES; ++i) {
            if (!server->files[i].used) {
                file = &server->files[i];
                break;
            }
        }
    }
    assert(file != NULL);
    free(file->data);
    file->data = NULL;
    file->length = length;
    if (length > 0u) {
        file->data = (uint8_t *)malloc(length);
        assert(file->data != NULL);
        memcpy(file->data, data, length);
    }
    (void)snprintf(file->path, sizeof(file->path), "%s", path);
    file->used = 1;
}

static void delete_file(fake_adbd_t *server, const char *path)
{
    fake_file_t *file = find_file(server, path);
    if (file != NULL) {
        free(file->data);
        memset(file, 0, sizeof(*file));
    }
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

static size_t append_v2(uint8_t *out, size_t offset, uint8_t id,
                        const char *payload)
{
    size_t length = payload != NULL ? strlen(payload) : 0u;
    out[offset] = id;
    store_le32(out + offset + 1u, (uint32_t)length);
    if (length > 0u) {
        memcpy(out + offset + 5u, payload, length);
    }
    return offset + 5u + length;
}

static int handle_shell_v2(fake_adbd_t *server, sock_t sock,
                           uint32_t remote_id, uint32_t local_id,
                           const char *command)
{
    uint8_t records[1024];
    size_t length = 0u;
    uint8_t exit_code = 0u;

    if (strncmp(command, "pm install", 10u) == 0) {
        (void)snprintf(server->last_install, sizeof(server->last_install),
                       "%s", command);
        length = append_v2(records, length, CADB_SHELL_V2_STDOUT,
                           "Success\n");
    } else if (strncmp(command, "rm -f -- ", 9u) == 0) {
        delete_file(server, command + 9);
    } else if (strncmp(command, "echo ", 5u) == 0) {
        char text[256];
        (void)snprintf(text, sizeof(text), "%s\n", command + 5);
        length = append_v2(records, length, CADB_SHELL_V2_STDOUT, text);
    } else if (strcmp(command, "fail-me") == 0) {
        length = append_v2(records, length, CADB_SHELL_V2_STDERR, "boom\n");
        exit_code = 7u;
    } else {
        length = append_v2(records, length, CADB_SHELL_V2_STDOUT, "ok\n");
    }
    records[length] = (uint8_t)CADB_SHELL_V2_EXIT;
    store_le32(records + length + 1u, 1u);
    records[length + 5u] = exit_code;
    length += 6u;
    return send_stream_data(sock, remote_id, local_id, records, length, 1);
}

static int handle_open(fake_adbd_t *server, sock_t sock, uint32_t local_id,
                       const char *service)
{
    fake_stream_t *stream = NULL;
    uint32_t remote_id;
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
    remote_id = stream->remote_id;
    if (!send_packet(sock, CADB_CMD_OKAY, remote_id, local_id, NULL, 0u)) {
        return 0;
    }
    if (strncmp(service, "shell,v2,pty", 12u) == 0) {
        uint8_t records[256];
        size_t length = append_v2(records, 0u, CADB_SHELL_V2_STDOUT,
                                  "pty-ready\n");
        stream->is_pty = 1;
        return send_stream_data(sock, remote_id, local_id, records, length,
                                0);
    }
    if (strncmp(service, "shell,v2:", 9u) == 0) {
        return handle_shell_v2(server, sock, remote_id, local_id,
                               service + 9);
    }
    if (strncmp(service, "shell:", 6u) == 0 ||
        strncmp(service, "exec:", 5u) == 0) {
        const char *command = strchr(service, ':') + 1;
        char text[256];
        int written;
        if (strncmp(command, "echo ", 5u) == 0) {
            written = snprintf(text, sizeof(text), "%s\n", command + 5);
        } else {
            written = snprintf(text, sizeof(text), "ok\n");
        }
        assert(written > 0);
        return send_stream_data(sock, remote_id, local_id,
                                (const uint8_t *)text, (size_t)written, 1);
    }
    if (strcmp(service, "sync:") == 0) {
        stream->is_sync = 1;
        return 1;
    }
    if (strncmp(service, "tcp:", 4u) == 0) {
        stream->is_tcp = 1;
        return 1;
    }
    stream->used = 0;
    return send_packet(sock, CADB_CMD_CLSE, remote_id, local_id, NULL, 0u);
}

static int sync_reply(sock_t sock, fake_stream_t *stream, const uint8_t *data,
                      size_t length)
{
    return send_stream_data(sock, stream->remote_id, stream->local_id, data,
                            length, 0);
}

static int sync_fail(sock_t sock, fake_stream_t *stream, const char *message)
{
    uint8_t header[8];
    memcpy(header, "FAIL", 4u);
    store_le32(header + 4u, (uint32_t)strlen(message));
    return sync_reply(sock, stream, header, sizeof(header)) &&
           sync_reply(sock, stream, (const uint8_t *)message, strlen(message));
}

static int handle_sync(fake_adbd_t *server, sock_t sock,
                       fake_stream_t *stream)
{
    while (stream->sync_length >= 8u) {
        char tag[5];
        uint32_t length = load_le32(stream->sync_buffer + 4u);
        size_t record_length;
        char argument[1200];

        memcpy(tag, stream->sync_buffer, 4u);
        tag[4] = '\0';
        record_length = strcmp(tag, "DONE") == 0 ? 8u : 8u + (size_t)length;
        if (stream->sync_length < record_length) {
            return 1;
        }
        if (strcmp(tag, "DATA") != 0 && strcmp(tag, "DONE") != 0) {
            assert(length < sizeof(argument));
            memcpy(argument, stream->sync_buffer + 8u, length);
            argument[length] = '\0';
        } else {
            argument[0] = '\0';
        }

        if (strcmp(tag, "STAT") == 0) {
            uint8_t reply[16];
            fake_file_t *file = find_file(server, argument);
            memcpy(reply, "STAT", 4u);
            store_le32(reply + 4u, file != NULL ? 0100644u : 0u);
            store_le32(reply + 8u, file != NULL ? (uint32_t)file->length : 0u);
            store_le32(reply + 12u, file != NULL ? 1700000000u : 0u);
            if (!sync_reply(sock, stream, reply, sizeof(reply))) {
                return 0;
            }
        } else if (strcmp(tag, "LIST") == 0) {
            size_t i;
            size_t dir_length = strlen(argument);
            for (i = 0u; i < FAKE_MAX_FILES; ++i) {
                fake_file_t *file = &server->files[i];
                const char *base;
                uint8_t dent[20];
                if (!file->used ||
                    strncmp(file->path, argument, dir_length) != 0 ||
                    file->path[dir_length] != '/' ||
                    strchr(file->path + dir_length + 1u, '/') != NULL) {
                    continue;
                }
                base = file->path + dir_length + 1u;
                memcpy(dent, "DENT", 4u);
                store_le32(dent + 4u, 0100644u);
                store_le32(dent + 8u, (uint32_t)file->length);
                store_le32(dent + 12u, 1700000000u);
                store_le32(dent + 16u, (uint32_t)strlen(base));
                if (!sync_reply(sock, stream, dent, sizeof(dent)) ||
                    !sync_reply(sock, stream, (const uint8_t *)base,
                                strlen(base))) {
                    return 0;
                }
            }
            {
                uint8_t done[20];
                memset(done, 0, sizeof(done));
                memcpy(done, "DONE", 4u);
                if (!sync_reply(sock, stream, done, sizeof(done))) {
                    return 0;
                }
            }
        } else if (strcmp(tag, "RECV") == 0) {
            fake_file_t *file = find_file(server, argument);
            if (file == NULL) {
                if (!sync_fail(sock, stream, "No such file or directory")) {
                    return 0;
                }
            } else {
                uint8_t header[8];
                static const uint8_t done[8] = {'D', 'O', 'N', 'E',
                                                0,   0,   0,   0};
                memcpy(header, "DATA", 4u);
                store_le32(header + 4u, (uint32_t)file->length);
                if (!sync_reply(sock, stream, header, sizeof(header)) ||
                    (file->length > 0u &&
                     !sync_reply(sock, stream, file->data, file->length)) ||
                    !sync_reply(sock, stream, done, sizeof(done))) {
                    return 0;
                }
            }
        } else if (strcmp(tag, "SEND") == 0) {
            char *comma = strrchr(argument, ',');
            assert(comma != NULL);
            *comma = '\0';
            assert(strlen(argument) < sizeof(stream->send_path));
            memcpy(stream->send_path, argument, strlen(argument) + 1u);
            stream->send_length = 0u;
        } else if (strcmp(tag, "DATA") == 0) {
            buffer_append(&stream->send_data, &stream->send_length,
                          &stream->send_capacity, stream->sync_buffer + 8u,
                          length);
        } else if (strcmp(tag, "DONE") == 0) {
            static const uint8_t okay[8] = {'O', 'K', 'A', 'Y',
                                            0,   0,   0,   0};
            store_file(server, stream->send_path, stream->send_data,
                       stream->send_length);
            stream->send_length = 0u;
            if (!sync_reply(sock, stream, okay, sizeof(okay))) {
                return 0;
            }
        } else if (!sync_fail(sock, stream, "unknown sync request")) {
            return 0;
        }
        memmove(stream->sync_buffer, stream->sync_buffer + record_length,
                stream->sync_length - record_length);
        stream->sync_length -= record_length;
    }
    return 1;
}

static void serve_connection(fake_adbd_t *server, sock_t conn)
{
    int serving = 1;
    size_t i;
    /* Stream ids restart per connection; drop the previous session's. */
    for (i = 0u; i < FAKE_MAX_STREAMS; ++i) {
        free(server->streams[i].sync_buffer);
        free(server->streams[i].send_data);
        memset(&server->streams[i], 0, sizeof(server->streams[i]));
    }
    while (serving) {
        uint8_t header[CADB_HEADER_SIZE];
        cadb_packet_t packet;
        uint8_t *payload = NULL;

        if (!sock_recv_exact(conn, header, sizeof(header))) {
            break;
        }
        if (cadb_decode_header(header, &packet) != CADB_OK ||
            packet.payload_length > 65536u) {
            break;
        }
        if (packet.payload_length > 0u) {
            payload = (uint8_t *)malloc((size_t)packet.payload_length + 1u);
            assert(payload != NULL);
            if (!sock_recv_exact(conn, payload, packet.payload_length)) {
                free(payload);
                break;
            }
            payload[packet.payload_length] = '\0';
        }
        switch (packet.command) {
        case CADB_CMD_CNXN: {
            static const char banner[] =
                "device::ro.product.model=FakeTV;features=shell_v2,cmd";
            serving = send_packet(conn, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION,
                                  65536u, (const uint8_t *)banner,
                                  (uint32_t)(sizeof(banner) - 1u));
            break;
        }
        case CADB_CMD_OPEN:
            serving = handle_open(server, conn, packet.arg0,
                                  payload != NULL ? (const char *)payload
                                                  : "");
            break;
        case CADB_CMD_WRTE: {
            fake_stream_t *stream = find_stream(server, packet.arg0);
            if (stream == NULL) {
                serving = send_packet(conn, CADB_CMD_CLSE, packet.arg1,
                                      packet.arg0, NULL, 0u);
                break;
            }
            serving = send_packet(conn, CADB_CMD_OKAY, stream->remote_id,
                                  stream->local_id, NULL, 0u);
            if (serving && stream->is_sync) {
                buffer_append(&stream->sync_buffer, &stream->sync_length,
                              &stream->sync_capacity, payload,
                              packet.payload_length);
                serving = handle_sync(server, conn, stream);
            } else if (serving && stream->is_pty) {
                buffer_append(&stream->sync_buffer, &stream->sync_length,
                              &stream->sync_capacity, payload,
                              packet.payload_length);
                while (serving && stream->sync_length >= 5u) {
                    uint8_t id = stream->sync_buffer[0];
                    uint32_t length = load_le32(stream->sync_buffer + 1u);
                    uint8_t *body = stream->sync_buffer + 5u;
                    int wants_exit = 0;
                    uint8_t pty_exit_code = 0u;
                    if (stream->sync_length < 5u + (size_t)length) {
                        break;
                    }
                    if (id == 5u) {
                        server->pty_window_seen = 1;
                    } else if (id == 0u && length > 0u) {
                        uint8_t records[1024];
                        size_t out_length = 0u;
                        char text[512];
                        size_t take = length < sizeof(text) - 1u
                                          ? (size_t)length
                                          : sizeof(text) - 1u;
                        memcpy(text, body, take);
                        text[take] = '\0';
                        wants_exit = strstr(text, "exit") != NULL;
                        {
                            const char *exit_arg = strstr(text, "exit ");
                            if (exit_arg != NULL) {
                                pty_exit_code =
                                    (uint8_t)strtoul(exit_arg + 5, NULL, 10);
                            }
                        }
                        out_length = append_v2(records, out_length,
                                               CADB_SHELL_V2_STDOUT, text);
                        if (wants_exit) {
                            records[out_length] =
                                (uint8_t)CADB_SHELL_V2_EXIT;
                            store_le32(records + out_length + 1u, 1u);
                            records[out_length + 5u] = pty_exit_code;
                            out_length += 6u;
                        }
                        serving = send_stream_data(
                            conn, stream->remote_id, stream->local_id,
                            records, out_length, wants_exit);
                    } else if (id == 4u) {
                        uint8_t records[16];
                        size_t out_length = 0u;
                        records[out_length] = (uint8_t)CADB_SHELL_V2_EXIT;
                        store_le32(records + out_length + 1u, 1u);
                        records[out_length + 5u] = 0u;
                        out_length += 6u;
                        serving = send_stream_data(
                            conn, stream->remote_id, stream->local_id,
                            records, out_length, 1);
                    }
                    if (stream->sync_length >= 5u + (size_t)length) {
                        memmove(stream->sync_buffer,
                                stream->sync_buffer + 5u + length,
                                stream->sync_length - 5u - length);
                        stream->sync_length -= 5u + (size_t)length;
                    }
                    if (wants_exit || id == 4u) {
                        break;
                    }
                }
            } else if (serving && stream->is_tcp) {
                uint8_t reply[512];
                size_t take = packet.payload_length < sizeof(reply) - 5u
                                  ? packet.payload_length
                                  : sizeof(reply) - 5u;
                memcpy(reply, "pong:", 5u);
                memcpy(reply + 5u, payload, take);
                serving = send_stream_data(conn, stream->remote_id,
                                           stream->local_id, reply,
                                           5u + take, 1);
            }
            break;
        }
        case CADB_CMD_OKAY:
            break;
        case CADB_CMD_CLSE: {
            fake_stream_t *stream = find_stream(server, packet.arg0);
            if (stream != NULL) {
                free(stream->sync_buffer);
                free(stream->send_data);
                memset(stream, 0, sizeof(*stream));
            }
            break;
        }
        default:
            serving = 0;
            break;
        }
        free(payload);
    }
    sock_close(conn);
}

static void *fake_adbd_main(void *arg)
{
    fake_adbd_t *server = (fake_adbd_t *)arg;
    while (!server->stop) {
        fd_set read_set;
        struct timeval wait_time;
        int ready;
        sock_t conn;
        FD_ZERO(&read_set);
        FD_SET(server->listener, &read_set);
        wait_time.tv_sec = 0;
        wait_time.tv_usec = 100000;
        ready = select(
#if defined(_WIN32)
            0,
#else
            server->listener + 1,
#endif
            &read_set, NULL, NULL, &wait_time);
        if (ready <= 0) {
            continue;
        }
        conn = accept(server->listener, NULL, NULL);
        if (conn == SOCK_INVALID) {
            continue;
        }
        server->connections++;
        serve_connection(server, conn);
    }
    return NULL;
}

static void fake_adbd_start(fake_adbd_t *server)
{
    struct sockaddr_in addr;
    struct sockaddr_in bound;
#if defined(_WIN32)
    int bound_length = (int)sizeof(bound);
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#else
    socklen_t bound_length = (socklen_t)sizeof(bound);
#endif
    memset(server, 0, sizeof(*server));
    server->listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(server->listener != SOCK_INVALID);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001u);
    addr.sin_port = htons(0u);
    assert(bind(server->listener, (struct sockaddr *)&addr, sizeof(addr)) ==
           0);
    assert(listen(server->listener, 8) == 0);
    assert(getsockname(server->listener, (struct sockaddr *)&bound,
                       &bound_length) == 0);
    server->port = ntohs(bound.sin_port);
    assert(server->port != 0u);
    store_file(server, "/data/local/tmp/seed.txt",
               (const uint8_t *)"seed-data", 9u);
    thread_start(&server->thread, fake_adbd_main, server);
}

static void fake_adbd_stop(fake_adbd_t *server)
{
    size_t i;
    server->stop = 1;
    thread_join(&server->thread);
    sock_close(server->listener);
    for (i = 0u; i < FAKE_MAX_FILES; ++i) {
        free(server->files[i].data);
    }
    for (i = 0u; i < FAKE_MAX_STREAMS; ++i) {
        free(server->streams[i].sync_buffer);
        free(server->streams[i].send_data);
    }
}

/* ---------------- CLI subprocess ---------------- */

static char g_output[16384];

/* Runs the CLI with the given argument tail; returns the exit code and
 * leaves combined stdout+stderr in g_output. */
static int run_cli(const char *arguments)
{
    char command[4096];
    FILE *pipe;
    size_t length = 0u;
    int status;

    (void)snprintf(command, sizeof(command), "\"%s\" %s 2>&1", CADB_CLI_PATH,
                   arguments);
    pipe = cli_popen(command, "r");
    assert(pipe != NULL);
    for (;;) {
        size_t take = fread(g_output + length, 1u,
                            sizeof(g_output) - 1u - length, pipe);
        length += take;
        if (take == 0u || length >= sizeof(g_output) - 1u) {
            break;
        }
    }
    g_output[length] = '\0';
    if (getenv("CADB_TEST_CLI_DEBUG") != NULL) {
        fprintf(stderr, "[cli] %s\n%s\n", command, g_output);
    }
    status = cli_pclose(pipe);
#if defined(_WIN32)
    return status;
#else
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
#endif
}

static void expect_contains(const char *needle)
{
    if (strstr(g_output, needle) == NULL) {
        fprintf(stderr, "expected output to contain: %s\ngot:\n%s\n", needle,
                g_output);
        assert(0);
    }
}

typedef struct forward_job {
    char arguments[512];
    int exit_code;
} forward_job_t;

static void *forward_main(void *arg)
{
    forward_job_t *job = (forward_job_t *)arg;
    job->exit_code = run_cli(job->arguments);
    return NULL;
}

int main(void)
{
    fake_adbd_t server;
    char args[2048];
    char local_path[512];
    char pulled_path[512];
    char apk_path[512];
    char split_path[512];
    int code;
    char state_path[512];
    char input_path[512];

    cadb_test_make_temp_path(state_path, sizeof(state_path),
                             "cadb-cli-state");
    remove(state_path);
#if defined(_WIN32)
    assert(_putenv_s("CADB_STATE", state_path) == 0);
    assert(_putenv_s("CADB_HOST", "") == 0);
    assert(_putenv_s("CADB_PORT", "") == 0);
#else
    assert(setenv("CADB_STATE", state_path, 1) == 0);
    assert(setenv("CADB_HOST", "", 1) == 0);
    assert(setenv("CADB_PORT", "", 1) == 0);
#endif
    fake_adbd_start(&server);

    /* version / help / usage / pair placeholder: no device needed. */
    code = run_cli("version");
    assert(code == 0);
    expect_contains("cadb 0.5.0");
    code = run_cli("--help");
    assert(code == 0);
    expect_contains("A lightweight ADB client in C11 \u2014 connect, "
                    "shell, transfer, install");
    expect_contains("https://cadb.weenas.com");
    expect_contains("forward");
    code = run_cli("pair 127.0.0.1:37000 123456");
    assert(code == 3);
    expect_contains("not yet supported");
    code = run_cli("nonsense");
    assert(code == 2);

    /* Empty state: devices explains where state lives. */
    code = run_cli("devices");
    assert(code == 0);
    expect_contains("List of devices attached");
    expect_contains("no known devices");
    expect_contains(state_path);

    /* A state path that cannot be saved warns instead of silently
     * leaving no default device. */
    {
        char blocker[512];
        char bad_state[1024];
        FILE *fp;
        cadb_test_make_temp_path(blocker, sizeof(blocker),
                                 "cadb-cli-blocker");
        fp = fopen(blocker, "w");
        assert(fp != NULL);
        assert(fclose(fp) == 0);
        (void)snprintf(bad_state, sizeof(bad_state), "%s/devices", blocker);
#if defined(_WIN32)
        assert(_putenv_s("CADB_STATE", bad_state) == 0);
#else
        assert(setenv("CADB_STATE", bad_state, 1) == 0);
#endif
        (void)snprintf(args, sizeof(args), "connect 127.0.0.1:%u",
                       (unsigned int)server.port);
        code = run_cli(args);
        assert(code == 0);
        expect_contains("cannot save the known-device list");
        expect_contains(bad_state);
#if defined(_WIN32)
        assert(_putenv_s("CADB_STATE", state_path) == 0);
#else
        assert(setenv("CADB_STATE", state_path, 1) == 0);
#endif
        remove(blocker);
    }

    /* connect / devices */
    (void)snprintf(args, sizeof(args), "connect 127.0.0.1:%u",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("connected to 127.0.0.1:");
    expect_contains("FakeTV");
    (void)snprintf(args, sizeof(args), "-s 127.0.0.1:%u devices",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("device");

    /* devices lists known devices without -s; the single known
     * device becomes the default for other commands. */
    code = run_cli("devices");
    assert(code == 0);
    expect_contains("List of devices attached");
    expect_contains("FakeTV");
    code = run_cli("shell echo default-device");
    assert(code == 0);
    expect_contains("default-device");

    /* An offline known device does not block default selection. */
    {
        FILE *fp = fopen(state_path, "a");
        assert(fp != NULL);
        assert(fputs("127.0.0.1 1\n", fp) >= 0);
        assert(fclose(fp) == 0);
    }
    code = run_cli("devices");
    assert(code == 0);
    expect_contains("offline");
    code = run_cli("shell echo still-default");
    assert(code == 0);
    expect_contains("still-default");
    code = run_cli("disconnect 127.0.0.1:1");
    assert(code == 0);
    expect_contains("disconnected");

    /* Two online devices: the most recently connected one is the
     * default; -s still overrides. */
    {
        fake_adbd_t server2;
        fake_adbd_start(&server2);
        (void)snprintf(args, sizeof(args), "connect 127.0.0.1:%u",
                       (unsigned int)server2.port);
        code = run_cli(args);
        assert(code == 0);
        code = run_cli("shell echo ambiguous");
        assert(code == 0);
        expect_contains("ambiguous");
        (void)snprintf(args, sizeof(args), "disconnect 127.0.0.1:%u",
                       (unsigned int)server2.port);
        code = run_cli(args);
        assert(code == 0);
        fake_adbd_stop(&server2);
    }

    /* Interactive PTY shell (forced; stdin is a redirected file). */
    cadb_test_make_temp_path(input_path, sizeof(input_path),
                             "cadb-cli-pty-input");
    {
        FILE *fp = fopen(input_path, "wb");
        assert(fp != NULL);
        assert(fputs("hello-pty\nexit\n", fp) >= 0);
        assert(fclose(fp) == 0);
    }
#if defined(_WIN32)
    assert(_putenv_s("CADB_FORCE_PTY", "1") == 0);
#else
    assert(setenv("CADB_FORCE_PTY", "1", 1) == 0);
#endif
    (void)snprintf(args, sizeof(args), "shell < %s", input_path);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("pty-ready");
    expect_contains("hello-pty");
    assert(server.pty_window_seen);
#if defined(_WIN32)
    assert(_putenv_s("CADB_FORCE_PTY", "") == 0);
#else
    assert(unsetenv("CADB_FORCE_PTY") == 0);
#endif
    remove(input_path);


    /* Usage errors and global-option parsing (no device needed). */
    code = run_cli("-h");
    assert(code == 0);
    expect_contains("Usage: cadb");
    code = run_cli("help");
    assert(code == 0);
    code = run_cli("--version");
    assert(code == 0);
    expect_contains("cadb 0.5.0");
    code = run_cli("");
    assert(code == 2);
    code = run_cli("--bogus version");
    assert(code == 2);
    expect_contains("unknown global option");
    code = run_cli("-P 0 version");
    assert(code == 2);
    expect_contains("invalid port");
    code = run_cli("-P notaport version");
    assert(code == 2);
    code = run_cli("--timeout 1 version");
    assert(code == 2);
    expect_contains("invalid timeout");
    code = run_cli("-s :5555 version");
    assert(code == 2);
    expect_contains("invalid endpoint");
    code = run_cli("connect a b");
    assert(code == 2);
    code = run_cli("connect :5555");
    assert(code == 2);
    expect_contains("invalid endpoint");
    code = run_cli("disconnect a b");
    assert(code == 2);
    code = run_cli("disconnect :5555");
    assert(code == 2);
    code = run_cli("disconnect 127.0.0.1:4242");
    assert(code == 1);
    expect_contains("no such known device");
    code = run_cli("devices --bogus");
    assert(code == 2);
    code = run_cli("exec");
    assert(code == 2);
    code = run_cli("stat");
    assert(code == 2);
    code = run_cli("list");
    assert(code == 2);
    code = run_cli("install");
    assert(code == 2);
    code = run_cli("forward 1");
    assert(code == 2);
    code = run_cli("push only-one");
    assert(code == 2);

    /* -H/-P and $CADB_HOST/$CADB_PORT select the device explicitly;
     * reconnecting a known device keeps a single state entry. */
    (void)snprintf(args, sizeof(args),
                   "-H 127.0.0.1 -P %u shell echo host-port",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("host-port");
    (void)snprintf(args, sizeof(args), "--host 127.0.0.1 --port %u connect",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("connected to 127.0.0.1:");
#if defined(_WIN32)
    {
        char port_text[16];
        (void)snprintf(port_text, sizeof(port_text), "%u",
                       (unsigned int)server.port);
        assert(_putenv_s("CADB_HOST", "127.0.0.1") == 0);
        assert(_putenv_s("CADB_PORT", port_text) == 0);
    }
#else
    {
        char port_text[16];
        (void)snprintf(port_text, sizeof(port_text), "%u",
                       (unsigned int)server.port);
        assert(setenv("CADB_HOST", "127.0.0.1", 1) == 0);
        assert(setenv("CADB_PORT", port_text, 1) == 0);
    }
#endif
    code = run_cli("shell echo env-device");
    assert(code == 0);
    expect_contains("env-device");
#if defined(_WIN32)
    assert(_putenv_s("CADB_HOST", "") == 0);
    assert(_putenv_s("CADB_PORT", "bogus") == 0);
#else
    assert(setenv("CADB_HOST", "", 1) == 0);
    assert(setenv("CADB_PORT", "bogus", 1) == 0);
#endif
    code = run_cli("shell echo after-bogus-env-port");
    assert(code == 0);
    expect_contains("after-bogus-env-port");
#if defined(_WIN32)
    assert(_putenv_s("CADB_PORT", "") == 0);
#else
    assert(setenv("CADB_PORT", "", 1) == 0);
#endif

    /* Corrupt/duplicate state lines are ignored; the valid most
     * recent entry still becomes the default. */
    {
        FILE *fp = fopen(state_path, "a");
        assert(fp != NULL);
        assert(fputs("garbage-line\n", fp) >= 0);
        assert(fputs("127.0.0.1 0\n", fp) >= 0);
        assert(fputs("127.0.0.1 99999\n", fp) >= 0);
        (void)fprintf(fp, "127.0.0.1 %u\n", (unsigned int)server.port);
        assert(fclose(fp) == 0);
    }
    code = run_cli("devices");
    assert(code == 0);
    expect_contains("FakeTV");
    code = run_cli("shell echo corrupt-state-ok");
    assert(code == 0);
    expect_contains("corrupt-state-ok");

    /* Non-TTY line shell: blank lines, commands, exit/quit. */
    cadb_test_make_temp_path(input_path, sizeof(input_path),
                             "cadb-cli-line-input");
    {
        FILE *fp = fopen(input_path, "wb");
        assert(fp != NULL);
        assert(fputs("\n\necho line-one\r\necho line-two\nexit\n"
                     "echo never-run\n", fp) >= 0);
        assert(fclose(fp) == 0);
    }
    (void)snprintf(args, sizeof(args), "shell < %s", input_path);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("line-one");
    expect_contains("line-two");
    {
        FILE *fp = fopen(input_path, "wb");
        assert(fp != NULL);
        assert(fputs("quit\n", fp) >= 0);
        assert(fclose(fp) == 0);
    }
    code = run_cli(args);
    assert(code == 0);
    remove(input_path);

    /* PTY shell propagates the remote exit code. */
    cadb_test_make_temp_path(input_path, sizeof(input_path),
                             "cadb-cli-pty-exit");
    {
        FILE *fp = fopen(input_path, "wb");
        assert(fp != NULL);
        assert(fputs("exit 5\n", fp) >= 0);
        assert(fclose(fp) == 0);
    }
#if defined(_WIN32)
    assert(_putenv_s("CADB_FORCE_PTY", "1") == 0);
#else
    assert(setenv("CADB_FORCE_PTY", "1", 1) == 0);
#endif
    (void)snprintf(args, sizeof(args), "shell < %s", input_path);
    code = run_cli(args);
    assert(code == 5);
#if defined(_WIN32)
    assert(_putenv_s("CADB_FORCE_PTY", "") == 0);
#else
    assert(unsetenv("CADB_FORCE_PTY") == 0);
#endif
    remove(input_path);

    /* ls alias and multi-word shell command joining. */
    code = run_cli("ls /data/local/tmp");
    assert(code == 0);
    expect_contains("seed.txt");
    code = run_cli("shell echo one two three");
    assert(code == 0);
    expect_contains("one two three");


    /* Default selection fallbacks, driven by state-file order
     * (most recent first). */
    {
        FILE *fp = fopen(state_path, "w");
        assert(fp != NULL);
        assert(fputs("127.0.0.1 1\n", fp) >= 0);
        (void)fprintf(fp, "127.0.0.1 %u\n", (unsigned int)server.port);
        assert(fclose(fp) == 0);
    }
    code = run_cli("shell echo fallback-online");
    assert(code == 0);
    expect_contains("fallback-online");
    {
        FILE *fp = fopen(state_path, "w");
        assert(fp != NULL);
        assert(fputs("127.0.0.1 1\n127.0.0.1 2\n", fp) >= 0);
        assert(fclose(fp) == 0);
    }
    code = run_cli("shell echo none-online");
    assert(code == 1);
    expect_contains("none of the 2 known devices is online");
    {
        fake_adbd_t server3;
        FILE *fp;
        fake_adbd_start(&server3);
        fp = fopen(state_path, "w");
        assert(fp != NULL);
        assert(fputs("127.0.0.1 1\n", fp) >= 0);
        (void)fprintf(fp, "127.0.0.1 %u\n", (unsigned int)server.port);
        (void)fprintf(fp, "127.0.0.1 %u\n", (unsigned int)server3.port);
        assert(fclose(fp) == 0);
        code = run_cli("shell echo too-many");
        assert(code == 1);
        expect_contains("2 devices online; select one with -s");
        fake_adbd_stop(&server3);
    }
    /* Restore the single known device for the remaining tests. */
    (void)snprintf(args, sizeof(args), "connect 127.0.0.1:%u",
                   (unsigned int)server.port);
    code = run_cli("disconnect");
    assert(code == 0);
    code = run_cli(args);
    assert(code == 0);

    /* Connect to an offline endpoint fails without registering it. */
    code = run_cli("connect 127.0.0.1:1");
    assert(code == 1);
    code = run_cli("devices");
    assert(code == 0);
    expect_contains("FakeTV");

    /* disconnect forgets the device; no default remains. */
    (void)snprintf(args, sizeof(args), "disconnect 127.0.0.1:%u",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    code = run_cli("shell echo nobody-home");
    assert(code == 1);
    expect_contains("no device known");
    (void)snprintf(args, sizeof(args), "connect 127.0.0.1:%u",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);

    /* shell: stdout, stderr and exit-code propagation */
    (void)snprintf(args, sizeof(args), "-s 127.0.0.1:%u shell echo hello-cli",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("hello-cli");
    (void)snprintf(args, sizeof(args), "-s 127.0.0.1:%u shell fail-me",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 7);
    expect_contains("boom");

    /* exec: raw service */
    (void)snprintf(args, sizeof(args),
                   "-s 127.0.0.1:%u exec shell:echo raw-service",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("raw-service");

    /* push / stat / list / pull round trip */
    cadb_test_make_temp_path(local_path, sizeof(local_path), "cadb-cli-push");
    {
        FILE *fp = fopen(local_path, "wb");
        assert(fp != NULL);
        assert(fwrite("cli-payload", 1u, 11u, fp) == 11u);
        assert(fclose(fp) == 0);
    }
    (void)snprintf(args, sizeof(args),
                   "-s 127.0.0.1:%u push %s /data/local/tmp/cli.txt",
                   (unsigned int)server.port, local_path);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("pushed");
    {
        fake_file_t *file = find_file(&server, "/data/local/tmp/cli.txt");
        assert(file != NULL && file->length == 11u);
        assert(memcmp(file->data, "cli-payload", 11u) == 0);
    }
    (void)snprintf(args, sizeof(args),
                   "-s 127.0.0.1:%u stat /data/local/tmp/cli.txt",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("size: 11");
    (void)snprintf(args, sizeof(args),
                   "-s 127.0.0.1:%u stat /data/local/tmp/missing.txt",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 1);
    expect_contains("not found");
    (void)snprintf(args, sizeof(args), "-s 127.0.0.1:%u list /data/local/tmp",
                   (unsigned int)server.port);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("seed.txt");
    expect_contains("cli.txt");
    cadb_test_make_temp_path(pulled_path, sizeof(pulled_path), "cadb-cli-pull");
    (void)snprintf(args, sizeof(args),
                   "-s 127.0.0.1:%u pull /data/local/tmp/seed.txt %s",
                   (unsigned int)server.port, pulled_path);
    code = run_cli(args);
    assert(code == 0);
    {
        char buffer[64] = {0};
        FILE *fp = fopen(pulled_path, "rb");
        assert(fp != NULL);
        assert(fread(buffer, 1u, sizeof(buffer) - 1u, fp) == 9u);
        assert(fclose(fp) == 0);
        assert(strcmp(buffer, "seed-data") == 0);
    }

    /* install: single APK, then a split set */
    cadb_test_make_temp_path(apk_path, sizeof(apk_path), "cadb-cli-base");
    cadb_test_make_temp_path(split_path, sizeof(split_path), "cadb-cli-split");
    {
        FILE *fp = fopen(apk_path, "wb");
        assert(fp != NULL);
        assert(fwrite("base-apk", 1u, 8u, fp) == 8u);
        assert(fclose(fp) == 0);
        fp = fopen(split_path, "wb");
        assert(fp != NULL);
        assert(fwrite("split-apk", 1u, 9u, fp) == 9u);
        assert(fclose(fp) == 0);
    }
    (void)snprintf(args, sizeof(args), "-s 127.0.0.1:%u install %s",
                   (unsigned int)server.port, apk_path);
    code = run_cli(args);
    assert(code == 0);
    expect_contains("Success");
    assert(strstr(server.last_install, "pm install -r") != NULL);
    (void)snprintf(args, sizeof(args),
                   "-s 127.0.0.1:%u install %s %s",
                   (unsigned int)server.port, apk_path, split_path);
    code = run_cli(args);
    assert(code == 0);
    assert(strstr(server.last_install, "pm install-multiple -r") != NULL);

    /* forward --once: bridge one local connection to the fake tcp echo */
    {
        forward_job_t job;
        test_thread_t thread;
        sock_t client = SOCK_INVALID;
        struct sockaddr_in addr;
        char reply[64] = {0};
        size_t received = 0u;
        int attempt;

        memset(&job, 0, sizeof(job));
        job.exit_code = -1;
        (void)snprintf(job.arguments, sizeof(job.arguments),
                       "-s 127.0.0.1:%u forward --once 18741 9999",
                       (unsigned int)server.port);
        thread_start(&thread, forward_main, &job);
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(0x7f000001u);
        addr.sin_port = htons(18741u);
        for (attempt = 0; attempt < 50 && client == SOCK_INVALID; ++attempt) {
            client = socket(AF_INET, SOCK_STREAM, 0);
            assert(client != SOCK_INVALID);
            if (connect(client, (struct sockaddr *)&addr, sizeof(addr)) !=
                0) {
                sock_close(client);
                client = SOCK_INVALID;
#if defined(_WIN32)
                Sleep(100);
#else
                {
                    struct timespec pause_time = {0, 100000000L};
                    nanosleep(&pause_time, NULL);
                }
#endif
            }
        }
        assert(client != SOCK_INVALID);
        assert(sock_send_all(client, (const uint8_t *)"ping", 4u));
        while (received < sizeof(reply) - 1u) {
#if defined(_WIN32)
            int n = recv(client, reply + received,
                         (int)(sizeof(reply) - 1u - received), 0);
#else
            ssize_t n = recv(client, reply + received,
                             sizeof(reply) - 1u - received, 0);
#endif
            if (n <= 0) {
                break;
            }
            received += (size_t)n;
            if (strstr(reply, "pong:ping") != NULL) {
                break;
            }
        }
        sock_close(client);
        thread_join(&thread);
        assert(strstr(reply, "pong:ping") != NULL);
        assert(job.exit_code == 0);
    }

    code = run_cli("disconnect");
    assert(code == 0);
    expect_contains("disconnected all");
    fake_adbd_stop(&server);
    remove(state_path);
    remove(local_path);
    remove(pulled_path);
    remove(apk_path);
    remove(split_path);
    printf("cadb CLI tests passed (%u device connections)\n",
           server.connections);
    return 0;
}

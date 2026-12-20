/* SPDX-License-Identifier: MIT */
/*
 * Layer-1 integration tests: a fake adbd speaking the real ADB wire
 * protocol over a loopback TCP socket, exercised through the public cadb
 * API on the built-in POSIX/Winsock transport. Unlike the mock-transport
 * unit tests, this covers real socket framing, partial reads/writes, flow
 * control acknowledgements and concurrent stream demultiplexing end to end.
 *
 * Every wait is bounded (client timeout 3 s, server socket timeout 5 s,
 * CTest timeout 60 s) so a regression fails instead of hanging CI.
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
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#endif

#define CLIENT_TIMEOUT_MS 3000u
#define SERVER_TIMEOUT_MS 5000u
#define FAKE_MAX_PAYLOAD 65536u

/* ---------------- portable socket/thread helpers ---------------- */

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

static int sock_set_timeout(sock_t sock, uint32_t timeout_ms)
{
#if defined(_WIN32)
    DWORD value = (DWORD)timeout_ms;
    return setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&value,
                      sizeof(value)) == 0 &&
           setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&value,
                      sizeof(value)) == 0;
#else
    struct timeval value;
    value.tv_sec = (time_t)(timeout_ms / 1000u);
    value.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
    return setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &value,
                      sizeof(value)) == 0 &&
           setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &value,
                      sizeof(value)) == 0;
#endif
}

/* The ADB protocol is a small-packet request/response exchange; without
 * TCP_NODELAY the header/payload split of each packet stalls on the
 * peer's delayed ACK (tens to hundreds of ms per packet). Real adbd
 * sockets run with Nagle disabled, so the fake does the same. */
static void sock_tune(sock_t sock)
{
    int one = 1;
    (void)setsockopt(sock, IPPROTO_TCP, TCP_NODELAY,
#if defined(_WIN32)
                     (const char *)&one,
#else
                     &one,
#endif
                     sizeof(one));
#ifdef TCP_QUICKACK
    (void)setsockopt(sock, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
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
#ifdef TCP_QUICKACK
        {
            int one = 1;
            (void)setsockopt(sock, IPPROTO_TCP, TCP_QUICKACK, &one,
                             sizeof(one));
        }
#endif
    }
    return 1;
}

/* Creates a listening socket on 127.0.0.1 with an ephemeral port. */
static sock_t sock_listen_loopback(uint16_t *out_port)
{
    sock_t sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    struct sockaddr_in bound;
#if defined(_WIN32)
    int bound_length = (int)sizeof(bound);
#else
    socklen_t bound_length = (socklen_t)sizeof(bound);
#endif
    assert(sock != SOCK_INVALID);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001u);
    addr.sin_port = htons(0u);
    assert(bind(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(sock, 4) == 0);
    assert(getsockname(sock, (struct sockaddr *)&bound, &bound_length) == 0);
    *out_port = ntohs(bound.sin_port);
    assert(*out_port != 0u);
    return sock;
}

/* Accept with a bounded wait so a broken client cannot hang the test. */
static sock_t sock_accept_timeout(sock_t listener)
{
    fd_set read_set;
    struct timeval value;
    int ready;
    FD_ZERO(&read_set);
#if defined(_WIN32)
    FD_SET(listener, &read_set);
#else
    FD_SET(listener, &read_set);
#endif
    value.tv_sec = (long)(SERVER_TIMEOUT_MS / 1000u);
    value.tv_usec = 0;
    ready = select(
#if defined(_WIN32)
        0,
#else
        listener + 1,
#endif
        &read_set, NULL, NULL, &value);
    if (ready <= 0) {
        return SOCK_INVALID;
    }
    return accept(listener, NULL, NULL);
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
    thread->handle =
        CreateThread(NULL, 0, thread_trampoline, thread, 0, NULL);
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

typedef enum auth_mode {
    AUTH_MODE_NONE = 0,      /* CNXN answered with CNXN directly */
    AUTH_MODE_SIGNATURE,     /* challenge, accept the signature */
    AUTH_MODE_PUBLIC_KEY,    /* challenge, reject signature, accept key */
    AUTH_MODE_REJECT_ALL     /* challenge forever: client must give up */
} auth_mode_t;

typedef enum fault_mode {
    FAULT_NONE = 0,
    FAULT_DROP_MID_STREAM,       /* close the socket after a partial WRTE */
    FAULT_MALFORMED_MID_STREAM,  /* garbage header after OPEN */
    FAULT_MALFORMED_HANDSHAKE,   /* garbage header instead of CNXN/AUTH */
    FAULT_REFUSE_OPEN            /* CLSE every OPEN */
} fault_mode_t;

#define FAKE_MAX_FILES 16u
#define FAKE_MAX_STREAMS 16u

typedef struct fake_file {
    int used;
    char path[256];
    uint8_t *data;
    size_t length;
} fake_file_t;

typedef enum stream_kind {
    STREAM_GENERIC = 0,
    STREAM_SYNC,
    STREAM_TCP
} stream_kind_t;

typedef struct fake_stream {
    int used;
    uint32_t local_id;  /* id chosen by the client (OPEN arg0) */
    uint32_t remote_id; /* id chosen by this fake device */
    stream_kind_t kind;
    /* SYNC record reassembly. */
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
    auth_mode_t auth_mode;
    fault_mode_t fault;
    fake_file_t files[FAKE_MAX_FILES];
    fake_stream_t streams[FAKE_MAX_STREAMS];
    uint32_t next_remote_id;
    /* Counters asserted after the server thread has been joined. */
    unsigned cnxn_count;
    unsigned signature_count;
    unsigned public_key_count;
    unsigned open_count;
    char install_service[512];
    /* Concurrent-stream rendezvous: both hold streams must be open
     * before either receives data. */
    unsigned hold_count;
    uint32_t hold_local[2];
    uint32_t hold_remote[2];
    char hold_name[2][64];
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

static int server_send_packet(sock_t sock, uint32_t command, uint32_t arg0,
                              uint32_t arg1, const uint8_t *payload,
                              uint32_t length)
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

static int server_send_cnxn(sock_t sock)
{
    static const char banner[] =
        "device::ro.product.model=FakeTV;features=shell_v2,cmd";
    return server_send_packet(sock, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION,
                              FAKE_MAX_PAYLOAD, (const uint8_t *)banner,
                              (uint32_t)(sizeof(banner) - 1u));
}

static int server_send_auth_token(sock_t sock)
{
    uint8_t token[CADB_AUTH_TOKEN_SIZE];
    memset(token, 0xa5, sizeof(token));
    return server_send_packet(sock, CADB_CMD_AUTH, CADB_AUTH_TOKEN, 0u, token,
                              (uint32_t)sizeof(token));
}

/* Sends payload as WRTE packets of at most chunk bytes, then optionally
 * closes the stream. Real adbd may split at any boundary. */
static int server_send_stream_data(sock_t sock, uint32_t remote_id,
                                   uint32_t local_id, const uint8_t *data,
                                   size_t length, size_t chunk, int close_it)
{
    size_t offset = 0u;
    if (chunk == 0u) {
        chunk = length > 0u ? length : 1u;
    }
    while (offset < length) {
        size_t take = length - offset < chunk ? length - offset : chunk;
        if (!server_send_packet(sock, CADB_CMD_WRTE, remote_id, local_id,
                                data + offset, (uint32_t)take)) {
            return 0;
        }
        offset += take;
    }
    if (close_it) {
        return server_send_packet(sock, CADB_CMD_CLSE, remote_id, local_id,
                                  NULL, 0u);
    }
    return 1;
}

static fake_file_t *fake_find_file(fake_adbd_t *server, const char *path)
{
    size_t i;
    for (i = 0u; i < FAKE_MAX_FILES; ++i) {
        if (server->files[i].used &&
            strcmp(server->files[i].path, path) == 0) {
            return &server->files[i];
        }
    }
    return NULL;
}

static void fake_store_file(fake_adbd_t *server, const char *path,
                            const uint8_t *data, size_t length)
{
    fake_file_t *file = fake_find_file(server, path);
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

static void fake_delete_file(fake_adbd_t *server, const char *path)
{
    fake_file_t *file = fake_find_file(server, path);
    if (file != NULL) {
        free(file->data);
        memset(file, 0, sizeof(*file));
    }
}

static fake_stream_t *fake_find_stream(fake_adbd_t *server, uint32_t local_id)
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

/* Builds one shell v2 record; returns the new buffer length. */
static size_t append_v2_record(uint8_t *out, size_t offset, uint8_t id,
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
        (void)snprintf(server->install_service,
                       sizeof(server->install_service), "shell,v2:%s",
                       command);
        if (strstr(command, "bad") != NULL) {
            length = append_v2_record(records, length, CADB_SHELL_V2_STDOUT,
                                      "Failure [INSTALL_FAILED]\n");
            exit_code = 1u;
        } else {
            length = append_v2_record(records, length, CADB_SHELL_V2_STDOUT,
                                      "Success\n");
        }
    } else if (strncmp(command, "rm -f -- ", 9u) == 0) {
        fake_delete_file(server, command + 9);
    } else if (strcmp(command, "v2-demo") == 0) {
        length = append_v2_record(records, length, CADB_SHELL_V2_STDOUT,
                                  "out\n");
        length = append_v2_record(records, length, CADB_SHELL_V2_STDERR,
                                  "err\n");
        exit_code = 3u;
    } else if (strncmp(command, "echo ", 5u) == 0) {
        char text[256];
        (void)snprintf(text, sizeof(text), "%s\n", command + 5);
        length = append_v2_record(records, length, CADB_SHELL_V2_STDOUT,
                                  text);
    } else {
        length = append_v2_record(records, length, CADB_SHELL_V2_STDOUT,
                                  "ok\n");
    }
    /* Exit record payload is one raw byte, not text. */
    records[length] = (uint8_t)CADB_SHELL_V2_EXIT;
    store_le32(records + length + 1u, 1u);
    records[length + 5u] = exit_code;
    length += 6u;
    /* Odd chunk size splits v2 records across WRTE packets. */
    return server_send_stream_data(sock, remote_id, local_id, records, length,
                                   13u, 1);
}

static int handle_shell_plain(sock_t sock, uint32_t remote_id,
                              uint32_t local_id, const char *command)
{
    if (strcmp(command, "big") == 0) {
        /* 200 KiB of pattern across many WRTE packets: exercises the
         * client's per-WRTE OKAY flow control over a real socket. */
        size_t total = 200u * 1024u;
        size_t offset = 0u;
        uint8_t chunk[16384];
        while (offset < total) {
            size_t take = total - offset < sizeof(chunk)
                              ? total - offset
                              : sizeof(chunk);
            size_t i;
            for (i = 0u; i < take; ++i) {
                chunk[i] = (uint8_t)((offset + i) % 251u);
            }
            if (!server_send_packet(sock, CADB_CMD_WRTE, remote_id, local_id,
                                    chunk, (uint32_t)take)) {
                return 0;
            }
            offset += take;
        }
        return server_send_packet(sock, CADB_CMD_CLSE, remote_id, local_id,
                                  NULL, 0u);
    }
    if (strncmp(command, "echo ", 5u) == 0) {
        char text[256];
        int written = snprintf(text, sizeof(text), "%s\n", command + 5);
        assert(written > 0);
        return server_send_stream_data(sock, remote_id, local_id,
                                       (const uint8_t *)text,
                                       (size_t)written, 3u, 1);
    }
    return server_send_stream_data(sock, remote_id, local_id,
                                   (const uint8_t *)"ok\n", 3u, 0u, 1);
}

/* Returns 1 to keep serving, 0 when the connection should be dropped. */
static int handle_open(fake_adbd_t *server, sock_t sock, uint32_t local_id,
                       const char *service)
{
    fake_stream_t *stream = NULL;
    uint32_t remote_id;
    size_t i;

    server->open_count++;
    if (server->fault == FAULT_REFUSE_OPEN) {
        return server_send_packet(sock, CADB_CMD_CLSE, 0u, local_id, NULL,
                                  0u);
    }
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

    if (!server_send_packet(sock, CADB_CMD_OKAY, remote_id, local_id, NULL,
                            0u)) {
        return 0;
    }
    if (server->fault == FAULT_DROP_MID_STREAM) {
        (void)server_send_packet(sock, CADB_CMD_WRTE, remote_id, local_id,
                                 (const uint8_t *)"partial-", 8u);
        return 0; /* drop the whole connection mid-stream */
    }
    if (server->fault == FAULT_MALFORMED_MID_STREAM) {
        uint8_t garbage[CADB_HEADER_SIZE];
        memset(garbage, 0xff, sizeof(garbage));
        return sock_send_all(sock, garbage, sizeof(garbage));
    }
    if (strncmp(service, "shell,v2:", 9u) == 0) {
        return handle_shell_v2(server, sock, remote_id, local_id,
                               service + 9);
    }
    if (strncmp(service, "shell:", 6u) == 0) {
        const char *command = service + 6;
        if (strncmp(command, "hold-", 5u) == 0) {
            unsigned slot = server->hold_count;
            assert(slot < 2u);
            server->hold_local[slot] = local_id;
            server->hold_remote[slot] = remote_id;
            (void)snprintf(server->hold_name[slot],
                           sizeof(server->hold_name[slot]), "%s", command + 5);
            server->hold_count++;
            if (server->hold_count == 2u) {
                unsigned j;
                for (j = 0u; j < 2u; ++j) {
                    char text[96];
                    int written = snprintf(text, sizeof(text), "held-%s\n",
                                           server->hold_name[j]);
                    assert(written > 0);
                    if (!server_send_stream_data(
                            sock, server->hold_remote[j],
                            server->hold_local[j], (const uint8_t *)text,
                            (size_t)written, 0u, 1)) {
                        return 0;
                    }
                }
                server->hold_count = 0u;
            }
            return 1;
        }
        return handle_shell_plain(sock, remote_id, local_id, command);
    }
    if (strncmp(service, "exec:", 5u) == 0) {
        return handle_shell_plain(sock, remote_id, local_id, service + 5);
    }
    if (strcmp(service, "sync:") == 0) {
        stream->kind = STREAM_SYNC;
        return 1;
    }
    if (strncmp(service, "tcp:", 4u) == 0) {
        stream->kind = STREAM_TCP;
        return 1;
    }
    /* Unknown service: refuse like adbd does. The stream was already
     * OKAYed above, so close it; clients see a clean EOF. To exercise a
     * true OPEN refusal, tests use FAULT_REFUSE_OPEN instead. */
    stream->used = 0;
    return server_send_packet(sock, CADB_CMD_CLSE, remote_id, local_id, NULL,
                              0u);
}

static int sync_send_reply(sock_t sock, fake_stream_t *stream,
                           const uint8_t *data, size_t length)
{
    /* Split SYNC replies across WRTE packets at an awkward boundary. */
    return server_send_stream_data(sock, stream->remote_id, stream->local_id,
                                   data, length, 4096u, 0);
}

static int sync_reply_fail(sock_t sock, fake_stream_t *stream,
                           const char *message)
{
    uint8_t header[8];
    memcpy(header, "FAIL", 4u);
    store_le32(header + 4u, (uint32_t)strlen(message));
    return sync_send_reply(sock, stream, header, sizeof(header)) &&
           sync_send_reply(sock, stream, (const uint8_t *)message,
                           strlen(message));
}

/* Processes complete SYNC records buffered on the stream. */
static int handle_sync_records(fake_adbd_t *server, sock_t sock,
                               fake_stream_t *stream)
{
    while (stream->sync_length >= 8u) {
        char tag[5];
        uint32_t length = load_le32(stream->sync_buffer + 4u);
        size_t record_length;
        char argument[1200];

        memcpy(tag, stream->sync_buffer, 4u);
        tag[4] = '\0';
        /* DONE carries the file size in its length field but has no
         * payload; every other record is header + length bytes. */
        record_length =
            strcmp(tag, "DONE") == 0 ? 8u : 8u + (size_t)length;
        if (stream->sync_length < record_length) {
            return 1; /* wait for the rest of the record */
        }
        /* Only path-carrying records need the argument copy; DATA
         * payloads are read straight from the reassembly buffer. */
        if (strcmp(tag, "DATA") != 0 && strcmp(tag, "DONE") != 0) {
            assert(length < sizeof(argument));
            memcpy(argument, stream->sync_buffer + 8u, length);
            argument[length] = '\0';
        } else {
            argument[0] = '\0';
        }

        if (strcmp(tag, "STAT") == 0) {
            uint8_t reply[16];
            fake_file_t *file = fake_find_file(server, argument);
            memcpy(reply, "STAT", 4u);
            store_le32(reply + 4u, file != NULL ? 0100644u : 0u);
            store_le32(reply + 8u,
                       file != NULL ? (uint32_t)file->length : 0u);
            store_le32(reply + 12u, file != NULL ? 1700000000u : 0u);
            if (!sync_send_reply(sock, stream, reply, sizeof(reply))) {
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
                if (!sync_send_reply(sock, stream, dent, sizeof(dent)) ||
                    !sync_send_reply(sock, stream, (const uint8_t *)base,
                                     strlen(base))) {
                    return 0;
                }
            }
            {
                uint8_t done[20];
                memset(done, 0, sizeof(done));
                memcpy(done, "DONE", 4u);
                if (!sync_send_reply(sock, stream, done, sizeof(done))) {
                    return 0;
                }
            }
        } else if (strcmp(tag, "RECV") == 0) {
            fake_file_t *file = fake_find_file(server, argument);
            if (file == NULL) {
                if (!sync_reply_fail(sock, stream,
                                     "No such file or directory")) {
                    return 0;
                }
            } else {
                size_t offset = 0u;
                uint8_t done[8] = {'D', 'O', 'N', 'E', 0, 0, 0, 0};
                while (offset < file->length) {
                    size_t take = file->length - offset < 8192u
                                      ? file->length - offset
                                      : 8192u;
                    uint8_t header[8];
                    memcpy(header, "DATA", 4u);
                    store_le32(header + 4u, (uint32_t)take);
                    if (!sync_send_reply(sock, stream, header,
                                         sizeof(header)) ||
                        !sync_send_reply(sock, stream, file->data + offset,
                                         take)) {
                        return 0;
                    }
                    offset += take;
                }
                if (!sync_send_reply(sock, stream, done, sizeof(done))) {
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
            assert(length == (uint32_t)stream->send_length);
            fake_store_file(server, stream->send_path, stream->send_data,
                            stream->send_length);
            stream->send_length = 0u;
            if (!sync_send_reply(sock, stream, okay, sizeof(okay))) {
                return 0;
            }
        } else {
            if (!sync_reply_fail(sock, stream, "unknown sync request")) {
                return 0;
            }
        }

        memmove(stream->sync_buffer, stream->sync_buffer + record_length,
                stream->sync_length - record_length);
        stream->sync_length -= record_length;
    }
    return 1;
}

static void *fake_adbd_main(void *arg)
{
    fake_adbd_t *server = (fake_adbd_t *)arg;
    sock_t conn = sock_accept_timeout(server->listener);
    int serving = 1;

    if (conn == SOCK_INVALID) {
        return NULL;
    }
    (void)sock_set_timeout(conn, SERVER_TIMEOUT_MS);
    sock_tune(conn);
    while (serving) {
        uint8_t header[CADB_HEADER_SIZE];
        cadb_packet_t packet;
        uint8_t *payload = NULL;

        if (!sock_recv_exact(conn, header, sizeof(header))) {
            break;
        }
        if (cadb_decode_header(header, &packet) != CADB_OK ||
            packet.payload_length > FAKE_MAX_PAYLOAD) {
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
        case CADB_CMD_CNXN:
            server->cnxn_count++;
            if (server->fault == FAULT_MALFORMED_HANDSHAKE) {
                uint8_t garbage[CADB_HEADER_SIZE];
                memset(garbage, 0xff, sizeof(garbage));
                serving = sock_send_all(conn, garbage, sizeof(garbage));
            } else if (server->auth_mode == AUTH_MODE_NONE) {
                serving = server_send_cnxn(conn);
            } else {
                serving = server_send_auth_token(conn);
            }
            break;
        case CADB_CMD_AUTH:
            if (packet.arg0 == CADB_AUTH_SIGNATURE) {
                server->signature_count++;
                serving = server->auth_mode == AUTH_MODE_SIGNATURE
                              ? server_send_cnxn(conn)
                              : server_send_auth_token(conn);
            } else if (packet.arg0 == CADB_AUTH_RSAPUBLICKEY) {
                server->public_key_count++;
                serving = server->auth_mode == AUTH_MODE_PUBLIC_KEY
                              ? server_send_cnxn(conn)
                              : server_send_auth_token(conn);
            } else {
                serving = 0;
            }
            break;
        case CADB_CMD_OPEN:
            serving = handle_open(server, conn, packet.arg0,
                                  payload != NULL ? (const char *)payload
                                                  : "");
            break;
        case CADB_CMD_WRTE: {
            fake_stream_t *stream = fake_find_stream(server, packet.arg0);
            if (stream == NULL) {
                serving = server_send_packet(conn, CADB_CMD_CLSE, packet.arg1,
                                             packet.arg0, NULL, 0u);
                break;
            }
            /* Flow-control acknowledgement for the client's WRTE. */
            serving = server_send_packet(conn, CADB_CMD_OKAY,
                                         stream->remote_id, stream->local_id,
                                         NULL, 0u);
            if (serving && stream->kind == STREAM_SYNC) {
                buffer_append(&stream->sync_buffer, &stream->sync_length,
                              &stream->sync_capacity, payload,
                              packet.payload_length);
                serving = handle_sync_records(server, conn, stream);
            } else if (serving && stream->kind == STREAM_TCP) {
                uint8_t reply[512];
                size_t take = packet.payload_length < sizeof(reply) - 5u
                                  ? packet.payload_length
                                  : sizeof(reply) - 5u;
                memcpy(reply, "pong:", 5u);
                memcpy(reply + 5u, payload, take);
                serving = server_send_stream_data(
                    conn, stream->remote_id, stream->local_id, reply,
                    5u + take, 0u, 1);
            }
            break;
        }
        case CADB_CMD_OKAY:
            break; /* acknowledgement of a server WRTE */
        case CADB_CMD_CLSE: {
            fake_stream_t *stream = fake_find_stream(server, packet.arg0);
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
    return NULL;
}

static void fake_adbd_start(fake_adbd_t *server, auth_mode_t auth_mode,
                            fault_mode_t fault)
{
    memset(server, 0, sizeof(*server));
    server->auth_mode = auth_mode;
    server->fault = fault;
    server->listener = sock_listen_loopback(&server->port);
    /* Seed one remote file for stat/list/pull checks. */
    fake_store_file(server, "/data/local/tmp/seed.txt",
                    (const uint8_t *)"seed-data", 9u);
    thread_start(&server->thread, fake_adbd_main, server);
}

static void fake_adbd_stop(fake_adbd_t *server)
{
    size_t i;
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

/* ---------------- client fixture ---------------- */

typedef struct fixture {
    fake_adbd_t server;
    cadb_net_t *net;
    cadb_t *adb;
    cadb_socket_t handle;
    unsigned sign_calls;
    unsigned public_key_calls;
} fixture_t;

static cadb_err_t fixture_sign(void *context, const uint8_t *challenge,
                               size_t challenge_length, uint8_t *signature,
                               size_t signature_capacity,
                               size_t *out_length)
{
    fixture_t *fixture = (fixture_t *)context;
    size_t i;
    assert(challenge_length == CADB_AUTH_TOKEN_SIZE);
    for (i = 0u; i < challenge_length; ++i) {
        assert(challenge[i] == 0xa5u);
    }
    assert(signature_capacity >= 256u);
    memset(signature, 0x5a, 256u);
    *out_length = 256u;
    fixture->sign_calls++;
    return CADB_OK;
}

static cadb_err_t fixture_public_key(void *context, uint8_t *public_key,
                                     size_t capacity, size_t *out_length)
{
    fixture_t *fixture = (fixture_t *)context;
    static const char key[] = "QUJDREVGRw== cadb-integration@test";
    assert(capacity >= sizeof(key));
    memcpy(public_key, key, sizeof(key) - 1u);
    *out_length = sizeof(key) - 1u;
    fixture->public_key_calls++;
    return CADB_OK;
}

/* Starts the fake device and connects through the built-in transport.
 * Returns the cadb_connect result so auth-failure cases can assert it. */
static cadb_err_t fixture_connect(fixture_t *fixture, auth_mode_t auth_mode,
                                  fault_mode_t fault)
{
    cadb_net_config_t net_config = {NULL, NULL, CLIENT_TIMEOUT_MS};
    cadb_endpoint_t endpoint;
    cadb_config_t adb_config = {0};

    memset(fixture, 0, sizeof(*fixture));
    fixture->handle = CADB_INVALID_SOCKET;
    fake_adbd_start(&fixture->server, auth_mode, fault);

    assert(cadb_net_create(&net_config, &fixture->net) == CADB_OK);
    memset(&endpoint, 0, sizeof(endpoint));
    (void)snprintf(endpoint.host, sizeof(endpoint.host), "127.0.0.1");
    endpoint.port = fixture->server.port;
    assert(cadb_net_connect(fixture->net, &endpoint, CLIENT_TIMEOUT_MS, NULL,
                            &fixture->handle) == CADB_OK);
    adb_config.net = fixture->net;
    adb_config.socket_handle = fixture->handle;
    adb_config.timeout_ms = CLIENT_TIMEOUT_MS;
    adb_config.auth_timeout_ms = CLIENT_TIMEOUT_MS;
    adb_config.auth.context = fixture;
    adb_config.auth.sign = fixture_sign;
    adb_config.auth.get_public_key = fixture_public_key;
    assert(cadb_create(&adb_config, &fixture->adb) == CADB_OK);
    return cadb_connect(fixture->adb, NULL);
}

/* Tears down the client first (closing the socket ends the server loop),
 * then joins the server thread. Server counters stay readable afterwards
 * until fake_adbd_stop frees the buffers, so callers assert counters
 * between fixture_disconnect and fixture_finish. */
static void fixture_disconnect(fixture_t *fixture)
{
    cadb_destroy(fixture->adb);
    fixture->adb = NULL;
    if (fixture->handle != CADB_INVALID_SOCKET) {
        cadb_net_close(fixture->net, fixture->handle);
        fixture->handle = CADB_INVALID_SOCKET;
    }
    cadb_net_destroy(fixture->net);
    fixture->net = NULL;
    thread_join(&fixture->server.thread);
}

static void fixture_finish(fixture_t *fixture)
{
    fake_adbd_stop(&fixture->server);
}

static void write_local_file(const char *path, const uint8_t *data,
                             size_t length)
{
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(length == 0u || fwrite(data, 1u, length, file) == length);
    assert(fclose(file) == 0);
}

static size_t read_local_file(const char *path, uint8_t *data, size_t capacity)
{
    FILE *file = fopen(path, "rb");
    size_t length;
    assert(file != NULL);
    length = fread(data, 1u, capacity, file);
    assert(fclose(file) == 0);
    return length;
}

/* ---------------- scenarios ---------------- */

static void test_auth_signature_shell_and_shell_v2(void)
{
    fixture_t fixture;
    uint8_t output[256];
    size_t output_length = 0u;
    uint8_t stdout_buffer[64];
    uint8_t stderr_buffer[64];
    cadb_shell_v2_result_t result = {0};

    assert(fixture_connect(&fixture, AUTH_MODE_SIGNATURE, FAULT_NONE) ==
           CADB_OK);
    assert(cadb_is_connected(fixture.adb));
    assert(strstr(cadb_get_peer_banner(fixture.adb), "FakeTV") != NULL);
    assert(cadb_get_max_payload(fixture.adb) == FAKE_MAX_PAYLOAD);

    assert(cadb_exec(fixture.adb, "shell:echo hello-integration", output,
                     sizeof(output) - 1u, &output_length, NULL) == CADB_OK);
    output[output_length] = '\0';
    assert(strcmp((const char *)output, "hello-integration\n") == 0);

    assert(cadb_exec(fixture.adb, "exec:echo via-exec", output,
                     sizeof(output) - 1u, &output_length, NULL) == CADB_OK);
    output[output_length] = '\0';
    assert(strcmp((const char *)output, "via-exec\n") == 0);

    assert(cadb_exec_shell_v2(fixture.adb, "v2-demo", stdout_buffer,
                              sizeof(stdout_buffer), stderr_buffer,
                              sizeof(stderr_buffer), &result, NULL) ==
           CADB_OK);
    assert(result.exit_code == 3);
    assert(result.stdout_length == 4u &&
           memcmp(stdout_buffer, "out\n", 4u) == 0);
    assert(result.stderr_length == 4u &&
           memcmp(stderr_buffer, "err\n", 4u) == 0);

    /* Large shell output with real flow-control acknowledgements. */
    {
        size_t total = 200u * 1024u;
        uint8_t *big = (uint8_t *)malloc(total);
        size_t i;
        assert(big != NULL);
        assert(cadb_exec(fixture.adb, "shell:big", big, total, &output_length,
                         NULL) == CADB_OK);
        assert(output_length == total);
        for (i = 0u; i < total; ++i) {
            assert(big[i] == (uint8_t)(i % 251u));
        }
        free(big);
    }

    fixture_disconnect(&fixture);
    assert(fixture.sign_calls == 1u && fixture.public_key_calls == 0u);
    assert(fixture.server.signature_count == 1u);
    assert(fixture.server.public_key_count == 0u);
    fixture_finish(&fixture);
    puts("ok: auth signature + shell + shell v2 + large output");
}

static void test_auth_public_key(void)
{
    fixture_t fixture;
    uint8_t output[64];
    size_t output_length = 0u;

    assert(fixture_connect(&fixture, AUTH_MODE_PUBLIC_KEY, FAULT_NONE) ==
           CADB_OK);
    assert(cadb_exec(fixture.adb, "shell:echo key-accepted", output,
                     sizeof(output) - 1u, &output_length, NULL) == CADB_OK);
    output[output_length] = '\0';
    assert(strcmp((const char *)output, "key-accepted\n") == 0);
    fixture_disconnect(&fixture);
    assert(fixture.sign_calls == 1u && fixture.public_key_calls == 1u);
    assert(fixture.server.signature_count == 1u);
    assert(fixture.server.public_key_count == 1u);
    fixture_finish(&fixture);
    puts("ok: auth public key fallback");
}

static void test_auth_rejected(void)
{
    fixture_t fixture;

    assert(fixture_connect(&fixture, AUTH_MODE_REJECT_ALL, FAULT_NONE) ==
           CADB_ERR_AUTH);
    assert(!cadb_is_connected(fixture.adb));
    fixture_disconnect(&fixture);
    assert(fixture.sign_calls == 1u && fixture.public_key_calls == 1u);
    assert(fixture.server.signature_count == 1u);
    assert(fixture.server.public_key_count == 1u);
    fixture_finish(&fixture);
    puts("ok: auth rejection returns CADB_ERR_AUTH");
}

static void test_sync_push_pull_stat_list(void)
{
    fixture_t fixture;
    cadb_sync_t *sync = NULL;
    cadb_sync_config_t sync_config = {0};
    cadb_sync_stat_t stat;
    cadb_sync_entry_t entries[8];
    size_t entry_count = 0u;
    int saw_pushed = 0;
    int saw_seed = 0;
    size_t i;
    char local_path[128];
    char pulled_path[128];
    size_t total = 150000u;
    uint8_t *data = (uint8_t *)malloc(total);
    uint8_t *pulled = (uint8_t *)malloc(total);

    assert(data != NULL && pulled != NULL);
    for (i = 0u; i < total; ++i) {
        data[i] = (uint8_t)((i * 31u + 7u) & 0xffu);
    }
    cadb_test_make_temp_path(local_path, sizeof(local_path),
                             "cadb-integration-push");
    cadb_test_make_temp_path(pulled_path, sizeof(pulled_path),
                             "cadb-integration-pull");
    write_local_file(local_path, data, total);

    assert(fixture_connect(&fixture, AUTH_MODE_NONE, FAULT_NONE) == CADB_OK);
    sync_config.adb = fixture.adb;
    sync_config.chunk_size = 32768u;
    assert(cadb_sync_create(&sync_config, &sync) == CADB_OK);

    assert(cadb_sync_push_file(sync, local_path,
                               "/data/local/tmp/pushed.bin", 0100644u,
                               NULL) == CADB_OK);
    assert(cadb_sync_stat(sync, "/data/local/tmp/pushed.bin", &stat, NULL) ==
           CADB_OK);
    assert(stat.exists && stat.size == total && stat.mode == 0100644u);
    assert(cadb_sync_stat(sync, "/data/local/tmp/seed.txt", &stat, NULL) ==
           CADB_OK);
    assert(stat.exists && stat.size == 9u);
    assert(cadb_sync_stat(sync, "/data/local/tmp/missing", &stat, NULL) ==
           CADB_OK);
    assert(!stat.exists);

    assert(cadb_sync_list(sync, "/data/local/tmp", entries, 8u, &entry_count,
                          NULL, NULL) == CADB_OK);
    for (i = 0u; i < entry_count; ++i) {
        if (strcmp(entries[i].name, "pushed.bin") == 0) {
            saw_pushed = 1;
            assert(entries[i].size == total);
        }
        if (strcmp(entries[i].name, "seed.txt") == 0) {
            saw_seed = 1;
        }
    }
    assert(saw_pushed && saw_seed);

    assert(cadb_sync_pull_file(sync, "/data/local/tmp/pushed.bin",
                               pulled_path, NULL) == CADB_OK);
    assert(read_local_file(pulled_path, pulled, total) == total);
    assert(memcmp(data, pulled, total) == 0);

    /* Missing remote file: error, and no local file is left behind. */
    assert(remove(pulled_path) == 0);
    assert(cadb_sync_pull_file(sync, "/data/local/tmp/missing", pulled_path,
                               NULL) != CADB_OK);
    assert(!cadb_test_file_exists(pulled_path));

    cadb_sync_destroy(sync);
    fixture_disconnect(&fixture);
    fixture_finish(&fixture);
    assert(remove(local_path) == 0);
    free(data);
    free(pulled);
    puts("ok: sync push/pull/stat/list round trip");
}

static void test_install_flow(void)
{
    fixture_t fixture;
    cadb_sync_t *sync = NULL;
    cadb_task_runner_t *runner = NULL;
    cadb_sync_config_t sync_config = {0};
    cadb_task_config_t task_config = {0};
    char apk_path[128];
    char output[256];
    size_t output_length = 0u;
    cadb_task_info_t task;
    cadb_install_apk_request_t request = {0};
    uint8_t apk[5000];
    size_t i;

    for (i = 0u; i < sizeof(apk); ++i) {
        apk[i] = (uint8_t)(i & 0xffu);
    }
    memcpy(apk, "PK\x03\x04", 4u);
    cadb_test_make_temp_path(apk_path, sizeof(apk_path),
                             "cadb-integration-apk");
    write_local_file(apk_path, apk, sizeof(apk));

    assert(fixture_connect(&fixture, AUTH_MODE_SIGNATURE, FAULT_NONE) ==
           CADB_OK);
    sync_config.adb = fixture.adb;
    sync_config.chunk_size = 32768u;
    assert(cadb_sync_create(&sync_config, &sync) == CADB_OK);
    task_config.adb = fixture.adb;
    task_config.sync = sync;
    assert(cadb_task_runner_create(&task_config, &runner) == CADB_OK);

    request.local_apk_path = apk_path;
    request.remote_temp_path = "/data/local/tmp/cadb-test.apk";
    request.install_output = output;
    request.install_output_capacity = sizeof(output);
    request.install_output_length = &output_length;
    assert(cadb_task_install_apk(runner, &request, NULL, &task) == CADB_OK);
    assert(task.state == CADB_TASK_SUCCEEDED);
    assert(strstr(output, "Success") != NULL);

    /* A failing pm install surfaces as CADB_ERR_INSTALL, and the remote
     * temp file is still cleaned up. */
    request.remote_temp_path = "/data/local/tmp/bad.apk";
    assert(cadb_task_install_apk(runner, &request, NULL, &task) ==
           CADB_ERR_INSTALL);
    assert(task.state == CADB_TASK_FAILED);
    assert(strstr(output, "Failure") != NULL);

    cadb_task_runner_destroy(runner);
    cadb_sync_destroy(sync);
    fixture_disconnect(&fixture);
    assert(strstr(fixture.server.install_service, "pm install -r --") !=
           NULL);
    assert(fake_find_file(&fixture.server, "/data/local/tmp/cadb-test.apk") ==
           NULL);
    assert(fake_find_file(&fixture.server, "/data/local/tmp/bad.apk") ==
           NULL);
    fixture_finish(&fixture);
    assert(remove(apk_path) == 0);
    puts("ok: install flow (sync push + pm install + cleanup)");
}

typedef struct forward_peer {
    uint16_t port;
    uint8_t received[64];
    size_t received_length;
    int ok;
} forward_peer_t;

/* The "application" side of the forwarded port: connects to the local
 * listener, sends ping, expects the device echo back. */
static void *forward_peer_main(void *arg)
{
    forward_peer_t *peer = (forward_peer_t *)arg;
    sock_t sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;

    peer->ok = 0;
    if (sock == SOCK_INVALID) {
        return NULL;
    }
    (void)sock_set_timeout(sock, SERVER_TIMEOUT_MS);
    sock_tune(sock);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001u);
    addr.sin_port = htons(peer->port);
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        sock_close(sock);
        return NULL;
    }
    if (!sock_send_all(sock, (const uint8_t *)"ping", 4u) ||
        !sock_recv_exact(sock, peer->received, 9u)) {
        sock_close(sock);
        return NULL;
    }
    peer->received_length = 9u;
    peer->ok = memcmp(peer->received, "pong:ping", 9u) == 0;
    sock_close(sock);
    return NULL;
}

static void test_tcp_stream_and_forward(void)
{
    fixture_t fixture;
    cadb_stream_t *stream = NULL;
    uint8_t buffer[64];
    size_t read_length = 0u;

    assert(fixture_connect(&fixture, AUTH_MODE_NONE, FAULT_NONE) == CADB_OK);

    /* Direct device TCP stream. */
    assert(cadb_open_tcp_stream(fixture.adb, 7001u, NULL, &stream) ==
           CADB_OK);
    assert(cadb_stream_write(stream, (const uint8_t *)"hello", 5u, NULL) ==
           CADB_OK);
    assert(cadb_stream_read(stream, buffer, sizeof(buffer), &read_length,
                            NULL) == CADB_OK);
    assert(read_length == 10u && memcmp(buffer, "pong:hello", 10u) == 0);
    assert(cadb_stream_read(stream, buffer, sizeof(buffer), &read_length,
                            NULL) == CADB_OK);
    assert(read_length == 0u); /* device closed after replying */
    cadb_stream_close(stream);

    /* Full cadb_tcp_forward bridge over a real local socket pair. */
    {
        uint16_t local_port = 0u;
        sock_t listener = sock_listen_loopback(&local_port);
        forward_peer_t peer;
        test_thread_t peer_thread;
        sock_t accepted;
        cadb_net_t *local_net = NULL;
        cadb_net_config_t net_config = {NULL, NULL, CLIENT_TIMEOUT_MS};
        cadb_tcp_forward_config_t forward_config = {0};
        cadb_tcp_forward_result_t result;

        memset(&peer, 0, sizeof(peer));
        peer.port = local_port;
        thread_start(&peer_thread, forward_peer_main, &peer);
        accepted = sock_accept_timeout(listener);
        assert(accepted != SOCK_INVALID);
        (void)sock_set_timeout(accepted, SERVER_TIMEOUT_MS);
        sock_tune(accepted);
        assert(cadb_net_create(&net_config, &local_net) == CADB_OK);
        forward_config.adb = fixture.adb;
        forward_config.device_port = 7001u;
        assert(cadb_tcp_forward(&forward_config, local_net,
                                (cadb_socket_t)(intptr_t)accepted, NULL,
                                &result) == CADB_OK);
        assert(result.bytes_to_device == 4u);
        assert(result.bytes_to_local == 9u);
        assert(result.closed_by_device);
        thread_join(&peer_thread);
        assert(peer.ok);
        cadb_net_close(local_net, (cadb_socket_t)(intptr_t)accepted);
        cadb_net_destroy(local_net);
        sock_close(listener);
    }

    fixture_disconnect(&fixture);
    fixture_finish(&fixture);
    puts("ok: tcp stream + tcp forward bridge");
}

typedef struct exec_job {
    cadb_t *adb;
    const char *service;
    uint8_t output[64];
    size_t output_length;
    cadb_err_t result;
} exec_job_t;

static void *exec_job_main(void *arg)
{
    exec_job_t *job = (exec_job_t *)arg;
    job->result = cadb_exec(job->adb, job->service, job->output,
                            sizeof(job->output) - 1u, &job->output_length,
                            NULL);
    job->output[job->output_length] = '\0';
    return NULL;
}

static void test_concurrent_streams(void)
{
    fixture_t fixture;
    exec_job_t jobs[2];
    test_thread_t threads[2];
    int i;

    assert(fixture_connect(&fixture, AUTH_MODE_NONE, FAULT_NONE) == CADB_OK);
    memset(jobs, 0, sizeof(jobs));
    jobs[0].adb = fixture.adb;
    jobs[0].service = "shell:hold-alpha";
    jobs[1].adb = fixture.adb;
    jobs[1].service = "shell:hold-beta";
    /* The fake device only answers once BOTH streams are open, so this
     * deadlocks (and times out) unless the streams truly run
     * concurrently on one session. */
    for (i = 0; i < 2; ++i) {
        thread_start(&threads[i], exec_job_main, &jobs[i]);
    }
    for (i = 0; i < 2; ++i) {
        thread_join(&threads[i]);
    }
    assert(jobs[0].result == CADB_OK);
    assert(jobs[1].result == CADB_OK);
    assert(strcmp((const char *)jobs[0].output, "held-alpha\n") == 0);
    assert(strcmp((const char *)jobs[1].output, "held-beta\n") == 0);
    fixture_disconnect(&fixture);
    fixture_finish(&fixture);
    puts("ok: concurrent streams on one session");
}

static void test_error_injection(void)
{
    fixture_t fixture;
    uint8_t output[64];
    size_t output_length = 0u;
    cadb_err_t err;

    /* Device drops the connection mid-stream. */
    assert(fixture_connect(&fixture, AUTH_MODE_NONE,
                           FAULT_DROP_MID_STREAM) == CADB_OK);
    err = cadb_exec(fixture.adb, "shell:echo boom", output,
                    sizeof(output) - 1u, &output_length, NULL);
    assert(err != CADB_OK);
    fixture_disconnect(&fixture);
    fixture_finish(&fixture);
    puts("ok: connection drop mid-stream returns an error");

    /* Malformed packet mid-stream. */
    assert(fixture_connect(&fixture, AUTH_MODE_NONE,
                           FAULT_MALFORMED_MID_STREAM) == CADB_OK);
    err = cadb_exec(fixture.adb, "shell:echo boom", output,
                    sizeof(output) - 1u, &output_length, NULL);
    assert(err == CADB_ERR_PROTOCOL);
    fixture_disconnect(&fixture);
    fixture_finish(&fixture);
    puts("ok: malformed packet mid-stream returns CADB_ERR_PROTOCOL");

    /* Malformed packet during the handshake. */
    err = fixture_connect(&fixture, AUTH_MODE_NONE,
                          FAULT_MALFORMED_HANDSHAKE);
    assert(err != CADB_OK);
    assert(!cadb_is_connected(fixture.adb));
    fixture_disconnect(&fixture);
    fixture_finish(&fixture);
    puts("ok: malformed handshake returns an error");

    /* Device refuses every OPEN with CLSE. */
    assert(fixture_connect(&fixture, AUTH_MODE_NONE, FAULT_REFUSE_OPEN) ==
           CADB_OK);
    err = cadb_exec(fixture.adb, "shell:echo refused", output,
                    sizeof(output) - 1u, &output_length, NULL);
    assert(err == CADB_ERR_PROTOCOL);
    fixture_disconnect(&fixture);
    fixture_finish(&fixture);
    puts("ok: OPEN refusal (CLSE) returns CADB_ERR_PROTOCOL");
}

int main(void)
{
#if defined(_WIN32)
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#else
    /* The fake device may write to a socket the client just closed. */
    (void)signal(SIGPIPE, SIG_IGN);
#endif
    test_auth_signature_shell_and_shell_v2();
    test_auth_public_key();
    test_auth_rejected();
    test_sync_push_pull_stat_list();
    test_install_flow();
    test_tcp_stream_and_forward();
    test_concurrent_streams();
    test_error_injection();
#if defined(_WIN32)
    WSACleanup();
#endif
    puts("fake adbd integration tests passed");
    return 0;
}

/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/adb.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct v2_mock {
    uint8_t incoming[4096];
    size_t incoming_length;
    size_t incoming_offset;
    size_t recv_cap; /* max bytes per receive call; 0 = unlimited */
} v2_mock_t;

static void store_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static void queue_adb_packet(v2_mock_t *mock, uint32_t command, uint32_t arg0,
                             uint32_t arg1, const uint8_t *payload,
                             uint32_t length)
{
    cadb_packet_t packet = {command, arg0, arg1, payload, length, 0u};
    uint8_t header[CADB_HEADER_SIZE];

    assert(mock->incoming_length + sizeof(header) + length <=
           sizeof(mock->incoming));
    assert(cadb_encode_header(&packet, header) == CADB_OK);
    memcpy(mock->incoming + mock->incoming_length, header, sizeof(header));
    mock->incoming_length += sizeof(header);
    if (length > 0u) {
        memcpy(mock->incoming + mock->incoming_length, payload, length);
        mock->incoming_length += length;
    }
}

/* Appends one shell v2 record to a byte buffer; returns the new length. */
static size_t append_v2_record(uint8_t *out, size_t offset, uint8_t id,
                               const uint8_t *payload, uint32_t length)
{
    out[offset] = id;
    store_le32(out + offset + 1, length);
    if (length > 0u) {
        memcpy(out + offset + 5, payload, length);
    }
    return offset + 5u + length;
}

/* Queues the v2 byte stream as WRTE packets split into chunk_size pieces. */
static void queue_v2_stream(v2_mock_t *mock, const uint8_t *stream,
                            size_t length, size_t chunk_size)
{
    size_t off = 0;

    while (off < length) {
        size_t take = length - off < chunk_size ? length - off : chunk_size;

        queue_adb_packet(mock, CADB_CMD_WRTE, 7u, 1u, stream + off,
                         (uint32_t)take);
        off += take;
    }
}

static void queue_handshake(v2_mock_t *mock)
{
    queue_adb_packet(mock, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u,
                     (const uint8_t *)"test", 4u);
    queue_adb_packet(mock, CADB_CMD_OKAY, 7u, 1u, NULL, 0u);
}

static void queue_close(v2_mock_t *mock)
{
    queue_adb_packet(mock, CADB_CMD_CLSE, 7u, 1u, NULL, 0u);
}

static cadb_err_t mock_connect(void *context, const cadb_endpoint_t *endpoint,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *out_handle)
{
    (void)context;
    (void)endpoint;
    (void)timeout_ms;
    (void)cancel;
    *out_handle = 5;
    return CADB_OK;
}

static cadb_err_t mock_send(void *context, cadb_socket_t handle,
                            const uint8_t *data, size_t length,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            size_t *out_sent)
{
    (void)context;
    (void)handle;
    (void)data;
    (void)timeout_ms;
    (void)cancel;
    *out_sent = length;
    return CADB_OK;
}

static cadb_err_t mock_receive(void *context, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               size_t *out_received)
{
    v2_mock_t *mock = context;
    size_t available = mock->incoming_length - mock->incoming_offset;
    size_t count = available < capacity ? available : capacity;
    (void)handle;
    (void)timeout_ms;
    (void)cancel;
    if (mock->recv_cap > 0u && count > mock->recv_cap) {
        count = mock->recv_cap;
    }
    if (count == 0u) {
        return CADB_ERR_IO;
    }
    memcpy(buffer, mock->incoming + mock->incoming_offset, count);
    mock->incoming_offset += count;
    *out_received = count;
    if (mock->incoming_offset == mock->incoming_length) {
        mock->incoming_offset = 0u;
        mock->incoming_length = 0u;
    }
    return CADB_OK;
}

static void mock_close(void *context, cadb_socket_t handle)
{
    (void)context;
    (void)handle;
}

/* File-scope: net ops are borrowed by cadb_net_t and must outlive it. */
static const cadb_net_ops_t v2_ops = {mock_connect, mock_send, mock_receive,
                                      mock_close, NULL};

static void setup_session(v2_mock_t *mock, cadb_net_t **out_net,
                          cadb_t **out_adb, cadb_socket_t *out_sock)
{
    cadb_net_config_t net_config = {&v2_ops, mock, 1000u};
    cadb_endpoint_t endpoint = {{0}, 5555u};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;

    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    assert(cadb_net_connect(net, &endpoint, 1000u, NULL,
                            &adb_config.socket_handle) == CADB_OK);
    adb_config.net = net;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);
    *out_net = net;
    *out_adb = adb;
    *out_sock = adb_config.socket_handle;
}

static void teardown_session(cadb_net_t *net, cadb_t *adb, cadb_socket_t sock)
{
    cadb_destroy(adb);
    cadb_net_close(net, sock);
    cadb_net_destroy(net);
}

int main(void)
{
    /* stdout + stderr + exit 0, fragmented at WRTE and transport level. */
    {
        v2_mock_t mock = {0};
        uint8_t stream[256];
        uint8_t out[64];
        uint8_t err[64];
        uint8_t exit_payload = 0u;
        size_t len = 0;
        cadb_shell_v2_result_t result = {0};
        cadb_net_t *net = NULL;
        cadb_t *adb = NULL;
        cadb_socket_t sock = CADB_INVALID_SOCKET;

        len = append_v2_record(stream, len, 1u, (const uint8_t *)"hello\n",
                               6u);
        len = append_v2_record(stream, len, 2u, (const uint8_t *)"warn\n",
                               5u);
        len = append_v2_record(stream, len, 3u, &exit_payload, 1u);
        mock.recv_cap = 3u;
        queue_handshake(&mock);
        queue_v2_stream(&mock, stream, len, 4u);
        queue_close(&mock);
        setup_session(&mock, &net, &adb, &sock);
        assert(cadb_exec_shell_v2(adb, "echo hi", out, sizeof(out), err,
                                  sizeof(err), &result, NULL) == CADB_OK);
        assert(result.exit_code == 0);
        assert(result.stdout_length == 6u && memcmp(out, "hello\n", 6u) == 0);
        assert(result.stderr_length == 5u && memcmp(err, "warn\n", 5u) == 0);
        assert(result.stdout_total_bytes == 6u && !result.stdout_truncated);
        assert(result.stderr_total_bytes == 5u && !result.stderr_truncated);
        teardown_session(net, adb, sock);
    }

    /* Nonzero exit code is data, not a transport error. */
    {
        v2_mock_t mock = {0};
        uint8_t stream[256];
        uint8_t out[64];
        uint8_t exit_payload = 42u;
        size_t len = 0;
        cadb_shell_v2_result_t result = {0};
        cadb_net_t *net = NULL;
        cadb_t *adb = NULL;
        cadb_socket_t sock = CADB_INVALID_SOCKET;

        len = append_v2_record(stream, len, 1u, (const uint8_t *)"nope\n",
                               5u);
        len = append_v2_record(stream, len, 3u, &exit_payload, 1u);
        queue_handshake(&mock);
        queue_v2_stream(&mock, stream, len, 64u);
        queue_close(&mock);
        setup_session(&mock, &net, &adb, &sock);
        assert(cadb_exec_shell_v2(adb, "exit 42", out, sizeof(out), NULL, 0u,
                                  &result, NULL) == CADB_OK);
        assert(result.exit_code == 42);
        assert(result.stdout_length == 5u);
        assert(result.stderr_length == 0u);
        teardown_session(net, adb, sock);
    }

    /* Stream closed without an exit record: exit code unknown (-1). */
    {
        v2_mock_t mock = {0};
        uint8_t stream[256];
        uint8_t out[64];
        size_t len = 0;
        cadb_shell_v2_result_t result = {0};
        cadb_net_t *net = NULL;
        cadb_t *adb = NULL;
        cadb_socket_t sock = CADB_INVALID_SOCKET;

        len = append_v2_record(stream, len, 1u, (const uint8_t *)"out", 3u);
        queue_handshake(&mock);
        queue_v2_stream(&mock, stream, len, 64u);
        queue_close(&mock);
        setup_session(&mock, &net, &adb, &sock);
        assert(cadb_exec_shell_v2(adb, "echo out", out, sizeof(out), NULL, 0u,
                                  &result, NULL) == CADB_OK);
        assert(result.exit_code == -1);
        assert(result.stdout_length == 3u);
        teardown_session(net, adb, sock);
    }

    /* Unknown record id is a protocol error. */
    {
        v2_mock_t mock = {0};
        uint8_t stream[256];
        uint8_t out[64];
        size_t len = 0;
        cadb_shell_v2_result_t result = {0};
        cadb_net_t *net = NULL;
        cadb_t *adb = NULL;
        cadb_socket_t sock = CADB_INVALID_SOCKET;

        len = append_v2_record(stream, len, 9u, (const uint8_t *)"xx", 2u);
        queue_handshake(&mock);
        queue_v2_stream(&mock, stream, len, 64u);
        queue_close(&mock);
        setup_session(&mock, &net, &adb, &sock);
        assert(cadb_exec_shell_v2(adb, "bad", out, sizeof(out), NULL, 0u,
                                  &result, NULL) == CADB_ERR_PROTOCOL);
        teardown_session(net, adb, sock);
    }

    /* Exit records must contain exactly the AOSP-defined one-byte status. */
    {
        v2_mock_t mock = {0};
        uint8_t stream[256];
        uint8_t out[64];
        uint8_t bad[2] = {0, 0};
        size_t len = 0;
        cadb_shell_v2_result_t result = {0};
        cadb_net_t *net = NULL;
        cadb_t *adb = NULL;
        cadb_socket_t sock = CADB_INVALID_SOCKET;

        len = append_v2_record(stream, len, 3u, bad, 2u);
        queue_handshake(&mock);
        queue_v2_stream(&mock, stream, len, 64u);
        queue_close(&mock);
        setup_session(&mock, &net, &adb, &sock);
        assert(cadb_exec_shell_v2(adb, "bad", out, sizeof(out), NULL, 0u,
                                  &result, NULL) == CADB_ERR_PROTOCOL);
        teardown_session(net, adb, sock);
    }

    /* Discard mode still parses the exit code. */
    {
        v2_mock_t mock = {0};
        uint8_t stream[256];
        uint8_t exit_payload = 7u;
        size_t len = 0;
        cadb_shell_v2_result_t result = {0};
        cadb_net_t *net = NULL;
        cadb_t *adb = NULL;
        cadb_socket_t sock = CADB_INVALID_SOCKET;

        len = append_v2_record(stream, len, 1u, (const uint8_t *)"hello", 5u);
        len = append_v2_record(stream, len, 3u, &exit_payload, 1u);
        queue_handshake(&mock);
        queue_v2_stream(&mock, stream, len, 64u);
        queue_close(&mock);
        setup_session(&mock, &net, &adb, &sock);
        assert(cadb_exec_shell_v2(adb, "discard", NULL, 0u, NULL, 0u,
                                  &result, NULL) == CADB_OK);
        assert(result.exit_code == 7);
        assert(result.stdout_length == 0u && result.stderr_length == 0u);
        teardown_session(net, adb, sock);
    }

    /* Output larger than the buffer is truncated, exit code still read. */
    {
        v2_mock_t mock = {0};
        uint8_t stream[256];
        uint8_t big[100];
        uint8_t small[10];
        uint8_t exit_payload = 0u;
        size_t len = 0;
        cadb_shell_v2_result_t result = {0};
        cadb_net_t *net = NULL;
        cadb_t *adb = NULL;
        cadb_socket_t sock = CADB_INVALID_SOCKET;

        memset(big, 'A', sizeof(big));
        len = append_v2_record(stream, len, 1u, big, (uint32_t)sizeof(big));
        len = append_v2_record(stream, len, 3u, &exit_payload, 1u);
        queue_handshake(&mock);
        queue_v2_stream(&mock, stream, len, 64u);
        queue_close(&mock);
        setup_session(&mock, &net, &adb, &sock);
        assert(cadb_exec_shell_v2(adb, "big", small, sizeof(small), NULL, 0u,
                                  &result, NULL) == CADB_OK);
        assert(result.exit_code == 0);
        assert(result.stdout_length == sizeof(small));
        assert(result.stdout_total_bytes == sizeof(big));
        assert(result.stdout_truncated);
        assert(memcmp(small, big, sizeof(small)) == 0);
        teardown_session(net, adb, sock);
    }

    puts("Shell v2 tests passed");
    return 0;
}

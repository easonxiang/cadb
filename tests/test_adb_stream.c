/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/adb.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct mock_net {
    uint8_t incoming[16384];
    size_t incoming_length;
    size_t incoming_offset;
    uint32_t next_remote_id;
    uint32_t pending_close_local;
    uint32_t pending_close_remote;
    uint32_t last_timeout_ms;
    unsigned receive_calls;
    int emit_shell_data;
} mock_net_t;

static void queue_packet(mock_net_t *m, uint32_t command, uint32_t arg0,
                         uint32_t arg1, const uint8_t *payload, uint32_t n)
{
    cadb_packet_t p = {command, arg0, arg1, payload, n, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    assert(m->incoming_length + sizeof(header) + n <= sizeof(m->incoming));
    assert(cadb_encode_header(&p, header) == CADB_OK);
    memcpy(m->incoming + m->incoming_length, header, sizeof(header));
    m->incoming_length += sizeof(header);
    if (n > 0u) {
        memcpy(m->incoming + m->incoming_length, payload, n);
        m->incoming_length += n;
    }
}

static cadb_err_t mock_connect(void *ctx, const cadb_endpoint_t *ep,
                               uint32_t ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *handle)
{
    (void)ctx;
    (void)ep;
    (void)ms;
    (void)cancel;
    *handle = 7;
    return CADB_OK;
}

static cadb_err_t mock_send(void *ctx, cadb_socket_t handle,
                            const uint8_t *data, size_t n, uint32_t ms,
                            const cadb_cancel_t *cancel, size_t *sent)
{
    mock_net_t *m = ctx;
    cadb_packet_t p;
    (void)handle;
    (void)cancel;
    m->last_timeout_ms = ms;
    *sent = n;
    if (n != CADB_HEADER_SIZE || cadb_decode_header(data, &p) != CADB_OK) {
        return CADB_OK;
    }
    if (p.command == CADB_CMD_CNXN) {
        static const uint8_t peer_banner[] = "device::ro.product.model=TestTV;";
        queue_packet(m, CADB_CMD_CNXN, 0x01000001u, 4096u, peer_banner,
                     (uint32_t)(sizeof(peer_banner) - 1u));
    } else if (p.command == CADB_CMD_OPEN) {
        uint32_t remote;
        if (m->pending_close_local != 0u) {
            queue_packet(m, CADB_CMD_CLSE, m->pending_close_remote,
                         m->pending_close_local, NULL, 0u);
            m->pending_close_local = 0u;
            m->pending_close_remote = 0u;
        }
        remote = ++m->next_remote_id;
        queue_packet(m, CADB_CMD_OKAY, remote, p.arg0, NULL, 0u);
        if (m->emit_shell_data != 0) {
            uint8_t payload[3000];
            memset(payload, 'S', sizeof(payload));
            queue_packet(m, CADB_CMD_WRTE, remote, p.arg0, payload,
                         (uint32_t)sizeof(payload));
            queue_packet(m, CADB_CMD_CLSE, remote, p.arg0, NULL, 0u);
            m->emit_shell_data = 0;
        }
    } else if (p.command == CADB_CMD_WRTE) {
        queue_packet(m, CADB_CMD_OKAY, p.arg1, p.arg0, NULL, 0u);
    } else if (p.command == CADB_CMD_CLSE) {
        m->pending_close_local = p.arg0;
        m->pending_close_remote = p.arg1;
    }
    return CADB_OK;
}

static cadb_err_t mock_receive(void *ctx, cadb_socket_t handle, uint8_t *buffer,
                               size_t capacity, uint32_t ms,
                               const cadb_cancel_t *cancel, size_t *received)
{
    mock_net_t *m = ctx;
    size_t available = m->incoming_length - m->incoming_offset;
    size_t n = available < capacity ? available : capacity;
    (void)handle;
    (void)cancel;
    m->last_timeout_ms = ms;
    m->receive_calls++;
    if (n == 0u) {
        return CADB_ERR_IO;
    }
    memcpy(buffer, m->incoming + m->incoming_offset, n);
    m->incoming_offset += n;
    *received = n;
    if (m->incoming_offset == m->incoming_length) {
        m->incoming_offset = 0u;
        m->incoming_length = 0u;
    }
    return CADB_OK;
}

static void mock_close(void *ctx, cadb_socket_t handle)
{
    (void)ctx;
    (void)handle;
}

static void test_stale_close_small_read_and_exec(void)
{
    mock_net_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t nc = {&ops, &mock, 100u};
    cadb_config_t ac = {0};
    cadb_endpoint_t ep = {{0}, 1u};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;
    cadb_stream_t *stream = NULL;
    uint8_t output[8];
    size_t output_length = 0;
    size_t i;

    assert(cadb_net_create(&nc, &net) == CADB_OK);
    assert(cadb_net_connect(net, &ep, 100u, NULL, &ac.socket_handle) ==
           CADB_OK);
    ac.net = net;
    ac.timeout_ms = 100u;
    ac.auth_timeout_ms = 5000u;
    assert(cadb_create(&ac, &adb) == CADB_OK);
    assert(!cadb_is_connected(adb));
    assert(cadb_connect(adb, NULL) == CADB_OK);
    assert(cadb_is_connected(adb));
    assert(mock.last_timeout_ms == 5000u);
    assert(cadb_get_max_payload(adb) == 4096u);
    assert(strstr(cadb_get_peer_banner(adb), "TestTV") != NULL);

    assert(cadb_open_stream(adb, "sync:", NULL, &stream) == CADB_OK);
    {
        /* A second stream opens while the first is active, and packets
         * for both are demultiplexed to the right stream even when the
         * second stream's data arrives first. */
        cadb_stream_t *second_stream = NULL;
        uint8_t buf[16];
        size_t got = 0;
        assert(cadb_open_stream(adb, "shell:second", NULL, &second_stream) ==
               CADB_OK);
        queue_packet(&mock, CADB_CMD_WRTE, 2u, 2u,
                     (const uint8_t *)"bee", 3u);
        queue_packet(&mock, CADB_CMD_WRTE, 1u, 1u,
                     (const uint8_t *)"aye", 3u);
        assert(cadb_stream_read(stream, buf, sizeof(buf), &got, NULL) ==
               CADB_OK);
        assert(got == 3u && memcmp(buf, "aye", 3u) == 0);
        assert(cadb_stream_read(second_stream, buf, sizeof(buf), &got,
                                NULL) == CADB_OK);
        assert(got == 3u && memcmp(buf, "bee", 3u) == 0);
        /* Writes on one stream wait only for that stream's OKAY. */
        assert(cadb_stream_write(second_stream,
                                 (const uint8_t *)"ping", 4u, NULL) ==
               CADB_OK);
        cadb_stream_close(second_stream);
    }
    cadb_stream_close(stream);

    /* Peer's delayed CLSE arrives after next OPEN was sent. */
    assert(cadb_open_stream(adb, "shell:true", NULL, &stream) == CADB_OK);
    cadb_stream_close(stream);

    /* Partial/small-buffer reads on a 3000-byte WRTE packet. */
    mock.emit_shell_data = 1;
    assert(cadb_open_stream(adb, "shell:small", NULL, &stream) == CADB_OK);
    {
        uint8_t small[1000];
        size_t total = 0;
        size_t got = 123u;
        unsigned receive_calls = mock.receive_calls;
        assert(cadb_stream_read(stream, NULL, 0u, &got, NULL) == CADB_OK);
        assert(got == 0u && mock.receive_calls == receive_calls);
        for (;;) {
            size_t got = 0;
            assert(cadb_stream_read(stream, small, sizeof(small), &got, NULL) ==
                   CADB_OK);
            if (got == 0u) {
                break;
            }
            for (i = 0; i < got; ++i) {
                assert(small[i] == 'S');
            }
            total += got;
        }
        assert(total == 3000u);
    }
    cadb_stream_close(stream);

    mock.emit_shell_data = 1;
    assert(cadb_exec(adb, "shell:pm install", output, sizeof(output),
                     &output_length, NULL) == CADB_OK);
    assert(output_length == sizeof(output));
    for (i = 0; i < sizeof(output); ++i) {
        assert(output[i] == 'S');
    }
    assert(mock.last_timeout_ms <= 100u && mock.last_timeout_ms > 0u);

    cadb_destroy(adb);
    cadb_net_close(net, ac.socket_handle);
    cadb_net_destroy(net);
}

int main(void)
{
    test_stale_close_small_read_and_exec();
    puts("ADB stream reuse tests passed");
    return 0;
}

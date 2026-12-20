/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/cadb.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Mock adbd transport ---- */
typedef struct mock_adb {
    uint8_t incoming[16384];
    size_t incoming_length;
    size_t incoming_offset;
    uint32_t next_remote_id;
    uint32_t open_local_id;
    uint32_t open_remote_id;
    char last_service[64];
    uint8_t last_write[256];
    size_t last_write_length;
    unsigned okay_sent;
    unsigned close_sent;
    int reply_on_write;
    int emit_on_open;
    size_t receive_chunk;
    int timeout_once_after;
    size_t bytes_since_arm;
} mock_adb_t;

static void queue_packet(mock_adb_t *m, uint32_t command, uint32_t arg0,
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

static cadb_err_t adb_connect(void *ctx, const cadb_endpoint_t *ep,
                              uint32_t ms, const cadb_cancel_t *cancel,
                              cadb_socket_t *handle)
{
    (void)ctx; (void)ep; (void)ms; (void)cancel;
    *handle = 7;
    return CADB_OK;
}

static cadb_err_t adb_send(void *ctx, cadb_socket_t handle,
                           const uint8_t *data, size_t n, uint32_t ms,
                           const cadb_cancel_t *cancel, size_t *sent)
{
    mock_adb_t *m = ctx;
    cadb_packet_t p;
    static uint32_t pending_command;
    static uint32_t pending_arg0;
    (void)handle; (void)ms; (void)cancel;
    *sent = n;
    if (pending_command == CADB_CMD_OPEN) {
        size_t copy = n - 1u < sizeof(m->last_service) - 1u
                          ? n - 1u
                          : sizeof(m->last_service) - 1u;
        memcpy(m->last_service, data, copy);
        m->last_service[copy] = '\0';
        m->open_local_id = pending_arg0;
        m->open_remote_id = ++m->next_remote_id;
        queue_packet(m, CADB_CMD_OKAY, m->open_remote_id, m->open_local_id,
                     NULL, 0u);
        if (m->emit_on_open != 0) {
            queue_packet(m, CADB_CMD_WRTE, m->open_remote_id,
                         m->open_local_id, (const uint8_t *)"late", 4u);
            queue_packet(m, CADB_CMD_CLSE, m->open_remote_id,
                         m->open_local_id, NULL, 0u);
            m->emit_on_open = 0;
        }
        pending_command = 0u;
        return CADB_OK;
    }
    if (pending_command == CADB_CMD_WRTE) {
        assert(n <= sizeof(m->last_write));
        memcpy(m->last_write, data, n);
        m->last_write_length = n;
        if (m->reply_on_write != 0) {
            queue_packet(m, CADB_CMD_OKAY, m->open_remote_id,
                         m->open_local_id, NULL, 0u);
            queue_packet(m, CADB_CMD_WRTE, m->open_remote_id,
                         m->open_local_id, (const uint8_t *)"pong", 4u);
            queue_packet(m, CADB_CMD_CLSE, m->open_remote_id,
                         m->open_local_id, NULL, 0u);
            m->reply_on_write = 0;
        }
        pending_command = 0u;
        return CADB_OK;
    }
    if (n != CADB_HEADER_SIZE || cadb_decode_header(data, &p) != CADB_OK) {
        pending_command = 0u;
        return CADB_OK;
    }
    pending_command = p.payload_length > 0u ? p.command : 0u;
    pending_arg0 = p.arg0;
    if (p.command == CADB_CMD_CNXN) {
        static const uint8_t banner[] = "device::ro.product.model=TestTV;";
        queue_packet(m, CADB_CMD_CNXN, 0x01000001u, 4096u, banner,
                     (uint32_t)(sizeof(banner) - 1u));
        pending_command = CADB_CMD_CNXN;
    } else if (p.command == CADB_CMD_OKAY) {
        m->okay_sent++;
    } else if (p.command == CADB_CMD_CLSE) {
        m->close_sent++;
    }
    return CADB_OK;
}

static cadb_err_t adb_receive(void *ctx, cadb_socket_t handle,
                              uint8_t *buffer, size_t capacity, uint32_t ms,
                              const cadb_cancel_t *cancel, size_t *received)
{
    mock_adb_t *m = ctx;
    size_t available = m->incoming_length - m->incoming_offset;
    size_t n = available < capacity ? available : capacity;
    (void)handle; (void)ms; (void)cancel;
    *received = 0;
    if (m->timeout_once_after >= 0 &&
        m->bytes_since_arm >= (size_t)m->timeout_once_after) {
        m->timeout_once_after = -1;
        return CADB_ERR_TIMEOUT;
    }
    if (n == 0u) {
        return CADB_ERR_TIMEOUT;
    }
    if (m->receive_chunk > 0u && n > m->receive_chunk) {
        n = m->receive_chunk;
    }
    memcpy(buffer, m->incoming + m->incoming_offset, n);
    m->incoming_offset += n;
    m->bytes_since_arm += n;
    *received = n;
    if (m->incoming_offset == m->incoming_length) {
        m->incoming_offset = 0u;
        m->incoming_length = 0u;
    }
    return CADB_OK;
}

static void mock_close(void *ctx, cadb_socket_t handle)
{
    (void)ctx; (void)handle;
}

/* ---- Mock local connection ---- */
typedef struct mock_local {
    uint8_t incoming[256];
    size_t incoming_length;
    size_t incoming_offset;
    uint8_t outgoing[256];
    size_t outgoing_length;
    int eof_when_empty;
    cadb_cancel_t *cancel_to_trigger;
} mock_local_t;

static cadb_err_t local_connect(void *ctx, const cadb_endpoint_t *ep,
                                uint32_t ms, const cadb_cancel_t *cancel,
                                cadb_socket_t *handle)
{
    (void)ctx; (void)ep; (void)ms; (void)cancel;
    *handle = 9;
    return CADB_OK;
}

static cadb_err_t local_send(void *ctx, cadb_socket_t handle,
                             const uint8_t *data, size_t n, uint32_t ms,
                             const cadb_cancel_t *cancel, size_t *sent)
{
    mock_local_t *m = ctx;
    (void)handle; (void)ms; (void)cancel;
    assert(m->outgoing_length + n <= sizeof(m->outgoing));
    memcpy(m->outgoing + m->outgoing_length, data, n);
    m->outgoing_length += n;
    *sent = n;
    return CADB_OK;
}

static cadb_err_t local_receive(void *ctx, cadb_socket_t handle,
                                uint8_t *buffer, size_t capacity, uint32_t ms,
                                const cadb_cancel_t *cancel, size_t *received)
{
    mock_local_t *m = ctx;
    size_t available = m->incoming_length - m->incoming_offset;
    size_t n = available < capacity ? available : capacity;
    (void)handle; (void)ms; (void)cancel;
    *received = 0;
    if (m->cancel_to_trigger != NULL) {
        cadb_cancel_trigger(m->cancel_to_trigger);
        m->cancel_to_trigger = NULL;
        return CADB_ERR_TIMEOUT;
    }
    if (n == 0u) {
        return m->eof_when_empty != 0 ? CADB_OK : CADB_ERR_TIMEOUT;
    }
    memcpy(buffer, m->incoming + m->incoming_offset, n);
    m->incoming_offset += n;
    *received = n;
    return CADB_OK;
}

typedef struct fixture {
    mock_adb_t adb_mock;
    mock_local_t local_mock;
    cadb_net_t *adb_net;
    cadb_net_t *local_net;
    cadb_t *adb;
} fixture_t;

static void fixture_init(fixture_t *f)
{
    static const cadb_net_ops_t adb_ops = {adb_connect, adb_send, adb_receive, mock_close,
                              NULL};
    static const cadb_net_ops_t local_ops = {local_connect, local_send, local_receive,
                                mock_close, NULL};
    cadb_net_config_t nc = {&adb_ops, &f->adb_mock, 100u};
    cadb_config_t ac = {0};
    cadb_endpoint_t ep = {{0}, 1u};

    memset(f, 0, sizeof(*f));
    f->adb_mock.timeout_once_after = -1;
    assert(cadb_net_create(&nc, &f->adb_net) == CADB_OK);
    nc.ops = &local_ops;
    nc.context = &f->local_mock;
    assert(cadb_net_create(&nc, &f->local_net) == CADB_OK);
    assert(cadb_net_connect(f->adb_net, &ep, 100u, NULL,
                            &ac.socket_handle) == CADB_OK);
    ac.net = f->adb_net;
    ac.timeout_ms = 100u;
    assert(cadb_create(&ac, &f->adb) == CADB_OK);
    assert(cadb_connect(f->adb, NULL) == CADB_OK);
}

static void fixture_destroy(fixture_t *f)
{
    cadb_destroy(f->adb);
    cadb_net_destroy(f->adb_net);
    cadb_net_destroy(f->local_net);
}

static void test_forward_bidirectional(void)
{
    fixture_t f;
    cadb_tcp_forward_config_t config = {0};
    cadb_tcp_forward_result_t result;

    fixture_init(&f);
    f.adb_mock.reply_on_write = 1;
    f.adb_mock.receive_chunk = 5u; /* packets arrive in small pieces */
    memcpy(f.local_mock.incoming, "ping", 4u);
    f.local_mock.incoming_length = 4u;
    config.adb = f.adb;
    config.device_port = 7001u;

    assert(cadb_tcp_forward(&config, f.local_net, 9, NULL, &result) ==
           CADB_OK);
    assert(strcmp(f.adb_mock.last_service, "tcp:7001") == 0);
    assert(f.adb_mock.last_write_length == 4u);
    assert(memcmp(f.adb_mock.last_write, "ping", 4u) == 0);
    assert(f.local_mock.outgoing_length == 4u);
    assert(memcmp(f.local_mock.outgoing, "pong", 4u) == 0);
    assert(result.bytes_to_device == 4u);
    assert(result.bytes_to_local == 4u);
    assert(result.closed_by_device);
    assert(!result.closed_by_local);
    assert(f.adb_mock.okay_sent >= 1u);
    fixture_destroy(&f);
}

static void test_local_eof_trailing_response(void)
{
    fixture_t f;
    cadb_tcp_forward_config_t config = {0};
    cadb_tcp_forward_result_t result;

    fixture_init(&f);
    f.adb_mock.emit_on_open = 1;
    f.adb_mock.bytes_since_arm = 0;
    f.adb_mock.timeout_once_after = 34; /* 24-byte OPEN OKAY + 10 */ /* timeout mid-packet, then resume */
    f.local_mock.eof_when_empty = 1;
    config.adb = f.adb;
    config.device_port = 22u;
    config.poll_interval_ms = 1u;

    assert(cadb_tcp_forward(&config, f.local_net, 9, NULL, &result) ==
           CADB_OK);
    assert(f.local_mock.outgoing_length == 4u);
    assert(memcmp(f.local_mock.outgoing, "late", 4u) == 0);
    assert(result.bytes_to_device == 0u);
    assert(result.bytes_to_local == 4u);
    assert(result.closed_by_local);
    fixture_destroy(&f);
}

static void test_cancel_and_invalid(void)
{
    fixture_t f;
    cadb_tcp_forward_config_t config = {0};
    cadb_tcp_forward_result_t result;
    cadb_cancel_t *cancel = NULL;
    cadb_stream_t *stream = NULL;

    fixture_init(&f);
    config.adb = f.adb;
    config.device_port = 7001u;

    assert(cadb_open_tcp_stream(f.adb, 0u, NULL, &stream) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(stream == NULL);
    assert(cadb_tcp_forward(NULL, f.local_net, 9, NULL, &result) ==
           CADB_ERR_INVALID_ARGUMENT);
    config.device_port = 0u;
    assert(cadb_tcp_forward(&config, f.local_net, 9, NULL, &result) ==
           CADB_ERR_INVALID_ARGUMENT);
    config.device_port = 7001u;
    config.poll_interval_ms = CADB_TCP_FORWARD_MAX_POLL_MS + 1u;
    assert(cadb_tcp_forward(&config, f.local_net, 9, NULL, &result) ==
           CADB_ERR_INVALID_ARGUMENT);
    config.poll_interval_ms = 0u;
    assert(cadb_tcp_forward(&config, NULL, 9, NULL, &result) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(cadb_tcp_forward(&config, f.local_net, CADB_INVALID_SOCKET, NULL,
                            &result) == CADB_ERR_INVALID_ARGUMENT);

    assert(cadb_cancel_create(&cancel) == CADB_OK);
    f.local_mock.cancel_to_trigger = cancel;
    assert(cadb_tcp_forward(&config, f.local_net, 9, cancel, &result) ==
           CADB_ERR_CANCELLED);
    assert(result.bytes_to_device == 0u);
    assert(result.bytes_to_local == 0u);
    cadb_cancel_destroy(cancel);
    fixture_destroy(&f);
}

static void test_receive_some(void)
{
    fixture_t f;
    uint8_t buffer[8];
    size_t got = 99u;

    fixture_init(&f);
    f.local_mock.eof_when_empty = 1;
    assert(cadb_net_receive_some(f.local_net, 9, buffer, sizeof(buffer), 1u,
                                 NULL, &got) == CADB_OK);
    assert(got == 0u); /* EOF */
    f.local_mock.eof_when_empty = 0;
    assert(cadb_net_receive_some(f.local_net, 9, buffer, sizeof(buffer), 1u,
                                 NULL, &got) == CADB_ERR_TIMEOUT);
    assert(got == 0u);
    assert(cadb_net_receive_some(f.local_net, 9, NULL, 0u, 1u, NULL, &got) ==
           CADB_OK);
    assert(got == 0u);
    fixture_destroy(&f);
}

int main(void)
{
    test_forward_bidirectional();
    test_local_eof_trailing_response();
    test_cancel_and_invalid();
    test_receive_some();
    puts("TCP forward tests passed");
    return 0;
}

/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/adb.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct tls_mock {
    uint8_t incoming[2 * CADB_HEADER_SIZE];
    size_t incoming_size;
    size_t incoming_offset;
    unsigned start_tls_count;
    unsigned stls_send_count;
    uint32_t last_tls_timeout_ms;
    cadb_err_t tls_result;
    cadb_err_t receive_result;
    cadb_cancel_t *cancel_during_tls;
    const cadb_cancel_t *expected_tls_cancel;
} tls_mock_t;

static void queue_packet(tls_mock_t *mock, uint32_t command, uint32_t arg0,
                         uint32_t arg1)
{
    cadb_packet_t packet = {command, arg0, arg1, NULL, 0u, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    assert(cadb_encode_header(&packet, header) == CADB_OK);
    memcpy(mock->incoming + mock->incoming_size, header, sizeof(header));
    mock->incoming_size += sizeof(header);
}

static cadb_err_t mock_connect(void *context, const cadb_endpoint_t *endpoint,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *out_handle)
{
    (void)context;
    (void)endpoint;
    (void)timeout_ms;
    (void)cancel;
    *out_handle = 7;
    return CADB_OK;
}

static cadb_err_t mock_send(void *context, cadb_socket_t handle,
                            const uint8_t *data, size_t length,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            size_t *out_sent)
{
    tls_mock_t *mock = context;
    (void)timeout_ms;
    (void)cancel;
    assert(handle == 7 && data != NULL && out_sent != NULL);
    if (length == CADB_HEADER_SIZE) {
        uint32_t command = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                           ((uint32_t)data[2] << 16) |
                           ((uint32_t)data[3] << 24);
        if (command == CADB_CMD_STLS) {
            mock->stls_send_count++;
        }
    }
    *out_sent = length;
    return CADB_OK;
}

static cadb_err_t mock_receive(void *context, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               size_t *out_received)
{
    tls_mock_t *mock = context;
    size_t remaining;
    size_t count;
    (void)timeout_ms;
    (void)cancel;
    assert(handle == 7 && buffer != NULL && out_received != NULL);
    remaining = mock->incoming_size - mock->incoming_offset;
    count = remaining < capacity ? remaining : capacity;
    if (count == 0u) {
        return mock->receive_result != CADB_OK ? mock->receive_result
                                               : CADB_ERR_IO;
    }
    memcpy(buffer, mock->incoming + mock->incoming_offset, count);
    mock->incoming_offset += count;
    *out_received = count;
    return CADB_OK;
}

static void mock_close(void *context, cadb_socket_t handle)
{
    (void)context;
    assert(handle == 7);
}

static cadb_err_t mock_start_tls(void *context, cadb_socket_t handle,
                                 uint32_t timeout_ms,
                                 const cadb_cancel_t *cancel)
{
    tls_mock_t *mock = context;
    assert(handle == 7);
    assert(cancel == mock->expected_tls_cancel);
    mock->start_tls_count++;
    mock->last_tls_timeout_ms = timeout_ms;
    if (mock->cancel_during_tls != NULL) {
        cadb_cancel_trigger(mock->cancel_during_tls);
        return CADB_ERR_CANCELLED;
    }
    return mock->tls_result;
}

static cadb_err_t connect_with_input(tls_mock_t *mock,
                                     const cadb_cancel_t *cancel)
{
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          mock_start_tls};
    cadb_net_config_t net_config = {&ops, mock, 1000u};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;
    cadb_err_t err;

    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    adb_config.net = net;
    adb_config.socket_handle = 7;
    adb_config.timeout_ms = 1000u;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    err = cadb_connect(adb, cancel);
    assert(!cadb_is_connected(adb));
    cadb_destroy(adb);
    cadb_net_destroy(net);
    return err;
}

static cadb_err_t connect_with_tls_result(tls_mock_t *mock,
                                          const cadb_cancel_t *cancel)
{
    queue_packet(mock, CADB_CMD_STLS, CADB_STLS_VERSION, 0u);
    return connect_with_input(mock, cancel);
}

static void test_tls_error_and_cancellation_propagation(void)
{
    tls_mock_t mock = {0};
    cadb_cancel_t *cancel = NULL;

    mock.tls_result = CADB_ERR_AUTH;
    assert(connect_with_tls_result(&mock, NULL) == CADB_ERR_AUTH);
    assert(mock.start_tls_count == 1u);
    assert(mock.last_tls_timeout_ms == 1000u);

    memset(&mock, 0, sizeof(mock));
    assert(cadb_cancel_create(&cancel) == CADB_OK);
    mock.expected_tls_cancel = cancel;
    mock.cancel_during_tls = cancel;
    assert(connect_with_tls_result(&mock, cancel) == CADB_ERR_CANCELLED);
    assert(cadb_cancel_is_triggered(cancel));
    assert(mock.start_tls_count == 1u);
    cadb_cancel_destroy(cancel);
}

static void test_peer_disconnect_during_handshake(void)
{
    tls_mock_t mock = {0};
    /* No peer packet is queued: receive returns CADB_ERR_IO as on disconnect. */
    assert(connect_with_input(&mock, NULL) == CADB_ERR_IO);
}

static void test_partial_frame_disconnect_and_timeout(void)
{
    static const uint8_t payload[] = {'A', 'B', 'C', 'D'};
    tls_mock_t mock = {0};
    cadb_packet_t packet = {CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u,
                            payload, sizeof(payload), 0u};
    uint8_t header[CADB_HEADER_SIZE];

    queue_packet(&mock, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u);
    mock.incoming_size = CADB_HEADER_SIZE / 2u;
    assert(connect_with_input(&mock, NULL) == CADB_ERR_IO);

    memset(&mock, 0, sizeof(mock));
    assert(cadb_encode_header(&packet, header) == CADB_OK);
    memcpy(mock.incoming, header, sizeof(header));
    memcpy(mock.incoming + sizeof(header), payload, 2u);
    mock.incoming_size = sizeof(header) + 2u;
    assert(connect_with_input(&mock, NULL) == CADB_ERR_IO);

    memset(&mock, 0, sizeof(mock));
    mock.receive_result = CADB_ERR_TIMEOUT;
    assert(connect_with_input(&mock, NULL) == CADB_ERR_TIMEOUT);
}

static void assert_invalid_cnxn(uint32_t version, uint32_t max_payload)
{
    tls_mock_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          mock_start_tls};
    cadb_net_config_t net_config = {&ops, &mock, 1000u};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;

    queue_packet(&mock, CADB_CMD_CNXN, version, max_payload);
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    adb_config.net = net;
    adb_config.socket_handle = 7;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_ERR_PROTOCOL);
    assert(!cadb_is_connected(adb));
    cadb_destroy(adb);
    cadb_net_destroy(net);
}

static void test_cnxn_version_and_payload_validation(void)
{
    /* The minimum historical version remains supported. */
    tls_mock_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          mock_start_tls};
    cadb_net_config_t net_config = {&ops, &mock, 1000u};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;

    queue_packet(&mock, CADB_CMD_CNXN, CADB_PROTOCOL_MIN_VERSION, 4096u);
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    adb_config.net = net;
    adb_config.socket_handle = 7;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);
    assert(cadb_is_connected(adb));
    cadb_destroy(adb);
    cadb_net_destroy(net);

    assert_invalid_cnxn(CADB_PROTOCOL_MIN_VERSION - 1u, 4096u);
    assert_invalid_cnxn(CADB_PROTOCOL_VERSION + 1u, 4096u);
    assert_invalid_cnxn(CADB_PROTOCOL_VERSION, 0u);
}

int main(void)
{
    test_cnxn_version_and_payload_validation();
    test_tls_error_and_cancellation_propagation();
    test_peer_disconnect_during_handshake();
    test_partial_frame_disconnect_and_timeout();
    tls_mock_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          mock_start_tls};
    cadb_net_config_t net_config = {&ops, &mock, 1000u};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;

    queue_packet(&mock, CADB_CMD_STLS, CADB_STLS_VERSION, 0u);
    queue_packet(&mock, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u);
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    adb_config.net = net;
    adb_config.socket_handle = 7;
    adb_config.timeout_ms = 1000u;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);
    assert(mock.start_tls_count == 1u);
    assert(mock.stls_send_count == 1u);
    assert(mock.last_tls_timeout_ms == 1000u);
    cadb_destroy(adb);
    cadb_net_destroy(net);

    memset(&mock, 0, sizeof(mock));
    queue_packet(&mock, CADB_CMD_STLS, 0u, 0u);
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    adb_config.net = net;
    adb_config.socket_handle = 7;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_ERR_PROTOCOL);
    assert(mock.start_tls_count == 0u);
    cadb_destroy(adb);
    cadb_net_destroy(net);

    memset(&mock, 0, sizeof(mock));
    mock.tls_result = CADB_ERR_TIMEOUT;
    queue_packet(&mock, CADB_CMD_STLS, CADB_STLS_VERSION, 0u);
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    adb_config.net = net;
    adb_config.socket_handle = 7;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_ERR_TIMEOUT);
    assert(mock.start_tls_count == 1u);
    cadb_destroy(adb);
    cadb_net_destroy(net);

    memset(&mock, 0, sizeof(mock));
    queue_packet(&mock, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u);
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    adb_config.net = net;
    adb_config.socket_handle = 7;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);
    assert(mock.start_tls_count == 0u);
    assert(mock.stls_send_count == 0u);
    cadb_destroy(adb);
    cadb_net_destroy(net);

    memset(&mock, 0, sizeof(mock));
    queue_packet(&mock, CADB_CMD_STLS, CADB_STLS_VERSION, 0u);
    ops.start_tls = NULL;
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    adb_config.net = net;
    adb_config.socket_handle = 7;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_ERR_NOT_SUPPORTED);
    cadb_destroy(adb);
    cadb_net_destroy(net);
    puts("ADB STLS upgrade tests passed");
    return 0;
}

/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/task.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct mock_peer {
    uint8_t response[512];
    size_t response_length;
    size_t response_offset;
    uint32_t remote_id;
    bool emit_device_info;
} mock_peer_t;

static void queue_packet(mock_peer_t *peer, uint32_t command, uint32_t arg0,
                         uint32_t arg1, const uint8_t *payload, uint32_t length)
{
    cadb_packet_t packet = {command, arg0, arg1, payload, length, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    assert(peer->response_length + sizeof(header) + length <=
           sizeof(peer->response));
    assert(cadb_encode_header(&packet, header) == CADB_OK);
    memcpy(peer->response + peer->response_length, header, sizeof(header));
    peer->response_length += sizeof(header);
    if (length > 0u) {
        memcpy(peer->response + peer->response_length, payload, length);
        peer->response_length += length;
    }
}

static cadb_err_t sign_unused(void *context, const uint8_t *challenge,
                              size_t challenge_length, uint8_t *signature,
                              size_t signature_capacity,
                              size_t *out_signature_length)
{
    (void)context;
    (void)challenge;
    (void)challenge_length;
    (void)signature;
    (void)signature_capacity;
    (void)out_signature_length;
    return CADB_ERR_AUTH;
}

static cadb_err_t public_key_unused(void *context, uint8_t *public_key,
                                    size_t capacity,
                                    size_t *out_public_key_length)
{
    (void)context;
    (void)public_key;
    (void)capacity;
    (void)out_public_key_length;
    return CADB_ERR_AUTH;
}

static cadb_err_t mock_connect(void *context, const cadb_endpoint_t *endpoint,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *out_handle)
{
    (void)context;
    (void)endpoint;
    (void)timeout_ms;
    (void)cancel;
    *out_handle = 1;
    return CADB_OK;
}

static void store_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

/* Wraps payload in one shell v2 record (id + LE32 length + payload). */
static void queue_v2_record(mock_peer_t *peer, uint32_t remote, uint32_t local,
                            uint8_t id, const uint8_t *payload, uint32_t length)
{
    uint8_t record[5 + 512];

    assert(5u + length <= sizeof(record));
    record[0] = id;
    store_le32(record + 1, length);
    if (length > 0u) {
        memcpy(record + 5, payload, length);
    }
    queue_packet(peer, CADB_CMD_WRTE, remote, local, record, 5u + length);
}

static cadb_err_t mock_send(void *context, cadb_socket_t handle,
                            const uint8_t *data, size_t length,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            size_t *out_sent)
{
    mock_peer_t *peer = context;
    cadb_packet_t packet;
    (void)handle;
    (void)timeout_ms;
    (void)cancel;
    *out_sent = length;
    if (length < CADB_HEADER_SIZE ||
        cadb_decode_header(data, &packet) != CADB_OK) {
        return CADB_OK;
    }
    if (packet.command == CADB_CMD_CNXN) {
        queue_packet(peer, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u, NULL,
                     0u);
    } else if (packet.command == CADB_CMD_OPEN) {
        uint32_t remote = ++peer->remote_id;
        uint8_t exit_payload = 0u;

        queue_packet(peer, CADB_CMD_OKAY, remote, packet.arg0, NULL, 0u);
        if (peer->emit_device_info) {
            static const char props[] =
                "null\nBRAVIA\nSony\nSony\n11\n30\narm64-v8a\nSER123\nhk\n";
            queue_v2_record(peer, remote, packet.arg0, 1u,
                            (const uint8_t *)props,
                            (uint32_t)(sizeof(props) - 1u));
            peer->emit_device_info = false;
        }
        queue_v2_record(peer, remote, packet.arg0, 3u, &exit_payload, 1u);
        queue_packet(peer, CADB_CMD_CLSE, remote, packet.arg0, NULL, 0u);
    }
    return CADB_OK;
}

static cadb_err_t mock_receive(void *context, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               size_t *out_received)
{
    mock_peer_t *peer = context;
    size_t available = peer->response_length - peer->response_offset;
    size_t count = available < capacity ? available : capacity;
    (void)handle;
    (void)timeout_ms;
    (void)cancel;
    if (count == 0u) {
        return CADB_ERR_IO;
    }
    memcpy(buffer, peer->response + peer->response_offset, count);
    peer->response_offset += count;
    *out_received = count;
    if (peer->response_offset == peer->response_length) {
        peer->response_offset = 0u;
        peer->response_length = 0u;
    }
    return CADB_OK;
}

static void mock_close(void *context, cadb_socket_t handle)
{
    (void)context;
    (void)handle;
}

int main(void)
{
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    mock_peer_t peer = {0};
    cadb_net_config_t net_config = {&ops, &peer, 100u};
    cadb_net_t *net = NULL;
    cadb_endpoint_t endpoint = {{0}, 1u};
    cadb_config_t adb_config = {0};
    cadb_t *adb = NULL;
    cadb_sync_config_t sync_config = {0};
    cadb_sync_t *sync = NULL;
    cadb_task_config_t task_config = {0};
    cadb_task_runner_t *runner = NULL;
    cadb_task_info_t task = {0};
    cadb_install_apk_request_t install_request = {0};
    cadb_device_info_t device_info = {0};
    char install_output[32] = "stale error";
    size_t install_output_length = 99u;
    bool install_output_truncated = true;

    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    assert(cadb_net_connect(net, &endpoint, 100u, NULL,
                            &adb_config.socket_handle) == CADB_OK);
    adb_config.net = net;
    adb_config.auth.sign = sign_unused;
    adb_config.auth.get_public_key = public_key_unused;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    sync_config.adb = adb;
    assert(cadb_sync_create(&sync_config, &sync) == CADB_OK);
    task_config.adb = adb;
    task_config.sync = sync;
    assert(cadb_task_runner_create(&task_config, &runner) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);

    assert(cadb_task_send_text(runner, "Hello world", NULL, &task) == CADB_OK);
    assert(cadb_task_send_text(runner, "It's fine", NULL, &task) == CADB_OK);
    assert(cadb_task_send_text(runner, "你好", NULL, &task) == CADB_OK);
    assert(cadb_task_send_text(runner, "line\nbreak", NULL, &task) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(cadb_task_send_text(runner, "", NULL, &task) ==
           CADB_ERR_INVALID_ARGUMENT);

    assert(cadb_task_send_key(runner, 3u, NULL, &task) == CADB_OK);
    assert(cadb_task_exec_command(runner, "echo ok", NULL, &task) == CADB_OK);

    peer.emit_device_info = true;
    assert(cadb_task_query_device(runner, NULL, &device_info) == CADB_OK);
    assert(strcmp(device_info.name, "BRAVIA") == 0);
    assert(strcmp(device_info.model, "BRAVIA") == 0);
    assert(strcmp(device_info.brand, "Sony") == 0);
    assert(strcmp(device_info.architecture, "arm64-v8a") == 0);
    assert(strcmp(device_info.serial, "SER123") == 0);

    install_request.install_output = install_output;
    install_request.install_output_capacity = sizeof(install_output);
    install_request.install_output_length = &install_output_length;
    install_request.install_output_truncated = &install_output_truncated;
    assert(cadb_task_install_apk(runner, &install_request, NULL, &task) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(install_output[0] == '\0' && install_output_length == 0u);
    assert(!install_output_truncated);

    cadb_task_runner_destroy(runner);
    cadb_sync_destroy(sync);
    cadb_destroy(adb);
    cadb_net_close(net, adb_config.socket_handle);
    cadb_net_destroy(net);
    puts("Task validation tests passed");
    return 0;
}

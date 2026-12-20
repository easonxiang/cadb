/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/adb.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct auth_peer {
    uint8_t incoming[512];
    size_t incoming_length;
    size_t incoming_offset;
    uint8_t token[CADB_AUTH_TOKEN_SIZE + 1u];
    uint32_t token_length;
    uint32_t token_arg1;
    unsigned signature_packets;
    unsigned public_key_packets;
    unsigned sign_calls;
    unsigned public_key_calls;
    cadb_cancel_t *cancel_after_send;
    bool repeat_auth_token_after_public_key;
} auth_peer_t;

static void queue_packet(auth_peer_t *peer, uint32_t command, uint32_t arg0,
                         uint32_t arg1, const uint8_t *payload, uint32_t length)
{
    cadb_packet_t packet = {command, arg0, arg1, payload, length, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    assert(peer->incoming_length + sizeof(header) + length <=
           sizeof(peer->incoming));
    assert(cadb_encode_header(&packet, header) == CADB_OK);
    memcpy(peer->incoming + peer->incoming_length, header, sizeof(header));
    peer->incoming_length += sizeof(header);
    if (length > 0u) {
        memcpy(peer->incoming + peer->incoming_length, payload, length);
        peer->incoming_length += length;
    }
}

static cadb_err_t mock_connect(void *context, const cadb_endpoint_t *endpoint,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *out_handle)
{
    (void)context;
    (void)endpoint;
    (void)timeout_ms;
    (void)cancel;
    *out_handle = 9;
    return CADB_OK;
}

static cadb_err_t mock_send(void *context, cadb_socket_t handle,
                            const uint8_t *data, size_t length,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            size_t *out_sent)
{
    auth_peer_t *peer = context;
    cadb_packet_t packet;
    (void)timeout_ms;
    (void)cancel;
    assert(handle == 9);
    *out_sent = length;
    if (length != CADB_HEADER_SIZE ||
        cadb_decode_header(data, &packet) != CADB_OK) {
        return CADB_OK;
    }
    if (peer->cancel_after_send != NULL) {
        cadb_cancel_trigger(peer->cancel_after_send);
        return CADB_OK;
    }
    if (packet.command == CADB_CMD_CNXN) {
        queue_packet(peer, CADB_CMD_AUTH, CADB_AUTH_TOKEN, peer->token_arg1,
                     peer->token, peer->token_length);
    } else if (packet.command == CADB_CMD_AUTH &&
               packet.arg0 == CADB_AUTH_SIGNATURE) {
        peer->signature_packets++;
        queue_packet(peer, CADB_CMD_AUTH, CADB_AUTH_TOKEN, peer->token_arg1,
                     peer->token, peer->token_length);
    } else if (packet.command == CADB_CMD_AUTH &&
               packet.arg0 == CADB_AUTH_RSAPUBLICKEY) {
        peer->public_key_packets++;
        if (peer->repeat_auth_token_after_public_key) {
            queue_packet(peer, CADB_CMD_AUTH, CADB_AUTH_TOKEN,
                         peer->token_arg1, peer->token, peer->token_length);
        } else {
            queue_packet(peer, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u,
                         NULL, 0u);
        }
    }
    return CADB_OK;
}

static cadb_err_t mock_receive(void *context, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               size_t *out_received)
{
    auth_peer_t *peer = context;
    size_t available = peer->incoming_length - peer->incoming_offset;
    size_t count = available < capacity ? available : capacity;
    (void)timeout_ms;
    (void)cancel;
    assert(handle == 9);
    if (count == 0u) {
        return CADB_ERR_IO;
    }
    memcpy(buffer, peer->incoming + peer->incoming_offset, count);
    peer->incoming_offset += count;
    *out_received = count;
    if (peer->incoming_offset == peer->incoming_length) {
        peer->incoming_offset = 0u;
        peer->incoming_length = 0u;
    }
    return CADB_OK;
}

static void mock_close(void *context, cadb_socket_t handle)
{
    (void)context;
    assert(handle == 9);
}

static cadb_err_t sign_token(void *context, const uint8_t *challenge,
                             size_t challenge_length, uint8_t *signature,
                             size_t signature_capacity, size_t *out_length)
{
    auth_peer_t *peer = context;
    assert(challenge_length == CADB_AUTH_TOKEN_SIZE);
    assert(memcmp(challenge, peer->token, CADB_AUTH_TOKEN_SIZE) == 0);
    assert(signature_capacity >= 3u);
    signature[0] = 0xaa;
    signature[1] = 0x55;
    signature[2] = 0x01;
    *out_length = 3u;
    peer->sign_calls++;
    return CADB_OK;
}

static cadb_err_t get_public_key(void *context, uint8_t *public_key,
                                 size_t capacity, size_t *out_length)
{
    auth_peer_t *peer = context;
    static const uint8_t expected[] = "mock adb public key";
    assert(capacity >= sizeof(expected));
    memcpy(public_key, expected, sizeof(expected) - 1u);
    *out_length = sizeof(expected) - 1u;
    peer->public_key_calls++;
    return CADB_OK;
}

static void test_invalid_token_lengths_are_rejected(void)
{
    static const struct {
        uint32_t length;
        uint32_t arg1;
    } invalid_challenges[] = {{CADB_AUTH_TOKEN_SIZE - 1u, 0u},
                              {CADB_AUTH_TOKEN_SIZE + 1u, 0u},
                              {CADB_AUTH_TOKEN_SIZE, 1u}};
    size_t i;

    for (i = 0u;
         i < sizeof(invalid_challenges) / sizeof(invalid_challenges[0]); ++i) {
        auth_peer_t peer = {0};
        cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                              NULL};
        cadb_net_config_t net_config = {&ops, &peer, 1000u};
        cadb_endpoint_t endpoint = {{0}, 5555u};
        cadb_config_t adb_config = {0};
        cadb_net_t *net = NULL;
        cadb_t *adb = NULL;

        peer.token_length = invalid_challenges[i].length;
        peer.token_arg1 = invalid_challenges[i].arg1;
        assert(cadb_net_create(&net_config, &net) == CADB_OK);
        assert(cadb_net_connect(net, &endpoint, 1000u, NULL,
                                &adb_config.socket_handle) == CADB_OK);
        adb_config.net = net;
        adb_config.auth.context = &peer;
        adb_config.auth.sign = sign_token;
        adb_config.auth.get_public_key = get_public_key;
        assert(cadb_create(&adb_config, &adb) == CADB_OK);
        assert(cadb_connect(adb, NULL) == CADB_ERR_PROTOCOL);
        assert(peer.sign_calls == 0u && peer.public_key_calls == 0u);

        cadb_destroy(adb);
        cadb_net_close(net, adb_config.socket_handle);
        cadb_net_destroy(net);
    }
}

static void test_cancel_during_handshake(void)
{
    auth_peer_t peer = {0};
    cadb_cancel_t *cancel = NULL;
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t net_config = {&ops, &peer, 1000u};
    cadb_endpoint_t endpoint = {{0}, 5555u};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;

    assert(cadb_cancel_create(&cancel) == CADB_OK);

    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    assert(cadb_net_connect(net, &endpoint, 1000u, NULL,
                            &adb_config.socket_handle) == CADB_OK);
    adb_config.net = net;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    cadb_cancel_trigger(cancel);
    assert(cadb_connect(adb, cancel) == CADB_ERR_CANCELLED);
    cadb_cancel_reset(cancel);
    peer.cancel_after_send = cancel;
    assert(cadb_connect(adb, cancel) == CADB_ERR_CANCELLED);
    assert(peer.incoming_length == 0u && peer.incoming_offset == 0u);
    cadb_cancel_reset(cancel);
    assert(cadb_connect(adb, cancel) == CADB_ERR_BUSY);

    cadb_destroy(adb);
    cadb_net_close(net, adb_config.socket_handle);
    cadb_net_destroy(net);
    cadb_cancel_destroy(cancel);
}

static void test_auth_round_limit(void)
{
    auth_peer_t peer = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t net_config = {&ops, &peer, 1000u};
    cadb_endpoint_t endpoint = {{0}, 5555u};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;

    memset(peer.token, 0x3c, sizeof(peer.token));
    peer.token_length = CADB_AUTH_TOKEN_SIZE;
    peer.repeat_auth_token_after_public_key = true;
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    assert(cadb_net_connect(net, &endpoint, 1000u, NULL,
                            &adb_config.socket_handle) == CADB_OK);
    adb_config.net = net;
    adb_config.auth.context = &peer;
    adb_config.auth.sign = sign_token;
    adb_config.auth.get_public_key = get_public_key;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_ERR_AUTH);
    assert(!cadb_is_connected(adb));
    assert(peer.sign_calls == 1u && peer.signature_packets == 1u);
    assert(peer.public_key_calls == 1u && peer.public_key_packets == 1u);

    cadb_destroy(adb);
    cadb_net_close(net, adb_config.socket_handle);
    cadb_net_destroy(net);
}

int main(void)
{
    auth_peer_t peer = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t net_config = {&ops, &peer, 1000u};
    cadb_endpoint_t endpoint = {{0}, 5555u};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;

    memset(peer.token, 0x3c, sizeof(peer.token));
    peer.token_length = CADB_AUTH_TOKEN_SIZE;
    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    assert(cadb_net_connect(net, &endpoint, 1000u, NULL,
                            &adb_config.socket_handle) == CADB_OK);
    adb_config.net = net;
    adb_config.auth.context = &peer;
    adb_config.auth.sign = sign_token;
    adb_config.auth.get_public_key = get_public_key;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_ERR_BUSY);
    assert(peer.sign_calls == 1u);
    assert(peer.signature_packets == 1u);
    assert(peer.public_key_calls == 1u);
    assert(peer.public_key_packets == 1u);

    cadb_destroy(adb);
    cadb_net_close(net, adb_config.socket_handle);
    cadb_net_destroy(net);
    test_cancel_during_handshake();
    test_invalid_token_lengths_are_rejected();
    test_auth_round_limit();
    puts("ADB AUTH callback flow tests passed");
    return 0;
}

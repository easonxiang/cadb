/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "cadb/net.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>

static void set_endpoint(cadb_endpoint_t *endpoint, const char *host,
                         uint16_t port)
{
    memset(endpoint, 0, sizeof(*endpoint));
    (void)snprintf(endpoint->host, sizeof(endpoint->host), "%s", host);
    endpoint->port = port;
}

int main(void)
{
    cadb_net_config_t config = {0};
    cadb_net_t *net = NULL;
    cadb_endpoint_t endpoint;
    cadb_socket_t handle = CADB_INVALID_SOCKET;
    cadb_cancel_t *cancel = NULL;
    WSADATA wsa_data;
    SOCKET listener = INVALID_SOCKET;
    SOCKET peer = INVALID_SOCKET;
    struct sockaddr_in address;
    int address_length = (int)sizeof(address);
    uint8_t buffer[16];
    size_t received = 99u;
    char received_text[8] = {0};

    config.default_timeout_ms = 500u;
    assert(cadb_net_create(&config, &net) == CADB_OK);

    set_endpoint(&endpoint, "localhost", 5555u);
    assert(cadb_net_connect(net, &endpoint, 100u, NULL, &handle) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(handle == CADB_INVALID_SOCKET);

    set_endpoint(&endpoint, "127.0.0.1", 1u);
    assert(cadb_net_connect(net, &endpoint, 2000u, NULL, &handle) ==
           CADB_ERR_IO);
    assert(handle == CADB_INVALID_SOCKET);

    assert(cadb_cancel_create(&cancel) == CADB_OK);
    cadb_cancel_trigger(cancel);
    assert(cadb_net_connect(net, &endpoint, 100u, cancel, &handle) ==
           CADB_ERR_CANCELLED);
    assert(handle == CADB_INVALID_SOCKET);
    cadb_cancel_destroy(cancel);

    assert(WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0);
    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(listener != INVALID_SOCKET);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    assert(bind(listener, (struct sockaddr *)&address,
                (int)sizeof(address)) == 0);
    assert(listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address,
                       &address_length) == 0);

    set_endpoint(&endpoint, "127.0.0.1", ntohs(address.sin_port));
    assert(cadb_net_connect(net, &endpoint, 1000u, NULL, &handle) == CADB_OK);
    peer = accept(listener, NULL, NULL);
    assert(peer != INVALID_SOCKET);

    /* No bytes yet: timeout consumes nothing. */
    assert(cadb_net_receive_some(net, handle, buffer, sizeof(buffer), 50u,
                                 NULL, &received) == CADB_ERR_TIMEOUT);
    assert(received == 0u);

    assert(send(peer, "hello", 5, 0) == 5);
    /* TCP is a byte stream: receive_some may return a partial payload. */
    received = 0u;
    while (received < 5u) {
        size_t chunk = 0u;
        assert(cadb_net_receive_some(net, handle, buffer + received,
                                     sizeof(buffer) - received, 1000u, NULL,
                                     &chunk) == CADB_OK);
        assert(chunk > 0u);
        received += chunk;
    }
    assert(received == 5u);
    assert(memcmp(buffer, "hello", 5u) == 0);

    assert(cadb_net_send_all(net, handle, (const uint8_t *)"world", 5u,
                             1000u, NULL) == CADB_OK);
    {
        size_t got = 0u;
        while (got < 5u) {
            int chunk = recv(peer, received_text + got, (int)(5u - got), 0);
            assert(chunk > 0);
            got += (size_t)chunk;
        }
    }
    assert(memcmp(received_text, "world", 5u) == 0);

    /* Orderly peer shutdown is EOF: CADB_OK with zero bytes. */
    assert(closesocket(peer) == 0);
    peer = INVALID_SOCKET;
    received = 99u;
    assert(cadb_net_receive_some(net, handle, buffer, sizeof(buffer), 1000u,
                                 NULL, &received) == CADB_OK);
    assert(received == 0u);

    cadb_net_close(net, handle);
    assert(closesocket(listener) == 0);
    assert(WSACleanup() == 0);
    cadb_net_destroy(net);
    puts("Winsock network loopback, EOF, and timeout tests passed");
    return 0;
}

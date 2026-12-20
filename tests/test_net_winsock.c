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

static int g_phase = 0;

/* Report the failing phase/line as a CI annotation so failures are
 * diagnosable from the job summary without the full test log. */
#define CHECK(...)                                                             \
    do {                                                                       \
        if (!(__VA_ARGS__)) {                                                  \
            fprintf(stderr,                                                    \
                    "::error::test_net_winsock phase %d line %d: %s\n",       \
                    g_phase, __LINE__, #__VA_ARGS__);                          \
            return 1;                                                          \
        }                                                                      \
    } while (0)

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

    g_phase = 1;
    config.default_timeout_ms = 500u;
    CHECK(cadb_net_create(&config, &net) == CADB_OK);

    set_endpoint(&endpoint, "localhost", 5555u);
    CHECK(cadb_net_connect(net, &endpoint, 100u, NULL, &handle) ==
           CADB_ERR_INVALID_ARGUMENT);
    CHECK(handle == CADB_INVALID_SOCKET);

    g_phase = 2;
    /* Refused connect: use a just-closed loopback ephemeral port.
     * Connecting to a well-known low port (e.g. 1) is not reliable on
     * CI runners, where the SYN may be dropped instead of refused,
     * which correctly surfaces as a timeout rather than an I/O error. */
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0);
    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(listener != INVALID_SOCKET);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    CHECK(bind(listener, (struct sockaddr *)&address,
               (int)sizeof(address)) == 0);
    address_length = (int)sizeof(address);
    CHECK(getsockname(listener, (struct sockaddr *)&address,
                      &address_length) == 0);
    set_endpoint(&endpoint, "127.0.0.1", ntohs(address.sin_port));
    CHECK(closesocket(listener) == 0);
    listener = INVALID_SOCKET;
    {
        /* A closed loopback port normally refuses immediately
         * (CADB_ERR_IO), but some hosts/firewalls drop the SYN
         * instead of returning RST, in which case CADB_ERR_TIMEOUT
         * is the correct transport outcome. Either is acceptable;
         * success or cancellation is not. */
        cadb_err_t connect_result =
            cadb_net_connect(net, &endpoint, 2000u, NULL, &handle);
        CHECK(connect_result == CADB_ERR_IO ||
              connect_result == CADB_ERR_TIMEOUT);
    }
    CHECK(handle == CADB_INVALID_SOCKET);

    g_phase = 3;
    CHECK(cadb_cancel_create(&cancel) == CADB_OK);
    cadb_cancel_trigger(cancel);
    CHECK(cadb_net_connect(net, &endpoint, 100u, cancel, &handle) ==
           CADB_ERR_CANCELLED);
    CHECK(handle == CADB_INVALID_SOCKET);
    cadb_cancel_destroy(cancel);

    g_phase = 4;
    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(listener != INVALID_SOCKET);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    CHECK(bind(listener, (struct sockaddr *)&address,
                (int)sizeof(address)) == 0);
    CHECK(listen(listener, 1) == 0);
    CHECK(getsockname(listener, (struct sockaddr *)&address,
                       &address_length) == 0);

    set_endpoint(&endpoint, "127.0.0.1", ntohs(address.sin_port));
    CHECK(cadb_net_connect(net, &endpoint, 1000u, NULL, &handle) == CADB_OK);
    peer = accept(listener, NULL, NULL);
    CHECK(peer != INVALID_SOCKET);

    g_phase = 5;
    /* No bytes yet: timeout consumes nothing. */
    CHECK(cadb_net_receive_some(net, handle, buffer, sizeof(buffer), 50u,
                                 NULL, &received) == CADB_ERR_TIMEOUT);
    CHECK(received == 0u);

    CHECK(send(peer, "hello", 5, 0) == 5);
    /* TCP is a byte stream: receive_some may return a partial payload. */
    received = 0u;
    while (received < 5u) {
        size_t chunk = 0u;
        CHECK(cadb_net_receive_some(net, handle, buffer + received,
                                     sizeof(buffer) - received, 1000u, NULL,
                                     &chunk) == CADB_OK);
        CHECK(chunk > 0u);
        received += chunk;
    }
    CHECK(received == 5u);
    CHECK(memcmp(buffer, "hello", 5u) == 0);

    g_phase = 6;
    CHECK(cadb_net_send_all(net, handle, (const uint8_t *)"world", 5u,
                             1000u, NULL) == CADB_OK);
    {
        size_t got = 0u;
        while (got < 5u) {
            int chunk = recv(peer, received_text + got, (int)(5u - got), 0);
            CHECK(chunk > 0);
            got += (size_t)chunk;
        }
    }
    CHECK(memcmp(received_text, "world", 5u) == 0);

    g_phase = 7;
    /* Orderly peer shutdown is EOF: CADB_OK with zero bytes. */
    CHECK(closesocket(peer) == 0);
    peer = INVALID_SOCKET;
    received = 99u;
    CHECK(cadb_net_receive_some(net, handle, buffer, sizeof(buffer), 1000u,
                                 NULL, &received) == CADB_OK);
    CHECK(received == 0u);

    g_phase = 8;
    cadb_net_close(net, handle);
    CHECK(closesocket(listener) == 0);
    CHECK(WSACleanup() == 0);
    cadb_net_destroy(net);
    puts("Winsock network loopback, EOF, and timeout tests passed");
    return 0;
}

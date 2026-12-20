/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/net.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    cadb_net_config_t config = {0};
    cadb_net_t *net = NULL;
    cadb_endpoint_t endpoint = {0};
    cadb_socket_t handle = CADB_INVALID_SOCKET;
    cadb_cancel_t *cancel = NULL;

    config.default_timeout_ms = 500u;
    assert(cadb_net_create(&config, &net) == CADB_OK);

    (void)snprintf(endpoint.host, sizeof(endpoint.host), "localhost");
    endpoint.port = 5555u;
    assert(cadb_net_connect(net, &endpoint, 100u, NULL, &handle) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(handle == CADB_INVALID_SOCKET);

    memset(&endpoint, 0, sizeof(endpoint));
    (void)snprintf(endpoint.host, sizeof(endpoint.host), "127.0.0.1");
    endpoint.port = 1u;
    assert(cadb_net_connect(net, &endpoint, 100u, NULL, &handle) ==
           CADB_ERR_IO);

    assert(cadb_cancel_create(&cancel) == CADB_OK);
    cadb_cancel_trigger(cancel);
    assert(cadb_net_connect(net, &endpoint, 100u, cancel, &handle) ==
           CADB_ERR_CANCELLED);
    assert(handle == CADB_INVALID_SOCKET);

    cadb_cancel_destroy(cancel);
    cadb_net_destroy(net);
    puts("POSIX network deadline and numeric-host tests passed");
    return 0;
}

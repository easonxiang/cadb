/* SPDX-License-Identifier: MIT */
#include "cadb_sample.h"

#include "cadb/cadb.h"

#include <string.h>

#define SAMPLE_TIMEOUT_MS 5000u

int32_t cadb_sample_query_model(const char *host, uint16_t port,
                                char *out_model, size_t out_capacity)
{
    cadb_net_config_t net_config = {0};
    cadb_endpoint_t endpoint = {0};
    cadb_config_t adb_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;
    cadb_socket_t socket_handle = CADB_INVALID_SOCKET;
    cadb_err_t err;
    size_t host_length;
    size_t output_length = 0u;

    if (host == NULL || host[0] == '\0' || port == 0u ||
        out_model == NULL || out_capacity == 0u) {
        return (int32_t)CADB_ERR_INVALID_ARGUMENT;
    }
    out_model[0] = '\0';

    host_length = strlen(host);
    if (host_length >= sizeof(endpoint.host)) {
        return (int32_t)CADB_ERR_INVALID_ARGUMENT;
    }
    memcpy(endpoint.host, host, host_length + 1u);
    endpoint.port = port;

    net_config.default_timeout_ms = SAMPLE_TIMEOUT_MS;
    err = cadb_net_create(&net_config, &net);
    if (err != CADB_OK) {
        goto cleanup;
    }

    err = cadb_net_connect(net, &endpoint, SAMPLE_TIMEOUT_MS, NULL,
                           &socket_handle);
    if (err != CADB_OK) {
        goto cleanup;
    }

    adb_config.net = net;
    adb_config.socket_handle = socket_handle;
    adb_config.timeout_ms = SAMPLE_TIMEOUT_MS;
    adb_config.auth_timeout_ms = SAMPLE_TIMEOUT_MS;
    err = cadb_create(&adb_config, &adb);
    if (err != CADB_OK) {
        goto cleanup;
    }

    err = cadb_connect(adb, NULL);
    if (err == CADB_OK) {
        err = cadb_exec(adb, "shell:getprop ro.product.model",
                        (uint8_t *)out_model, out_capacity - 1u,
                        &output_length, NULL);
    }
    if (err == CADB_OK) {
        out_model[output_length] = '\0';
    }

cleanup:
    cadb_destroy(adb);
    if (socket_handle != CADB_INVALID_SOCKET) {
        cadb_net_close(net, socket_handle);
    }
    cadb_net_destroy(net);
    return (int32_t)err;
}

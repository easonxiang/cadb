/* SPDX-License-Identifier: MIT */
#include "cadb/net.h"
#include "cadb_internal.h"

#include <stdlib.h>

#define CADB_DEFAULT_TIMEOUT_MS 10000u

struct cadb_net {
    cadb_net_config_t config;
};

cadb_err_t cadb_net_create(const cadb_net_config_t *config, cadb_net_t **out_net)
{
    cadb_net_t *net;
    const cadb_net_ops_t *ops;

    if (config == NULL || out_net == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_net = NULL;

    ops = config->ops;
    if (ops != NULL) {
        if (ops->connect == NULL || ops->send == NULL ||
            ops->receive == NULL || ops->close == NULL) {
            return CADB_ERR_INVALID_ARGUMENT;
        }
    } else {
#if defined(CADB_WITH_WINSOCK_NET)
        ops = cadb_net_winsock_ops();
#elif defined(CADB_WITH_POSIX_NET)
        ops = cadb_net_posix_ops();
#else
        return CADB_ERR_NOT_SUPPORTED;
#endif
    }

    net = calloc(1, sizeof(*net));
    if (net == NULL) {
        return CADB_ERR_NO_MEMORY;
    }

    net->config = *config;
    net->config.ops = ops;
    if (net->config.default_timeout_ms == 0u) {
        net->config.default_timeout_ms = CADB_DEFAULT_TIMEOUT_MS;
    }

    *out_net = net;
    return CADB_OK;
}

void cadb_net_destroy(cadb_net_t *net)
{
    free(net);
}

cadb_err_t cadb_net_connect(cadb_net_t *net, const cadb_endpoint_t *endpoint,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            cadb_socket_t *out_handle)
{
    cadb_err_t err;

    if (net == NULL || endpoint == NULL || out_handle == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_handle = CADB_INVALID_SOCKET;
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }
    if (timeout_ms == 0u) {
        timeout_ms = net->config.default_timeout_ms;
    }
    err = net->config.ops->connect(net->config.context, endpoint, timeout_ms,
                                   cancel, out_handle);
    if (err != CADB_OK) {
        if (*out_handle != CADB_INVALID_SOCKET) {
            net->config.ops->close(net->config.context, *out_handle);
            *out_handle = CADB_INVALID_SOCKET;
        }
        return err;
    }
    if (*out_handle == CADB_INVALID_SOCKET) {
        return CADB_ERR_IO;
    }
    return CADB_OK;
}

cadb_err_t cadb_net_send_all(cadb_net_t *net, cadb_socket_t handle,
                             const uint8_t *data, size_t length,
                             uint32_t timeout_ms, const cadb_cancel_t *cancel)
{
    size_t offset = 0;

    if (net == NULL || (data == NULL && length > 0u)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (timeout_ms == 0u) {
        timeout_ms = net->config.default_timeout_ms;
    }

    while (offset < length) {
        size_t sent = 0;
        cadb_err_t err;

        if (cadb_cancel_is_triggered(cancel)) {
            return CADB_ERR_CANCELLED;
        }
        err = net->config.ops->send(net->config.context, handle, data + offset,
                                    length - offset, timeout_ms, cancel, &sent);
        if (err != CADB_OK) {
            return err;
        }
        if (sent == 0u || sent > length - offset) {
            return CADB_ERR_IO;
        }
        offset += sent;
    }

    return CADB_OK;
}

cadb_err_t cadb_net_receive_exact(cadb_net_t *net, cadb_socket_t handle,
                                  uint8_t *buffer, size_t length,
                                  uint32_t timeout_ms,
                                  const cadb_cancel_t *cancel)
{
    size_t offset = 0;

    if (net == NULL || (buffer == NULL && length > 0u)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (timeout_ms == 0u) {
        timeout_ms = net->config.default_timeout_ms;
    }

    while (offset < length) {
        size_t got = 0;
        cadb_err_t err;

        if (cadb_cancel_is_triggered(cancel)) {
            return CADB_ERR_CANCELLED;
        }
        err = net->config.ops->receive(net->config.context, handle,
                                       buffer + offset, length - offset,
                                       timeout_ms, cancel, &got);
        if (err != CADB_OK) {
            return err;
        }
        if (got == 0u || got > length - offset) {
            return CADB_ERR_IO;
        }
        offset += got;
    }

    return CADB_OK;
}

void cadb_net_close(cadb_net_t *net, cadb_socket_t handle)
{
    if (net != NULL) {
        net->config.ops->close(net->config.context, handle);
    }
}

cadb_err_t cadb_net_start_tls(cadb_net_t *net, cadb_socket_t handle,
                              uint32_t timeout_ms, const cadb_cancel_t *cancel)
{
    if (net == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }
    if (timeout_ms == 0u) {
        timeout_ms = net->config.default_timeout_ms;
    }
    if (net->config.ops->start_tls == NULL) {
        return CADB_ERR_NOT_SUPPORTED;
    }
    return net->config.ops->start_tls(net->config.context, handle, timeout_ms,
                                      cancel);
}

cadb_err_t cadb_net_receive_some(cadb_net_t *net, cadb_socket_t handle,
                                 uint8_t *buffer, size_t capacity,
                                 uint32_t timeout_ms,
                                 const cadb_cancel_t *cancel,
                                 size_t *out_received)
{
    cadb_err_t err;

    if (net == NULL || (buffer == NULL && capacity > 0u) ||
        out_received == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_received = 0;
    if (capacity == 0u) {
        return CADB_OK;
    }
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }
    if (timeout_ms == 0u) {
        timeout_ms = net->config.default_timeout_ms;
    }
    err = net->config.ops->receive(net->config.context, handle, buffer,
                                   capacity, timeout_ms, cancel, out_received);
    if (err != CADB_OK) {
        *out_received = 0;
        return err;
    }
    if (*out_received > capacity) {
        *out_received = 0;
        return CADB_ERR_IO;
    }
    return CADB_OK;
}

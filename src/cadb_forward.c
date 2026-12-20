/* SPDX-License-Identifier: MIT */
#include "cadb/forward.h"
#include "cadb_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

cadb_err_t cadb_open_tcp_stream(cadb_t *adb, uint16_t device_port,
                                const cadb_cancel_t *cancel,
                                cadb_stream_t **out_stream)
{
    char service[16];

    if (adb == NULL || device_port == 0u || out_stream == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_stream = NULL;
    (void)snprintf(service, sizeof(service), "tcp:%u",
                   (unsigned int)device_port);
    return cadb_open_stream(adb, service, cancel, out_stream);
}

static uint64_t add_saturating_u64(uint64_t value, size_t increment)
{
    uint64_t amount = (uint64_t)increment;
    return value > UINT64_MAX - amount ? UINT64_MAX : value + amount;
}

cadb_err_t cadb_tcp_forward(const cadb_tcp_forward_config_t *config,
                            cadb_net_t *local_net, cadb_socket_t local_handle,
                            const cadb_cancel_t *cancel,
                            cadb_tcp_forward_result_t *out_result)
{
    cadb_stream_t *stream = NULL;
    uint8_t *device_buf = NULL;
    uint8_t *local_buf = NULL;
    size_t device_pending = 0;
    size_t local_pending = 0;
    uint32_t poll_ms;
    uint32_t max_payload;
    bool ack_ready = true;
    bool local_eof = false;
    bool device_eof = false;
    cadb_err_t err = CADB_OK;

    if (out_result != NULL) {
        memset(out_result, 0, sizeof(*out_result));
    }
    if (config == NULL || config->adb == NULL || config->device_port == 0u ||
        local_net == NULL || local_handle == CADB_INVALID_SOCKET ||
        config->poll_interval_ms > CADB_TCP_FORWARD_MAX_POLL_MS) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    poll_ms = config->poll_interval_ms != 0u
                  ? config->poll_interval_ms
                  : CADB_TCP_FORWARD_DEFAULT_POLL_MS;

    err = cadb_open_tcp_stream(config->adb, config->device_port, cancel,
                               &stream);
    if (err != CADB_OK) {
        return err;
    }
    max_payload = cadb_stream_max_payload(stream);
    device_buf = malloc(max_payload);
    local_buf = malloc(max_payload);
    if (device_buf == NULL || local_buf == NULL) {
        err = CADB_ERR_NO_MEMORY;
        goto cleanup;
    }

    while (!device_eof) {
        if (cadb_cancel_is_triggered(cancel)) {
            err = CADB_ERR_CANCELLED;
            break;
        }

        /* Flush device bytes to the local side first so the poll buffer
         * is free for the next packet. */
        if (device_pending > 0u) {
            err = cadb_net_send_all(local_net, local_handle, device_buf,
                                    device_pending, 0u, cancel);
            if (err != CADB_OK) {
                break;
            }
            if (out_result != NULL) {
                out_result->bytes_to_local =
                    add_saturating_u64(out_result->bytes_to_local,
                                       device_pending);
            }
            device_pending = 0;
        }

        /* Send one local chunk per device OKAY (ADB flow control). */
        if (local_pending > 0u && ack_ready) {
            err = cadb_stream_write_packet(stream, local_buf, local_pending,
                                           cancel);
            if (err != CADB_OK) {
                break;
            }
            if (out_result != NULL) {
                out_result->bytes_to_device =
                    add_saturating_u64(out_result->bytes_to_device,
                                       local_pending);
            }
            local_pending = 0;
            ack_ready = false;
        }

        if (device_pending == 0u) {
            uint32_t command = 0u;
            size_t length = 0;

            err = cadb_stream_poll_packet(stream, poll_ms, cancel, &command,
                                          device_buf, max_payload, &length);
            if (err == CADB_OK) {
                    if (command == CADB_CMD_WRTE) {
                    device_pending = length;
                    err = cadb_stream_send_okay(stream, cancel);
                    if (err != CADB_OK) {
                        break;
                    }
                } else if (command == CADB_CMD_OKAY) {
                    ack_ready = true;
                } else if (command == CADB_CMD_CLSE) {
                    device_eof = true;
                    if (out_result != NULL && !local_eof) {
                        out_result->closed_by_device = true;
                    }
                }
            } else if (err != CADB_ERR_TIMEOUT) {
                break;
            } else {
                err = CADB_OK;
            }
        }

        if (!local_eof && local_pending == 0u && !device_eof) {
            size_t got = 0;

            err = cadb_net_receive_some(local_net, local_handle, local_buf,
                                        max_payload, poll_ms, cancel, &got);
            if (err == CADB_OK) {
                if (got == 0u) {
                    local_eof = true;
                    if (out_result != NULL) {
                        out_result->closed_by_local = true;
                    }
                } else {
                    local_pending = got;
                }
                } else if (err != CADB_ERR_TIMEOUT) {
                break;
            } else {
                err = CADB_OK;
            }
        }

        /* Local EOF with nothing left to send still waits for the device
         * to close so a trailing response is delivered; cancellation
         * ends the bridge when the device keeps the connection open. */
    }

    if (err == CADB_OK && device_pending > 0u) {
        err = cadb_net_send_all(local_net, local_handle, device_buf,
                                device_pending, 0u, cancel);
        if (err == CADB_OK && out_result != NULL) {
            out_result->bytes_to_local =
                add_saturating_u64(out_result->bytes_to_local, device_pending);
        }
        device_pending = 0;
    }

cleanup:
    cadb_stream_close(stream);
    free(device_buf);
    free(local_buf);
    return err;
}

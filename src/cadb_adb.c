/* SPDX-License-Identifier: MIT */
#include "cadb/adb.h"
#include "cadb_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CADB_CLOSED_STREAM_CACHE 16u
#define CADB_DEFAULT_BANNER "host::features=shell_v2,cmd"
#define CADB_DEFAULT_IO_TIMEOUT_MS 10000u

struct cadb_session {
    cadb_config_t config;
    uint32_t next_stream_id;
    uint32_t max_payload;
    uint32_t closed_local[CADB_CLOSED_STREAM_CACHE];
    uint32_t closed_remote[CADB_CLOSED_STREAM_CACHE];
    size_t closed_next;
    bool stream_open;
    char peer_banner[1024];
    bool connect_started;
    bool connected;
};

struct cadb_stream {
    cadb_t *adb;
    uint32_t local_id;
    uint32_t remote_id;
    uint8_t *read_buf;
    size_t read_cap;
    size_t read_len;
    size_t read_off;
    bool closed;
    /* Partial packet state for cadb_stream_poll_packet(). */
    uint8_t poll_header[CADB_HEADER_SIZE];
    size_t poll_header_len;
    uint32_t poll_command;
    uint32_t poll_arg0;
    uint32_t poll_arg1;
    uint32_t poll_payload_length;
    uint32_t poll_checksum;
    size_t poll_payload_done;
    bool poll_header_done;
};

static uint32_t alloc_stream_id(cadb_t *adb)
{
    uint32_t id = adb->next_stream_id++;
    if (id == 0u) {
        id = adb->next_stream_id++;
    }
    return id;
}

static void remember_closed_stream(cadb_t *adb, uint32_t local_id,
                                   uint32_t remote_id)
{
    size_t idx;

    if (adb == NULL || local_id == 0u || remote_id == 0u) {
        return;
    }
    idx = adb->closed_next++ % CADB_CLOSED_STREAM_CACHE;
    adb->closed_local[idx] = local_id;
    adb->closed_remote[idx] = remote_id;
}

static bool is_stale_close(const cadb_t *adb, const cadb_packet_t *packet)
{
    size_t i;

    if (adb == NULL || packet == NULL || packet->command != CADB_CMD_CLSE) {
        return false;
    }
    for (i = 0; i < CADB_CLOSED_STREAM_CACHE; ++i) {
        if (adb->closed_remote[i] == packet->arg0 &&
            adb->closed_local[i] == packet->arg1) {
            return true;
        }
    }
    return false;
}

static cadb_err_t send_packet(cadb_t *adb, uint32_t cmd, uint32_t arg0,
                              uint32_t arg1, const uint8_t *payload,
                              uint32_t length, uint32_t timeout_ms,
                              const cadb_cancel_t *cancel)
{
    cadb_packet_t packet = {cmd, arg0, arg1, payload, length, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    cadb_err_t err;

    err = cadb_encode_header(&packet, header);
    if (err != CADB_OK) {
        return err;
    }
    err = cadb_net_send_all(adb->config.net, adb->config.socket_handle, header,
                            sizeof(header), timeout_ms, cancel);
    if (err == CADB_OK && length > 0u) {
        err = cadb_net_send_all(adb->config.net, adb->config.socket_handle,
                                payload, length, timeout_ms, cancel);
    }
    return err;
}

static cadb_err_t recv_packet(cadb_t *adb, uint8_t *payload_buf, size_t cap,
                              uint32_t timeout_ms, cadb_packet_t *out_packet,
                              const cadb_cancel_t *cancel)
{
    uint8_t header[CADB_HEADER_SIZE];
    cadb_err_t err;

    err = cadb_net_receive_exact(adb->config.net, adb->config.socket_handle,
                                 header, sizeof(header), timeout_ms, cancel);
    if (err != CADB_OK) {
        return err;
    }

    err = cadb_decode_header(header, out_packet);
    if (err != CADB_OK) {
        return err;
    }
    if (out_packet->payload_length > adb->max_payload ||
        out_packet->payload_length > cap) {
        return CADB_ERR_PROTOCOL;
    }

    if (out_packet->payload_length > 0u) {
        err = cadb_net_receive_exact(adb->config.net, adb->config.socket_handle,
                                     payload_buf, out_packet->payload_length,
                                     timeout_ms, cancel);
        if (err != CADB_OK) {
            return err;
        }
    }

    out_packet->payload = payload_buf;
    return cadb_validate_payload(out_packet, payload_buf,
                                 out_packet->payload_length);
}

cadb_err_t cadb_create(const cadb_config_t *config, cadb_t **out_adb)
{
    cadb_t *adb;

    if (config == NULL || out_adb == NULL || config->net == NULL ||
        config->socket_handle == CADB_INVALID_SOCKET) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_adb = NULL;

    adb = calloc(1, sizeof(*adb));
    if (adb == NULL) {
        return CADB_ERR_NO_MEMORY;
    }

    adb->config = *config;
    if (adb->config.max_payload == 0u ||
        adb->config.max_payload > CADB_MAX_PAYLOAD) {
        adb->config.max_payload = CADB_MAX_PAYLOAD;
    }
    if (adb->config.protocol_version == 0u) {
        adb->config.protocol_version = CADB_PROTOCOL_VERSION;
    }
    if (adb->config.timeout_ms == 0u) {
        adb->config.timeout_ms = CADB_DEFAULT_IO_TIMEOUT_MS;
    }
    adb->max_payload = adb->config.max_payload;
    adb->next_stream_id = 1u;

    *out_adb = adb;
    return CADB_OK;
}

void cadb_destroy(cadb_t *adb)
{
    free(adb);
}

cadb_err_t cadb_connect(cadb_t *adb, const cadb_cancel_t *cancel)
{
    uint8_t *buf;
    cadb_packet_t packet;
    cadb_err_t err;
    unsigned int auth_round = 0;
    bool tls_upgraded = false;
    uint32_t connect_timeout;
    const char *banner;
    size_t banner_len;

    if (adb == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (adb->connect_started) {
        return CADB_ERR_BUSY;
    }
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }

    connect_timeout = adb->config.auth_timeout_ms != 0u
                          ? adb->config.auth_timeout_ms
                          : adb->config.timeout_ms;
    banner = (adb->config.banner != NULL && adb->config.banner[0] != '\0')
                 ? adb->config.banner
                 : CADB_DEFAULT_BANNER;
    banner_len = strlen(banner) + 1u;
    if (banner_len > adb->max_payload) {
        return CADB_ERR_INVALID_ARGUMENT;
    }

    buf = malloc(adb->max_payload);
    if (buf == NULL) {
        return CADB_ERR_NO_MEMORY;
    }

    adb->connect_started = true;
    err = send_packet(adb, CADB_CMD_CNXN, adb->config.protocol_version,
                      adb->max_payload, (const uint8_t *)banner,
                      (uint32_t)banner_len, connect_timeout, cancel);

    while (err == CADB_OK) {
        err = recv_packet(adb, buf, adb->max_payload, connect_timeout, &packet,
                          cancel);
        if (err != CADB_OK) {
            break;
        }

        if (packet.command == CADB_CMD_STLS) {
            if (tls_upgraded || packet.payload_length != 0u ||
                packet.arg0 != CADB_STLS_VERSION || packet.arg1 != 0u) {
                err = CADB_ERR_PROTOCOL;
                break;
            }
            err = send_packet(adb, CADB_CMD_STLS, CADB_STLS_VERSION, 0u, NULL,
                              0u, connect_timeout, cancel);
            if (err == CADB_OK) {
                err = cadb_net_start_tls(adb->config.net,
                                         adb->config.socket_handle,
                                         connect_timeout, cancel);
            }
            if (err != CADB_OK) {
                break;
            }
            tls_upgraded = true;
            continue;
        }

        if (packet.command == CADB_CMD_CNXN) {
            if (packet.arg0 < CADB_PROTOCOL_MIN_VERSION ||
                packet.arg0 > adb->config.protocol_version ||
                packet.arg1 == 0u) {
                err = CADB_ERR_PROTOCOL;
                break;
            }
            if (packet.arg1 < adb->max_payload) {
                adb->max_payload = packet.arg1;
            }
            if (packet.payload_length > 0u) {
                size_t copy_len = packet.payload_length;
                if (copy_len >= sizeof(adb->peer_banner)) {
                    copy_len = sizeof(adb->peer_banner) - 1u;
                }
                memcpy(adb->peer_banner, packet.payload, copy_len);
                adb->peer_banner[copy_len] = '\0';
            } else {
                adb->peer_banner[0] = '\0';
            }
            adb->connected = true;
            break;
        }

        if (packet.command != CADB_CMD_AUTH || packet.arg0 != CADB_AUTH_TOKEN ||
            packet.arg1 != 0u || packet.payload_length != CADB_AUTH_TOKEN_SIZE) {
            err = CADB_ERR_PROTOCOL;
            break;
        }

        if (auth_round >= CADB_MAX_AUTH_ROUNDS) {
            err = CADB_ERR_AUTH;
            break;
        }
        ++auth_round;

        if (auth_round == 1u && adb->config.auth.sign != NULL) {
            uint8_t signature[4096];
            size_t sig_len = 0;

            err = adb->config.auth.sign(adb->config.auth.context,
                                        packet.payload, packet.payload_length,
                                        signature, sizeof(signature), &sig_len);
            if (err != CADB_OK) {
                break;
            }
            if (sig_len == 0u || sig_len > sizeof(signature)) {
                err = CADB_ERR_AUTH;
                break;
            }
            err = send_packet(adb, CADB_CMD_AUTH, CADB_AUTH_SIGNATURE, 0u,
                              signature, (uint32_t)sig_len, connect_timeout,
                              cancel);
        } else if (adb->config.auth.get_public_key != NULL) {
            uint8_t public_key[4096];
            size_t pk_len = 0;

            err = adb->config.auth.get_public_key(
                adb->config.auth.context, public_key, sizeof(public_key) - 1u,
                &pk_len);
            if (err != CADB_OK) {
                break;
            }
            if (pk_len == 0u || pk_len >= sizeof(public_key)) {
                err = CADB_ERR_AUTH;
                break;
            }
            public_key[pk_len++] = '\0';
            err = send_packet(adb, CADB_CMD_AUTH, CADB_AUTH_RSAPUBLICKEY, 0u,
                              public_key, (uint32_t)pk_len, connect_timeout,
                              cancel);
        } else {
            err = CADB_ERR_AUTH;
            break;
        }
    }

    free(buf);
    return err;
}

bool cadb_is_connected(const cadb_t *adb)
{
    return adb != NULL && adb->connected;
}

uint32_t cadb_get_max_payload(const cadb_t *adb)
{
    return adb != NULL ? adb->max_payload : 0u;
}

const char *cadb_get_peer_banner(const cadb_t *adb)
{
    return adb != NULL ? adb->peer_banner : "";
}

cadb_err_t cadb_open_stream(cadb_t *adb, const char *service,
                            const cadb_cancel_t *cancel,
                            cadb_stream_t **out_stream)
{
    cadb_stream_t *stream;
    uint8_t *scratch;
    cadb_packet_t packet;
    size_t service_len;
    cadb_err_t err;

    if (adb == NULL || service == NULL || out_stream == NULL ||
        !adb->connected) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_stream = NULL;
    if (adb->stream_open) {
        return CADB_ERR_BUSY;
    }

    service_len = strlen(service) + 1u;
    if (service_len > adb->max_payload) {
        return CADB_ERR_INVALID_ARGUMENT;
    }

    stream = calloc(1, sizeof(*stream));
    if (stream == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    stream->adb = adb;
    stream->local_id = alloc_stream_id(adb);

    scratch = malloc(adb->max_payload);
    if (scratch == NULL) {
        free(stream);
        return CADB_ERR_NO_MEMORY;
    }

    err = send_packet(adb, CADB_CMD_OPEN, stream->local_id, 0u,
                      (const uint8_t *)service, (uint32_t)service_len,
                      adb->config.timeout_ms, cancel);
    if (err != CADB_OK) {
        free(scratch);
        free(stream);
        return err;
    }

    do {
        err = recv_packet(adb, scratch, adb->max_payload,
                          adb->config.timeout_ms, &packet, cancel);
        if (err != CADB_OK) {
            free(scratch);
            free(stream);
            return err;
        }
    } while (is_stale_close(adb, &packet));

    free(scratch);

    if (packet.command != CADB_CMD_OKAY || packet.arg1 != stream->local_id) {
        free(stream);
        return CADB_ERR_PROTOCOL;
    }

    stream->remote_id = packet.arg0;
    adb->stream_open = true;
    *out_stream = stream;
    return CADB_OK;
}

cadb_err_t cadb_stream_write(cadb_stream_t *stream, const uint8_t *data,
                             size_t length, const cadb_cancel_t *cancel)
{
    uint8_t *ack_buf;
    size_t chunk_limit;
    cadb_err_t err = CADB_OK;

    if (stream == NULL || stream->closed || (data == NULL && length > 0u)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (length == 0u) {
        return CADB_OK;
    }

    chunk_limit = stream->adb->max_payload;
    ack_buf = malloc(chunk_limit);
    if (ack_buf == NULL) {
        return CADB_ERR_NO_MEMORY;
    }

    while (length > 0u) {
        uint32_t part =
            (uint32_t)(length > chunk_limit ? chunk_limit : length);
        cadb_packet_t packet;

        err = send_packet(stream->adb, CADB_CMD_WRTE, stream->local_id,
                          stream->remote_id, data, part,
                          stream->adb->config.timeout_ms, cancel);
        if (err != CADB_OK) {
            break;
        }

        do {
            err = recv_packet(stream->adb, ack_buf, chunk_limit,
                              stream->adb->config.timeout_ms, &packet, cancel);
            if (err != CADB_OK) {
                goto cleanup;
            }
        } while (is_stale_close(stream->adb, &packet));

        if (packet.command != CADB_CMD_OKAY ||
            packet.arg0 != stream->remote_id ||
            packet.arg1 != stream->local_id) {
            err = CADB_ERR_PROTOCOL;
            break;
        }

        data += part;
        length -= part;
    }

cleanup:
    free(ack_buf);
    return err;
}

cadb_err_t cadb_stream_read(cadb_stream_t *stream, uint8_t *buffer,
                            size_t capacity, size_t *out_read,
                            const cadb_cancel_t *cancel)
{
    cadb_packet_t packet;
    cadb_err_t err;

    if (stream == NULL || stream->closed ||
        (buffer == NULL && capacity > 0u) || out_read == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_read = 0;
    if (capacity == 0u) {
        return CADB_OK;
    }

    if (stream->read_off < stream->read_len) {
        size_t avail = stream->read_len - stream->read_off;
        size_t copy = avail < capacity ? avail : capacity;
        if (copy > 0u) {
            memcpy(buffer, stream->read_buf + stream->read_off, copy);
            stream->read_off += copy;
        }
        *out_read = copy;
        return CADB_OK;
    }

    if (stream->read_buf == NULL) {
        stream->read_cap = stream->adb->max_payload;
        stream->read_buf = malloc(stream->read_cap);
        if (stream->read_buf == NULL) {
            stream->read_cap = 0;
            return CADB_ERR_NO_MEMORY;
        }
    }

    for (;;) {
        do {
            err = recv_packet(stream->adb, stream->read_buf, stream->read_cap,
                              stream->adb->config.timeout_ms, &packet, cancel);
            if (err != CADB_OK) {
                return err;
            }
        } while (is_stale_close(stream->adb, &packet));

        if (packet.command == CADB_CMD_CLSE &&
            packet.arg0 == stream->remote_id &&
            packet.arg1 == stream->local_id) {
            remember_closed_stream(stream->adb, stream->local_id,
                                   stream->remote_id);
            stream->closed = true;
            return CADB_OK;
        }

        if (packet.command != CADB_CMD_WRTE ||
            packet.arg0 != stream->remote_id ||
            packet.arg1 != stream->local_id) {
            return CADB_ERR_PROTOCOL;
        }

        err = send_packet(stream->adb, CADB_CMD_OKAY, stream->local_id,
                          stream->remote_id, NULL, 0u,
                          stream->adb->config.timeout_ms, cancel);
        if (err != CADB_OK) {
            return err;
        }

        if (packet.payload_length > 0u) {
            break;
        }
    }

    stream->read_len = packet.payload_length;
    stream->read_off = 0;

    if (stream->read_len > 0u && capacity > 0u) {
        size_t copy = stream->read_len < capacity ? stream->read_len : capacity;
        memcpy(buffer, stream->read_buf, copy);
        stream->read_off = copy;
        *out_read = copy;
    }

    return CADB_OK;
}

void cadb_stream_close(cadb_stream_t *stream)
{
    if (stream == NULL) {
        return;
    }
    if (!stream->closed) {
        (void)send_packet(stream->adb, CADB_CMD_CLSE, stream->local_id,
                          stream->remote_id, NULL, 0u,
                          stream->adb->config.timeout_ms, NULL);
        remember_closed_stream(stream->adb, stream->local_id,
                               stream->remote_id);
        stream->closed = true;
    }
    stream->adb->stream_open = false;
    free(stream->read_buf);
    free(stream);
}


uint32_t cadb_stream_max_payload(const cadb_stream_t *stream)
{
    return stream != NULL ? stream->adb->max_payload : 0u;
}

cadb_err_t cadb_stream_write_packet(cadb_stream_t *stream,
                                    const uint8_t *data, size_t length,
                                    const cadb_cancel_t *cancel)
{
    if (stream == NULL || stream->closed ||
        (data == NULL && length > 0u) ||
        length > stream->adb->max_payload) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    return send_packet(stream->adb, CADB_CMD_WRTE, stream->local_id,
                       stream->remote_id, data, (uint32_t)length,
                       stream->adb->config.timeout_ms, cancel);
}

cadb_err_t cadb_stream_send_okay(cadb_stream_t *stream,
                                 const cadb_cancel_t *cancel)
{
    if (stream == NULL || stream->closed) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    return send_packet(stream->adb, CADB_CMD_OKAY, stream->local_id,
                       stream->remote_id, NULL, 0u,
                       stream->adb->config.timeout_ms, cancel);
}

cadb_err_t cadb_stream_poll_packet(cadb_stream_t *stream, uint32_t timeout_ms,
                                   const cadb_cancel_t *cancel,
                                   uint32_t *out_command, uint8_t *buffer,
                                   size_t capacity, size_t *out_length)
{
    cadb_t *adb;

    if (stream == NULL || out_command == NULL || out_length == NULL ||
        (buffer == NULL && capacity > 0u)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_command = 0u;
    *out_length = 0;
    if (stream->closed) {
        *out_command = CADB_CMD_CLSE;
        return CADB_OK;
    }
    adb = stream->adb;
    if (capacity < adb->max_payload) {
        return CADB_ERR_INVALID_ARGUMENT;
    }

    for (;;) {
        cadb_err_t err;

        if (!stream->poll_header_done) {
            while (stream->poll_header_len < CADB_HEADER_SIZE) {
                size_t got = 0;
                err = cadb_net_receive_some(
                    adb->config.net, adb->config.socket_handle,
                    stream->poll_header + stream->poll_header_len,
                    CADB_HEADER_SIZE - stream->poll_header_len, timeout_ms,
                    cancel, &got);
                if (err != CADB_OK) {
                    return err;
                }
                if (got == 0u) {
                    return CADB_ERR_IO;
                }
                stream->poll_header_len += got;
            }
            {
                cadb_packet_t packet;
                err = cadb_decode_header(stream->poll_header, &packet);
                if (err != CADB_OK) {
                    return err;
                }
                if (packet.payload_length > adb->max_payload) {
                    return CADB_ERR_PROTOCOL;
                }
                stream->poll_command = packet.command;
                stream->poll_arg0 = packet.arg0;
                stream->poll_arg1 = packet.arg1;
                stream->poll_payload_length = packet.payload_length;
                stream->poll_checksum = packet.checksum;
                stream->poll_payload_done = 0;
                stream->poll_header_done = true;
            }
        }

        while (stream->poll_payload_done < stream->poll_payload_length) {
            size_t got = 0;
            err = cadb_net_receive_some(
                adb->config.net, adb->config.socket_handle,
                buffer + stream->poll_payload_done,
                stream->poll_payload_length - stream->poll_payload_done,
                timeout_ms, cancel, &got);
            if (err != CADB_OK) {
                /* Partial payload stays in the caller buffer; the next
                 * poll must pass the same buffer to resume. */
                return err;
            }
            if (got == 0u) {
                return CADB_ERR_IO;
            }
            stream->poll_payload_done += got;
        }

        {
            cadb_packet_t packet = {stream->poll_command, stream->poll_arg0,
                                    stream->poll_arg1, buffer,
                                    stream->poll_payload_length,
                                    stream->poll_checksum};
            uint32_t command = stream->poll_command;
            uint32_t arg0 = stream->poll_arg0;
            uint32_t arg1 = stream->poll_arg1;
            uint32_t length = stream->poll_payload_length;

            stream->poll_header_len = 0;
            stream->poll_header_done = false;
            stream->poll_payload_done = 0;
            stream->poll_payload_length = 0;

            err = cadb_validate_payload(&packet, buffer, length);
            if (err != CADB_OK) {
                return err;
            }
            if (command == CADB_CMD_CLSE &&
                is_stale_close(adb,
                               &(cadb_packet_t){command, arg0, arg1, NULL,
                                                0u, 0u})) {
                continue;
            }
            if (arg0 != stream->remote_id || arg1 != stream->local_id) {
                return CADB_ERR_PROTOCOL;
            }
            if (command == CADB_CMD_CLSE) {
                remember_closed_stream(adb, stream->local_id,
                                       stream->remote_id);
                stream->closed = true;
            } else if (command != CADB_CMD_WRTE &&
                       command != CADB_CMD_OKAY) {
                return CADB_ERR_PROTOCOL;
            }
            *out_command = command;
            *out_length = length;
            return CADB_OK;
        }
    }
}

cadb_err_t cadb_exec(cadb_t *adb, const char *service, uint8_t *response,
                     size_t capacity, size_t *out_length,
                     const cadb_cancel_t *cancel)
{
    cadb_stream_t *stream = NULL;
    uint8_t *scratch = NULL;
    size_t used = 0;
    cadb_err_t err;

    if (adb == NULL || service == NULL || (response == NULL && capacity > 0u)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (out_length != NULL) {
        *out_length = 0;
    }

    scratch = malloc(adb->max_payload);
    if (scratch == NULL) {
        return CADB_ERR_NO_MEMORY;
    }

    err = cadb_open_stream(adb, service, cancel, &stream);
    if (err != CADB_OK) {
        free(scratch);
        return err;
    }

    for (;;) {
        size_t got = 0;

        err = cadb_stream_read(stream, scratch, adb->max_payload, &got, cancel);
        if (err != CADB_OK || got == 0u) {
            break;
        }
        if (response != NULL && used < capacity) {
            size_t remaining = capacity - used;
            size_t copy = got < remaining ? got : remaining;
            if (copy > 0u) {
                memcpy(response + used, scratch, copy);
            }
            used += copy;
        }
    }

    cadb_stream_close(stream);
    free(scratch);

    if (out_length != NULL) {
        *out_length = used;
    }
    return err;
}

/* Incremental shell v2 record parser: records may split at any byte. */
typedef struct cadb_shell_v2_parser {
    uint8_t header[5];
    size_t header_len;
    uint8_t id;
    uint32_t payload_len;
    uint32_t payload_done;
    uint8_t exit_code;
} cadb_shell_v2_parser_t;

static uint64_t add_saturating_u64(uint64_t value, size_t increment)
{
    uint64_t amount = (uint64_t)increment;
    return value > UINT64_MAX - amount ? UINT64_MAX : value + amount;
}

static cadb_err_t shell_v2_feed(cadb_shell_v2_parser_t *parser,
                                const uint8_t *data, size_t length,
                                uint8_t *stdout_buf, size_t stdout_capacity,
                                size_t *stdout_used, uint8_t *stderr_buf,
                                size_t stderr_capacity, size_t *stderr_used,
                                int *exit_code, bool *exit_seen,
                                uint64_t *stdout_total,
                                uint64_t *stderr_total)
{
    size_t off = 0;

    while (off < length) {
        size_t take;
        size_t copy;
        size_t room;

        if (parser->header_len < sizeof(parser->header)) {
            size_t need = sizeof(parser->header) - parser->header_len;

            take = length - off < need ? length - off : need;
            memcpy(parser->header + parser->header_len, data + off, take);
            parser->header_len += take;
            off += take;
            if (parser->header_len < sizeof(parser->header)) {
                return CADB_OK;
            }
            parser->id = parser->header[0];
            parser->payload_len = cadb_load_le32(parser->header + 1);
            parser->payload_done = 0;
            if (parser->id != CADB_SHELL_V2_STDOUT &&
                parser->id != CADB_SHELL_V2_STDERR &&
                parser->id != CADB_SHELL_V2_EXIT) {
                return CADB_ERR_PROTOCOL;
            }
            if (parser->id == CADB_SHELL_V2_EXIT &&
                parser->payload_len != 1u) {
                return CADB_ERR_PROTOCOL;
            }
        }

        take = length - off;
        if (take > (size_t)(parser->payload_len - parser->payload_done)) {
            take = (size_t)(parser->payload_len - parser->payload_done);
        }
        if (parser->id == CADB_SHELL_V2_STDOUT) {
            *stdout_total = add_saturating_u64(*stdout_total, take);
            if (stdout_buf != NULL && *stdout_used < stdout_capacity) {
                room = stdout_capacity - *stdout_used;
                copy = take < room ? take : room;
                memcpy(stdout_buf + *stdout_used, data + off, copy);
                *stdout_used += copy;
            }
        } else if (parser->id == CADB_SHELL_V2_STDERR) {
            *stderr_total = add_saturating_u64(*stderr_total, take);
            if (stderr_buf != NULL && *stderr_used < stderr_capacity) {
                room = stderr_capacity - *stderr_used;
                copy = take < room ? take : room;
                memcpy(stderr_buf + *stderr_used, data + off, copy);
                *stderr_used += copy;
            }
        } else {
            parser->exit_code = data[off];
        }
        parser->payload_done += (uint32_t)take;
        off += take;

        if (parser->payload_done == parser->payload_len) {
            if (parser->id == CADB_SHELL_V2_EXIT && !*exit_seen) {
                *exit_code = (int)parser->exit_code;
                *exit_seen = true;
            }
            parser->header_len = 0;
        }
    }
    return CADB_OK;
}

cadb_err_t cadb_exec_shell_v2(cadb_t *adb, const char *command,
                              uint8_t *stdout_buf, size_t stdout_capacity,
                              uint8_t *stderr_buf, size_t stderr_capacity,
                              cadb_shell_v2_result_t *out_result,
                              const cadb_cancel_t *cancel)
{
    cadb_stream_t *stream = NULL;
    uint8_t *scratch = NULL;
    char *service = NULL;
    size_t service_len;
    cadb_shell_v2_parser_t parser;
    cadb_err_t err;
    int exit_code = -1;
    bool exit_seen = false;
    size_t stdout_used = 0;
    size_t stderr_used = 0;
    uint64_t stdout_total = 0u;
    uint64_t stderr_total = 0u;

    if (adb == NULL || command == NULL ||
        (stdout_buf == NULL && stdout_capacity > 0u) ||
        (stderr_buf == NULL && stderr_capacity > 0u)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (out_result != NULL) {
        out_result->exit_code = -1;
        out_result->stdout_length = 0;
        out_result->stderr_length = 0;
        out_result->stdout_total_bytes = 0u;
        out_result->stderr_total_bytes = 0u;
        out_result->stdout_truncated = false;
        out_result->stderr_truncated = false;
    }

    service_len = strlen("shell,v2:") + strlen(command) + 1u;
    service = malloc(service_len);
    scratch = malloc(adb->max_payload);
    if (service == NULL || scratch == NULL) {
        free(service);
        free(scratch);
        return CADB_ERR_NO_MEMORY;
    }
    (void)snprintf(service, service_len, "shell,v2:%s", command);
    memset(&parser, 0, sizeof(parser));

    err = cadb_open_stream(adb, service, cancel, &stream);
    free(service);
    if (err != CADB_OK) {
        free(scratch);
        return err;
    }

    for (;;) {
        size_t got = 0;

        err = cadb_stream_read(stream, scratch, adb->max_payload, &got, cancel);
        if (err != CADB_OK || got == 0u) {
            break;
        }
        err = shell_v2_feed(&parser, scratch, got, stdout_buf, stdout_capacity,
                            &stdout_used, stderr_buf, stderr_capacity,
                            &stderr_used, &exit_code, &exit_seen,
                            &stdout_total, &stderr_total);
        if (err != CADB_OK) {
            break;
        }
    }

    if (err == CADB_OK &&
        (parser.header_len != 0u ||
         parser.payload_done != parser.payload_len)) {
        err = CADB_ERR_PROTOCOL;
    }

    cadb_stream_close(stream);
    free(scratch);

    if (out_result != NULL) {
        out_result->exit_code = exit_code;
        out_result->stdout_length = stdout_used;
        out_result->stderr_length = stderr_used;
        out_result->stdout_total_bytes = stdout_total;
        out_result->stderr_total_bytes = stderr_total;
        out_result->stdout_truncated =
            stdout_total > (uint64_t)stdout_used;
        out_result->stderr_truncated =
            stderr_total > (uint64_t)stderr_used;
    }
    return err;
}

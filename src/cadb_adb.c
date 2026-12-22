/* SPDX-License-Identifier: MIT */
#include "cadb/adb.h"
#include "cadb_internal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CADB_CLOSED_STREAM_CACHE 16u
#define CADB_DEFAULT_BANNER "host::features=shell_v2,cmd"
#define CADB_DEFAULT_IO_TIMEOUT_MS 10000u
#define CADB_MAX_STREAMS 64u
#define CADB_STREAM_QUEUE_MAX 128u

typedef struct cadb_inbound {
    struct cadb_inbound *next;
    uint32_t command;
    uint32_t length;
    size_t offset;
    bool ack_sent;
    uint8_t payload[1];
} cadb_inbound_t;

typedef enum cadb_open_state {
    CADB_OPEN_PENDING = 0,
    CADB_OPEN_READY = 1,
    CADB_OPEN_REJECTED = 2
} cadb_open_state_t;

struct cadb_stream {
    cadb_t *adb;
    struct cadb_stream *next;
    uint32_t local_id;
    uint32_t remote_id;
    cadb_open_state_t open_state;
    cadb_inbound_t *queue_head;
    cadb_inbound_t *queue_tail;
    size_t queue_count;
    bool remote_closed;
    bool eof;
    bool closed;
    atomic_bool in_use;
};

struct cadb_session {
    cadb_config_t config;
    uint32_t next_stream_id;
    uint32_t max_payload;
    uint32_t closed_local[CADB_CLOSED_STREAM_CACHE];
    uint32_t closed_remote[CADB_CLOSED_STREAM_CACHE];
    size_t closed_next;
    cadb_stream_t *streams;
    size_t stream_count;
    cadb_err_t session_error;
    char peer_banner[1024];
    atomic_bool connect_started;
    bool connected;
    /* Short-held lock for the stream list, queues, and session state. */
    atomic_bool lock;
    /* Serializes whole packets on the wire. */
    atomic_bool send_lock;
    /* Serializes packet assembly; held across one receive wait so a
     * packet is never split between two pumping threads. Partial
     * packet state below survives timeout/cancellation returns. */
    atomic_bool recv_lock;
    uint8_t rx_header[CADB_HEADER_SIZE];
    size_t rx_header_len;
    bool rx_header_done;
    uint32_t rx_command;
    uint32_t rx_arg0;
    uint32_t rx_arg1;
    uint32_t rx_payload_length;
    uint32_t rx_checksum;
    size_t rx_payload_done;
    uint8_t *rx_payload;
};

static void spin_lock(atomic_bool *lock)
{
    while (atomic_exchange_explicit(lock, true, memory_order_acquire)) {
        /* Contended sections are short except recv_lock, whose holder
         * is pumping packets for every stream, including this one. */
    }
}

static bool spin_try_lock(atomic_bool *lock)
{
    return !atomic_exchange_explicit(lock, true, memory_order_acquire);
}

static void spin_unlock(atomic_bool *lock)
{
    atomic_store_explicit(lock, false, memory_order_release);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
#if defined(_WIN32)
    if (timespec_get(&ts, TIME_UTC) == 0) {
        return 0u;
    }
#else
    /* clock_gettime is available on Android API < 29, where bionic does
     * not declare the C11 timespec_get. */
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0u;
    }
#endif
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t deadline_from_now(uint32_t timeout_ms)
{
    return now_ms() + (uint64_t)timeout_ms;
}

/* Returns false when the deadline has passed. */
static bool deadline_remaining(uint64_t deadline, uint32_t *out_remaining)
{
    uint64_t now = now_ms();
    if (now >= deadline) {
        *out_remaining = 0u;
        return false;
    }
    *out_remaining = (uint32_t)(deadline - now);
    return true;
}

static uint32_t alloc_stream_id(cadb_t *adb)
{
    uint32_t id = adb->next_stream_id++;
    if (id == 0u) {
        id = adb->next_stream_id++;
    }
    return id;
}

/* Caller holds adb->lock. */
static void remember_closed_stream(cadb_t *adb, uint32_t local_id,
                                   uint32_t remote_id)
{
    size_t idx;

    if (local_id == 0u || remote_id == 0u) {
        return;
    }
    idx = adb->closed_next++ % CADB_CLOSED_STREAM_CACHE;
    adb->closed_local[idx] = local_id;
    adb->closed_remote[idx] = remote_id;
}

/* Caller holds adb->lock. */
static bool is_stale_close(const cadb_t *adb, uint32_t arg0, uint32_t arg1)
{
    size_t i;

    for (i = 0; i < CADB_CLOSED_STREAM_CACHE; ++i) {
        if (adb->closed_remote[i] == arg0 &&
            adb->closed_local[i] == arg1) {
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
    spin_lock(&adb->send_lock);
    err = cadb_net_send_all(adb->config.net, adb->config.socket_handle, header,
                            sizeof(header), timeout_ms, cancel);
    if (err == CADB_OK && length > 0u) {
        err = cadb_net_send_all(adb->config.net, adb->config.socket_handle,
                                payload, length, timeout_ms, cancel);
    }
    spin_unlock(&adb->send_lock);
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

static void free_queue(cadb_stream_t *stream)
{
    cadb_inbound_t *node = stream->queue_head;
    while (node != NULL) {
        cadb_inbound_t *next = node->next;
        free(node);
        node = next;
    }
    stream->queue_head = NULL;
    stream->queue_tail = NULL;
    stream->queue_count = 0u;
}

/* Caller holds adb->lock. */
static cadb_stream_t *find_stream(cadb_t *adb, uint32_t local_id)
{
    cadb_stream_t *stream;
    for (stream = adb->streams; stream != NULL; stream = stream->next) {
        if (stream->local_id == local_id) {
            return stream;
        }
    }
    return NULL;
}

/* Caller holds adb->lock. */
static void unlink_stream(cadb_t *adb, cadb_stream_t *stream)
{
    cadb_stream_t **link = &adb->streams;
    while (*link != NULL) {
        if (*link == stream) {
            *link = stream->next;
            stream->next = NULL;
            if (adb->stream_count > 0u) {
                adb->stream_count--;
            }
            return;
        }
        link = &(*link)->next;
    }
}

/* Caller holds adb->lock. Records a sticky session error. */
static cadb_err_t session_fail(cadb_t *adb, cadb_err_t err)
{
    if (adb->session_error == CADB_OK) {
        adb->session_error = err;
    }
    return adb->session_error;
}

/**
 * Dispatches one assembled packet to its stream queue.
 * Returns CADB_OK, or a sticky session error. When the packet belongs
 * to no live stream and protocol requires a CLSE reply, the reply ids
 * are returned through out_reply_local/out_reply_remote (nonzero).
 */
static cadb_err_t dispatch_packet(cadb_t *adb, uint32_t command, uint32_t arg0,
                                  uint32_t arg1, const uint8_t *payload,
                                  uint32_t length, uint32_t *out_reply_local,
                                  uint32_t *out_reply_remote)
{
    cadb_stream_t *stream;
    cadb_inbound_t *node;
    cadb_err_t err = CADB_OK;

    *out_reply_local = 0u;
    *out_reply_remote = 0u;

    spin_lock(&adb->lock);
    if (command == CADB_CMD_CLSE && is_stale_close(adb, arg0, arg1)) {
        spin_unlock(&adb->lock);
        return CADB_OK;
    }
    if (command == CADB_CMD_OPEN) {
        /* Peer-initiated streams are not supported; refuse them. */
        *out_reply_local = 0u;
        *out_reply_remote = arg0;
        spin_unlock(&adb->lock);
        return CADB_OK;
    }
    if (command != CADB_CMD_OKAY && command != CADB_CMD_WRTE &&
        command != CADB_CMD_CLSE) {
        err = session_fail(adb, CADB_ERR_PROTOCOL);
        spin_unlock(&adb->lock);
        return err;
    }

    stream = find_stream(adb, arg1);
    if (stream == NULL) {
        if (command == CADB_CMD_WRTE) {
            *out_reply_local = arg1;
            *out_reply_remote = arg0;
        }
        spin_unlock(&adb->lock);
        return CADB_OK;
    }
    if (stream->remote_id != 0u && arg0 != stream->remote_id &&
        !(command == CADB_CMD_CLSE && arg0 == 0u)) {
        err = session_fail(adb, CADB_ERR_PROTOCOL);
        spin_unlock(&adb->lock);
        return err;
    }
    if (stream->remote_id == 0u && arg0 != 0u) {
        stream->remote_id = arg0;
    }

    if (command == CADB_CMD_OKAY &&
        stream->open_state == CADB_OPEN_PENDING) {
        stream->open_state = CADB_OPEN_READY;
        spin_unlock(&adb->lock);
        return CADB_OK;
    }
    if (command == CADB_CMD_CLSE &&
        stream->open_state == CADB_OPEN_PENDING) {
        stream->open_state = CADB_OPEN_REJECTED;
        stream->remote_closed = true;
        spin_unlock(&adb->lock);
        return CADB_OK;
    }
    if (command == CADB_CMD_CLSE) {
        stream->remote_closed = true;
    }
    if (stream->queue_count >= CADB_STREAM_QUEUE_MAX) {
        err = session_fail(adb, CADB_ERR_PROTOCOL);
        spin_unlock(&adb->lock);
        return err;
    }

    node = malloc(sizeof(*node) + (length > 0u ? length : 1u));
    if (node == NULL) {
        err = session_fail(adb, CADB_ERR_NO_MEMORY);
        spin_unlock(&adb->lock);
        return err;
    }
    node->next = NULL;
    node->command = command;
    node->length = length;
    node->offset = 0u;
    node->ack_sent = false;
    if (length > 0u) {
        memcpy(node->payload, payload, length);
    }
    if (stream->queue_tail != NULL) {
        stream->queue_tail->next = node;
    } else {
        stream->queue_head = node;
    }
    stream->queue_tail = node;
    stream->queue_count++;
    spin_unlock(&adb->lock);
    return CADB_OK;
}

/**
 * Receives and dispatches at most one packet. Returns CADB_ERR_BUSY
 * when another thread is already pumping (it dispatches packets for
 * every stream, so callers just re-check their own queue),
 * CADB_ERR_TIMEOUT when no packet completed within timeout_ms
 * (partial packet state is preserved for the next pump), or a sticky
 * session error.
 */
static cadb_err_t pump_one(cadb_t *adb, uint32_t timeout_ms,
                           const cadb_cancel_t *cancel)
{
    uint64_t deadline = deadline_from_now(timeout_ms);
    uint32_t reply_local = 0u;
    uint32_t reply_remote = 0u;
    cadb_err_t err = CADB_OK;

    if (!spin_try_lock(&adb->recv_lock)) {
        return CADB_ERR_BUSY;
    }

    if (adb->rx_payload == NULL) {
        adb->rx_payload = malloc(adb->config.max_payload);
        if (adb->rx_payload == NULL) {
            spin_lock(&adb->lock);
            err = session_fail(adb, CADB_ERR_NO_MEMORY);
            spin_unlock(&adb->lock);
            spin_unlock(&adb->recv_lock);
            return err;
        }
    }

    while (err == CADB_OK) {
        uint32_t remaining = 0u;
        size_t got = 0u;

        if (!deadline_remaining(deadline, &remaining)) {
            err = CADB_ERR_TIMEOUT;
            break;
        }
        if (!adb->rx_header_done) {
            err = cadb_net_receive_some(
                adb->config.net, adb->config.socket_handle,
                adb->rx_header + adb->rx_header_len,
                CADB_HEADER_SIZE - adb->rx_header_len, remaining, cancel,
                &got);
            if (err != CADB_OK) {
                break;
            }
            if (got == 0u) {
                err = CADB_ERR_IO;
                break;
            }
            adb->rx_header_len += got;
            if (adb->rx_header_len < CADB_HEADER_SIZE) {
                continue;
            }
            {
                cadb_packet_t packet;
                err = cadb_decode_header(adb->rx_header, &packet);
                if (err != CADB_OK) {
                    err = CADB_ERR_PROTOCOL;
                    break;
                }
                if (packet.payload_length > adb->max_payload) {
                    err = CADB_ERR_PROTOCOL;
                    break;
                }
                adb->rx_command = packet.command;
                adb->rx_arg0 = packet.arg0;
                adb->rx_arg1 = packet.arg1;
                adb->rx_payload_length = packet.payload_length;
                adb->rx_checksum = packet.checksum;
                adb->rx_payload_done = 0u;
                adb->rx_header_done = true;
            }
        }
        if (adb->rx_payload_done < adb->rx_payload_length) {
            if (!deadline_remaining(deadline, &remaining)) {
                err = CADB_ERR_TIMEOUT;
                break;
            }
            err = cadb_net_receive_some(
                adb->config.net, adb->config.socket_handle,
                adb->rx_payload + adb->rx_payload_done,
                adb->rx_payload_length - adb->rx_payload_done, remaining,
                cancel, &got);
            if (err != CADB_OK) {
                break;
            }
            if (got == 0u) {
                err = CADB_ERR_IO;
                break;
            }
            adb->rx_payload_done += got;
            continue;
        }
        break;
    }

    if (err == CADB_OK) {
        cadb_packet_t packet = {adb->rx_command, adb->rx_arg0, adb->rx_arg1,
                                adb->rx_payload, adb->rx_payload_length,
                                adb->rx_checksum};
        err = cadb_validate_payload(&packet, adb->rx_payload,
                                    adb->rx_payload_length);
        if (err != CADB_OK) {
            err = CADB_ERR_PROTOCOL;
        } else {
            err = dispatch_packet(adb, adb->rx_command, adb->rx_arg0,
                                  adb->rx_arg1, adb->rx_payload,
                                  adb->rx_payload_length, &reply_local,
                                  &reply_remote);
        }
        adb->rx_header_len = 0u;
        adb->rx_header_done = false;
        adb->rx_payload_done = 0u;
        adb->rx_payload_length = 0u;
    }

    if (err != CADB_OK && err != CADB_ERR_TIMEOUT &&
        err != CADB_ERR_CANCELLED) {
        bool at_boundary = adb->rx_header_len == 0u && !adb->rx_header_done;
        if (!(err == CADB_ERR_IO && at_boundary)) {
            /* Mid-packet or protocol failures desynchronize the
             * session; an I/O error at a packet boundary does not. */
            spin_lock(&adb->lock);
            err = session_fail(adb, err);
            spin_unlock(&adb->lock);
        }
        adb->rx_header_len = 0u;
        adb->rx_header_done = false;
        adb->rx_payload_done = 0u;
        adb->rx_payload_length = 0u;
    }
    spin_unlock(&adb->recv_lock);

    if (err == CADB_OK && reply_remote != 0u) {
        (void)send_packet(adb, CADB_CMD_CLSE, reply_local, reply_remote,
                          NULL, 0u, adb->config.timeout_ms, NULL);
    }
    return err;
}

/**
 * Pumps until the caller's condition check (done under adb->lock by
 * the caller between pumps) can succeed, the deadline passes, or an
 * error occurs. Callers loop: check condition, then wait_step().
 * Returns CADB_OK when a packet was dispatched or another thread is
 * pumping, CADB_ERR_TIMEOUT at the deadline, or a session error.
 */
static cadb_err_t wait_step(cadb_t *adb, uint64_t deadline,
                            const cadb_cancel_t *cancel)
{
    uint32_t remaining = 0u;
    cadb_err_t err;

    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }
    if (!deadline_remaining(deadline, &remaining)) {
        return CADB_ERR_TIMEOUT;
    }
    err = pump_one(adb, remaining, cancel);
    if (err == CADB_ERR_BUSY) {
        return CADB_OK;
    }
    /* The transport contract is that CADB_ERR_TIMEOUT means it waited
     * the full interval without consuming bytes, so it ends the wait
     * even if the local clock disagrees slightly. */
    (void)remaining;
    return err;
}

static bool stream_claim(cadb_stream_t *stream)
{
    return !atomic_exchange_explicit(&stream->in_use, true,
                                     memory_order_acquire);
}

static void stream_release(cadb_stream_t *stream)
{
    atomic_store_explicit(&stream->in_use, false, memory_order_release);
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
    atomic_init(&adb->connect_started, false);
    atomic_init(&adb->lock, false);
    atomic_init(&adb->send_lock, false);
    atomic_init(&adb->recv_lock, false);

    *out_adb = adb;
    return CADB_OK;
}

void cadb_destroy(cadb_t *adb)
{
    cadb_stream_t *stream;

    if (adb == NULL) {
        return;
    }
    /* Streams should be closed first; free any leftovers so a missed
     * close does not leak. No operation may be in flight. */
    stream = adb->streams;
    while (stream != NULL) {
        cadb_stream_t *next = stream->next;
        free_queue(stream);
        free(stream);
        stream = next;
    }
    free(adb->rx_payload);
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
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }
    if (atomic_exchange_explicit(&adb->connect_started, true,
                                 memory_order_acquire)) {
        return CADB_ERR_BUSY;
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
            spin_lock(&adb->lock);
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
            spin_unlock(&adb->lock);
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
    bool connected;
    if (adb == NULL) {
        return false;
    }
    spin_lock((atomic_bool *)&adb->lock);
    connected = adb->connected;
    spin_unlock((atomic_bool *)&adb->lock);
    return connected;
}

uint32_t cadb_get_max_payload(const cadb_t *adb)
{
    uint32_t max_payload;
    if (adb == NULL) {
        return 0u;
    }
    spin_lock((atomic_bool *)&adb->lock);
    max_payload = adb->max_payload;
    spin_unlock((atomic_bool *)&adb->lock);
    return max_payload;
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
    size_t service_len;
    uint64_t deadline;
    cadb_err_t err;

    if (adb == NULL || service == NULL || out_stream == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_stream = NULL;
    service_len = strlen(service) + 1u;

    stream = calloc(1, sizeof(*stream));
    if (stream == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    stream->adb = adb;
    stream->open_state = CADB_OPEN_PENDING;
    atomic_init(&stream->in_use, false);

    spin_lock(&adb->lock);
    if (!adb->connected) {
        spin_unlock(&adb->lock);
        free(stream);
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (service_len > adb->max_payload) {
        spin_unlock(&adb->lock);
        free(stream);
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (adb->session_error != CADB_OK) {
        err = adb->session_error;
        spin_unlock(&adb->lock);
        free(stream);
        return err;
    }
    if (adb->stream_count >= CADB_MAX_STREAMS) {
        spin_unlock(&adb->lock);
        free(stream);
        return CADB_ERR_BUSY;
    }
    stream->local_id = alloc_stream_id(adb);
    stream->next = adb->streams;
    adb->streams = stream;
    adb->stream_count++;
    spin_unlock(&adb->lock);

    err = send_packet(adb, CADB_CMD_OPEN, stream->local_id, 0u,
                      (const uint8_t *)service, (uint32_t)service_len,
                      adb->config.timeout_ms, cancel);
    if (err == CADB_OK) {
        bool timeout_rechecked = false;
        deadline = deadline_from_now(adb->config.timeout_ms);
        for (;;) {
            spin_lock(&adb->lock);
            if (stream->open_state == CADB_OPEN_READY) {
                spin_unlock(&adb->lock);
                *out_stream = stream;
                return CADB_OK;
            }
            if (stream->open_state == CADB_OPEN_REJECTED) {
                err = CADB_ERR_PROTOCOL;
                spin_unlock(&adb->lock);
                break;
            }
            if (adb->session_error != CADB_OK) {
                err = adb->session_error;
                spin_unlock(&adb->lock);
                break;
            }
            spin_unlock(&adb->lock);
            err = wait_step(adb, deadline, cancel);
            if (err == CADB_ERR_TIMEOUT && !timeout_rechecked) {
                timeout_rechecked = true;
                err = CADB_OK;
                continue;
            }
            if (err != CADB_OK) {
                break;
            }
        }
    }

    /* Failure: unregister so a late OKAY/WRTE is treated as unknown
     * (WRTE gets a CLSE reply from the dispatcher). */
    spin_lock(&adb->lock);
    unlink_stream(adb, stream);
    remember_closed_stream(adb, stream->local_id, stream->remote_id);
    spin_unlock(&adb->lock);
    free_queue(stream);
    free(stream);
    return err;
}

/* Caller holds adb->lock. Removes and frees the first queued OKAY, or
 * reports a CLSE queued before any OKAY. */
static cadb_err_t consume_write_ack(cadb_stream_t *stream, bool *out_done)
{
    cadb_inbound_t **link = &stream->queue_head;
    cadb_inbound_t *prev = NULL;
    *out_done = false;
    while (*link != NULL) {
        cadb_inbound_t *node = *link;
        if (node->command == CADB_CMD_OKAY) {
            *link = node->next;
            if (stream->queue_tail == node) {
                stream->queue_tail = prev;
            }
            stream->queue_count--;
            free(node);
            *out_done = true;
            return CADB_OK;
        }
        if (node->command == CADB_CMD_CLSE) {
            return CADB_ERR_PROTOCOL;
        }
        prev = node;
        link = &node->next;
    }
    if (stream->remote_closed) {
        return CADB_ERR_PROTOCOL;
    }
    return CADB_OK;
}

cadb_err_t cadb_stream_write(cadb_stream_t *stream, const uint8_t *data,
                             size_t length, const cadb_cancel_t *cancel)
{
    cadb_t *adb;
    size_t chunk_limit;
    cadb_err_t err = CADB_OK;

    if (stream == NULL || stream->closed || (data == NULL && length > 0u)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (length == 0u) {
        return CADB_OK;
    }
    if (!stream_claim(stream)) {
        return CADB_ERR_BUSY;
    }
    adb = stream->adb;
    spin_lock(&adb->lock);
    chunk_limit = adb->max_payload;
    spin_unlock(&adb->lock);

    while (length > 0u) {
        uint32_t part =
            (uint32_t)(length > chunk_limit ? chunk_limit : length);
        uint64_t deadline;

        err = send_packet(adb, CADB_CMD_WRTE, stream->local_id,
                          stream->remote_id, data, part,
                          adb->config.timeout_ms, cancel);
        if (err != CADB_OK) {
            break;
        }
        deadline = deadline_from_now(adb->config.timeout_ms);
        {
            bool timeout_rechecked = false;
        for (;;) {
            bool done = false;
            spin_lock(&adb->lock);
            err = consume_write_ack(stream, &done);
            if (err == CADB_OK && !done &&
                adb->session_error != CADB_OK) {
                err = adb->session_error;
            }
            spin_unlock(&adb->lock);
            if (err != CADB_OK || done) {
                break;
            }
            err = wait_step(adb, deadline, cancel);
            if (err == CADB_ERR_TIMEOUT && !timeout_rechecked) {
                /* Another thread may have dispatched our packet after
                 * the queue check above; recheck once before failing. */
                timeout_rechecked = true;
                err = CADB_OK;
                continue;
            }
            if (err != CADB_OK) {
                break;
            }
        }
        }
        if (err != CADB_OK) {
            break;
        }
        data += part;
        length -= part;
    }

    stream_release(stream);
    return err;
}

cadb_err_t cadb_stream_read(cadb_stream_t *stream, uint8_t *buffer,
                            size_t capacity, size_t *out_read,
                            const cadb_cancel_t *cancel)
{
    cadb_t *adb;
    uint64_t deadline;
    cadb_err_t err = CADB_OK;

    if (stream == NULL || (buffer == NULL && capacity > 0u) ||
        out_read == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_read = 0;
    if (capacity == 0u) {
        return CADB_OK;
    }
    if (stream->closed && !stream->eof) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (!stream_claim(stream)) {
        return CADB_ERR_BUSY;
    }
    adb = stream->adb;
    deadline = deadline_from_now(adb->config.timeout_ms);

    {
        bool timeout_rechecked = false;
    for (;;) {
        bool send_ack = false;
        uint32_t ack_local = stream->local_id;
        uint32_t ack_remote = stream->remote_id;

        spin_lock(&adb->lock);
        /* Drop queued OKAYs: they belong to writes, not reads. A write
         * waiting on this same stream cannot run concurrently (in_use),
         * so no waiter loses its acknowledgement here. */
        while (stream->queue_head != NULL &&
               stream->queue_head->command == CADB_CMD_OKAY) {
            cadb_inbound_t *node = stream->queue_head;
            stream->queue_head = node->next;
            if (stream->queue_tail == node) {
                stream->queue_tail = NULL;
            }
            stream->queue_count--;
            free(node);
        }
        if (stream->queue_head != NULL) {
            cadb_inbound_t *node = stream->queue_head;
            if (node->command == CADB_CMD_CLSE) {
                stream->queue_head = node->next;
                if (stream->queue_tail == node) {
                    stream->queue_tail = NULL;
                }
                stream->queue_count--;
                free(node);
                remember_closed_stream(adb, stream->local_id,
                                       stream->remote_id);
                stream->eof = true;
                spin_unlock(&adb->lock);
                break;
            }
            /* WRTE */
            {
                size_t avail = (size_t)node->length - node->offset;
                size_t copy = avail < capacity ? avail : capacity;
                if (copy > 0u) {
                    memcpy(buffer, node->payload + node->offset, copy);
                    node->offset += copy;
                }
                *out_read = copy;
                if (!node->ack_sent) {
                    node->ack_sent = true;
                    send_ack = true;
                }
                if (node->offset >= (size_t)node->length) {
                    stream->queue_head = node->next;
                    if (stream->queue_tail == node) {
                        stream->queue_tail = NULL;
                    }
                    stream->queue_count--;
                    free(node);
                }
                spin_unlock(&adb->lock);
                if (send_ack) {
                    err = send_packet(adb, CADB_CMD_OKAY, ack_local,
                                      ack_remote, NULL, 0u,
                                      adb->config.timeout_ms, cancel);
                    if (err != CADB_OK) {
                        *out_read = 0;
                    }
                }
                break;
            }
        }
        if (stream->eof) {
            spin_unlock(&adb->lock);
            break;
        }
        if (adb->session_error != CADB_OK) {
            err = adb->session_error;
            spin_unlock(&adb->lock);
            break;
        }
        spin_unlock(&adb->lock);

        err = wait_step(adb, deadline, cancel);
        if (err == CADB_ERR_TIMEOUT && !timeout_rechecked) {
            timeout_rechecked = true;
            err = CADB_OK;
            continue;
        }
        if (err != CADB_OK) {
            break;
        }
    }
    }

    stream_release(stream);
    return err;
}

void cadb_stream_close(cadb_stream_t *stream)
{
    cadb_t *adb;
    bool send_close;

    if (stream == NULL) {
        return;
    }
    adb = stream->adb;
    /* No operation may be in flight on this stream; wait for a
     * finishing one rather than freeing under it. */
    while (!stream_claim(stream)) {
    }
    spin_lock(&adb->lock);
    unlink_stream(adb, stream);
    remember_closed_stream(adb, stream->local_id, stream->remote_id);
    send_close = !stream->closed && !stream->remote_closed &&
                 stream->remote_id != 0u;
    stream->closed = true;
    spin_unlock(&adb->lock);
    if (send_close) {
        (void)send_packet(adb, CADB_CMD_CLSE, stream->local_id,
                          stream->remote_id, NULL, 0u,
                          adb->config.timeout_ms, NULL);
    }
    free_queue(stream);
    free(stream);
}

uint32_t cadb_stream_max_payload(const cadb_stream_t *stream)
{
    return stream != NULL ? cadb_get_max_payload(stream->adb) : 0u;
}

cadb_err_t cadb_stream_write_packet(cadb_stream_t *stream,
                                    const uint8_t *data, size_t length,
                                    const cadb_cancel_t *cancel)
{
    cadb_err_t err;
    if (stream == NULL || stream->closed ||
        (data == NULL && length > 0u) ||
        length > cadb_get_max_payload(stream->adb)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (!stream_claim(stream)) {
        return CADB_ERR_BUSY;
    }
    err = send_packet(stream->adb, CADB_CMD_WRTE, stream->local_id,
                      stream->remote_id, data, (uint32_t)length,
                      stream->adb->config.timeout_ms, cancel);
    stream_release(stream);
    return err;
}

cadb_err_t cadb_stream_send_okay(cadb_stream_t *stream,
                                 const cadb_cancel_t *cancel)
{
    cadb_err_t err;
    if (stream == NULL || stream->closed) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (!stream_claim(stream)) {
        return CADB_ERR_BUSY;
    }
    err = send_packet(stream->adb, CADB_CMD_OKAY, stream->local_id,
                      stream->remote_id, NULL, 0u,
                      stream->adb->config.timeout_ms, cancel);
    stream_release(stream);
    return err;
}

cadb_err_t cadb_stream_poll_packet(cadb_stream_t *stream, uint32_t timeout_ms,
                                   const cadb_cancel_t *cancel,
                                   uint32_t *out_command, uint8_t *buffer,
                                   size_t capacity, size_t *out_length)
{
    cadb_t *adb;
    uint64_t deadline;
    cadb_err_t err = CADB_OK;

    if (stream == NULL || out_command == NULL || out_length == NULL ||
        (buffer == NULL && capacity > 0u)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_command = 0u;
    *out_length = 0;
    adb = stream->adb;
    if (capacity < cadb_get_max_payload(adb)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (stream->eof) {
        *out_command = CADB_CMD_CLSE;
        return CADB_OK;
    }
    if (stream->closed) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (!stream_claim(stream)) {
        return CADB_ERR_BUSY;
    }
    if (timeout_ms == 0u) {
        timeout_ms = adb->config.timeout_ms;
    }
    deadline = deadline_from_now(timeout_ms);

    {
        bool timeout_rechecked = false;
    for (;;) {
        spin_lock(&adb->lock);
        if (stream->queue_head != NULL) {
            cadb_inbound_t *node = stream->queue_head;
            stream->queue_head = node->next;
            if (stream->queue_tail == node) {
                stream->queue_tail = NULL;
            }
            stream->queue_count--;
            *out_command = node->command;
            *out_length = node->length;
            if (node->length > 0u) {
                memcpy(buffer, node->payload, node->length);
            }
            if (node->command == CADB_CMD_CLSE) {
                remember_closed_stream(adb, stream->local_id,
                                       stream->remote_id);
                stream->eof = true;
            }
            free(node);
            spin_unlock(&adb->lock);
            break;
        }
        if (adb->session_error != CADB_OK) {
            err = adb->session_error;
            spin_unlock(&adb->lock);
            break;
        }
        spin_unlock(&adb->lock);

        err = wait_step(adb, deadline, cancel);
        if (err == CADB_ERR_TIMEOUT && !timeout_rechecked) {
            timeout_rechecked = true;
            err = CADB_OK;
            continue;
        }
        if (err != CADB_OK) {
            break;
        }
    }
    }

    stream_release(stream);
    return err;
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

static cadb_err_t mirror_read_exact(cadb_stream_t *stream, uint8_t *buffer,
                                    size_t length, const cadb_cancel_t *cancel)
{
    size_t offset = 0u;
    while (offset < length) {
        size_t chunk = 0u;
        cadb_err_t err = cadb_stream_read(stream, buffer + offset,
                                          length - offset, &chunk, cancel);
        if (err != CADB_OK) {
            return err;
        }
        if (chunk == 0u) {
            return CADB_ERR_IO;
        }
        offset += chunk;
    }
    return CADB_OK;
}

cadb_err_t cadb_mirror_read_header(cadb_stream_t *stream,
                                   cadb_mirror_header_t *out_header,
                                   const cadb_cancel_t *cancel)
{
    uint8_t buf[8] = {0};
    cadb_err_t err;
    uint16_t width;
    uint16_t height;
    if (stream == NULL || out_header == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    err = mirror_read_exact(stream, buf, sizeof(buf), cancel);
    if (err != CADB_OK) {
        return err;
    }
    if (buf[0] != (uint8_t)'C' || buf[1] != (uint8_t)'M' ||
        buf[2] != (uint8_t)'I' || buf[3] != (uint8_t)'R') {
        return CADB_ERR_PROTOCOL;
    }
    width = (uint16_t)(((uint16_t)buf[4] << 8u) | (uint16_t)buf[5]);
    height = (uint16_t)(((uint16_t)buf[6] << 8u) | (uint16_t)buf[7]);
    if (width == 0u || height == 0u) {
        return CADB_ERR_PROTOCOL;
    }
    out_header->width = width;
    out_header->height = height;
    return CADB_OK;
}

cadb_err_t cadb_mirror_read_frame(cadb_stream_t *stream,
                                  uint8_t *payload_buffer,
                                  size_t payload_capacity,
                                  cadb_mirror_frame_t *out_frame,
                                  const cadb_cancel_t *cancel)
{
    uint8_t hdr[12] = {0};
    cadb_err_t err;
    uint64_t pts = 0u;
    uint32_t flags_size;
    uint32_t payload_size;
    if (stream == NULL || out_frame == NULL ||
        (payload_capacity > 0u && payload_buffer == NULL)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    err = mirror_read_exact(stream, hdr, sizeof(hdr), cancel);
    if (err != CADB_OK) {
        return err;
    }
    for (size_t i = 0u; i < 8u; ++i) {
        pts = (pts << 8u) | (uint64_t)hdr[i];
    }
    flags_size = ((uint32_t)hdr[8] << 24u) | ((uint32_t)hdr[9] << 16u) |
                 ((uint32_t)hdr[10] << 8u) | (uint32_t)hdr[11];
    payload_size = flags_size & 0x3FFFFFFFu;
    out_frame->pts_us = pts;
    out_frame->payload_size = payload_size;
    out_frame->is_config = (flags_size & 0x80000000u) != 0u;
    out_frame->is_keyframe = (flags_size & 0x40000000u) != 0u;
    if ((size_t)payload_size > payload_capacity) {
        return CADB_ERR_NO_MEMORY;
    }
    if (payload_size > 0u) {
        err = mirror_read_exact(stream, payload_buffer, (size_t)payload_size, cancel);
        if (err != CADB_OK) {
            return err;
        }
    }
    return CADB_OK;
}

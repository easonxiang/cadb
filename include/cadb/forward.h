/* SPDX-License-Identifier: MIT */
#ifndef CADB_FORWARD_H
#define CADB_FORWARD_H

#include "cadb/adb.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CADB_TCP_FORWARD_DEFAULT_POLL_MS 5u
#define CADB_TCP_FORWARD_MAX_POLL_MS 1000u

/**
 * Opens the device-side TCP service stream ("tcp:<device_port>").
 * device_port must be in 1..65535. The returned stream follows the usual
 * single-active-stream session rule and is closed with cadb_stream_close().
 * A device that refuses the connection closes the stream, which reads as
 * end-of-stream (zero bytes) rather than an open error on some adbd builds.
 */
CADB_API cadb_err_t cadb_open_tcp_stream(cadb_t *adb, uint16_t device_port,
                                         const cadb_cancel_t *cancel,
                                         cadb_stream_t **out_stream);

/**
 * Single-connection TCP port forwarding configuration.
 * - adb is borrowed and must outlive the cadb_tcp_forward() call.
 * - device_port must be in 1..65535.
 * - poll_interval_ms == 0 selects CADB_TCP_FORWARD_DEFAULT_POLL_MS; the
 *   valid range is 1..CADB_TCP_FORWARD_MAX_POLL_MS. It bounds how long the
 *   bridge waits on one direction before checking the other, so it also
 *   bounds added forwarding latency while idle.
 */
typedef struct cadb_tcp_forward_config {
    cadb_t *adb;
    uint16_t device_port;
    uint32_t poll_interval_ms;
} cadb_tcp_forward_config_t;

/**
 * Outcome of a forwarded connection. Byte counts cover bytes actually
 * delivered to the receiving side. closed_by_local / closed_by_device
 * record which side ended the connection first; both may be false when
 * the call ends by cancellation or error.
 */
typedef struct cadb_tcp_forward_result {
    uint64_t bytes_to_device;
    uint64_t bytes_to_local;
    bool closed_by_local;
    bool closed_by_device;
} cadb_tcp_forward_result_t;

/**
 * Bridges one already-accepted local connection to the device TCP port,
 * the cadb equivalent of a tcpForward(hostPort, targetPort) rule for a
 * single client. Listening and accepting stay with the host application
 * (for example a POSIX listener on localhost:<hostPort>); pass the
 * accepted socket as local_handle together with the cadb_net_t that owns
 * its transport. The local handle remains caller-owned and is not closed
 * by cadb.
 *
 * The call blocks until the device closes its side, the local side is
 * closed and the device then closes, cancellation is triggered, or an
 * error occurs. A local half-close (EOF) stops local reads but keeps
 * delivering device bytes until the device closes, so request/response
 * protocols keep working; if the device never closes, cancel to end the
 * bridge. After a clean return the session may forward the next accepted
 * connection sequentially; concurrent clients need separate sessions
 * because a session carries one stream at a time. After cancellation or
 * a protocol/transport error the session state is unspecified and the
 * session should be discarded.
 *
 * The local transport's receive callback must report end-of-stream as
 * CADB_OK with zero bytes (the built-in POSIX/Winsock backends do) and must
 * return CADB_ERR_TIMEOUT without consuming bytes when no data arrives
 * within the poll interval. out_result may be NULL.
 */
CADB_API cadb_err_t cadb_tcp_forward(const cadb_tcp_forward_config_t *config,
                                     cadb_net_t *local_net,
                                     cadb_socket_t local_handle,
                                     const cadb_cancel_t *cancel,
                                     cadb_tcp_forward_result_t *out_result);

#ifdef __cplusplus
}
#endif

#endif /* CADB_FORWARD_H */

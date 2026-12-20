/* SPDX-License-Identifier: MIT */
#ifndef CADB_NET_H
#define CADB_NET_H

#include "cadb/types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef intptr_t cadb_socket_t;
#define CADB_INVALID_SOCKET ((cadb_socket_t)-1)

typedef struct cadb_net cadb_net_t;

/**
 * Pluggable transport vtable. All functions except start_tls are required when
 * providing custom ops. Callers must serialize operations on a handle.
 * Every callback must honor its timeout and poll cancel while blocked. Connect
 * must set a valid handle only on success; a handle returned with an error is
 * closed by cadb. Send/receive may complete partially, but CADB_OK with zero
 * progress or a byte count larger than requested is treated as CADB_ERR_IO.
 */
typedef struct cadb_net_ops {
    cadb_err_t (*connect)(void *context, const cadb_endpoint_t *endpoint,
                          uint32_t timeout_ms, const cadb_cancel_t *cancel,
                          cadb_socket_t *out_handle);
    cadb_err_t (*send)(void *context, cadb_socket_t handle, const uint8_t *data,
                       size_t length, uint32_t timeout_ms,
                       const cadb_cancel_t *cancel, size_t *out_sent);
    cadb_err_t (*receive)(void *context, cadb_socket_t handle, uint8_t *buffer,
                          size_t capacity, uint32_t timeout_ms,
                          const cadb_cancel_t *cancel, size_t *out_received);
    void (*close)(void *context, cadb_socket_t handle);
    /*
     * Optional in-place TLS upgrade for transports that support ADB STLS.
     * The callback performs the TLS handshake and peer/certificate validation;
     * it must honor timeout_ms and cancel. Pairing and identity storage remain
     * the caller's responsibility. A transport may also return an already-TLS
     * connected handle from connect, in which case this hook is not needed.
     */
    cadb_err_t (*start_tls)(void *context, cadb_socket_t handle,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel);
} cadb_net_ops_t;

/**
 * Transport configuration.
 * - ops == NULL selects the built-in POSIX or Winsock TCP backend (if
 *   compiled in), or
 *   returns CADB_ERR_NOT_SUPPORTED and leaves *out_net == NULL when no
 *   built-in backend is available.
 * - ops and context are borrowed and must outlive cadb_net_t.
 * - A successful connect returns a socket handle owned by the caller;
 *   cadb_net_destroy does not close outstanding handles.
 * - send/receive callbacks may return partial progress; cadb loops until the
 *   requested byte count is transferred. Each callback invocation must obey
 *   its own timeout and cancellation arguments.
 * - The built-in POSIX/Winsock backends accept numeric IPv4/IPv6 hosts
 *   only so DNS
 *   resolution cannot block beyond the configured deadline or ignore cancel.
 *   Custom transports may resolve hostnames if they honor timeout/cancel.
 * - timeout_ms == 0 selects default_timeout_ms (defaults to 10000 ms if 0).
 */
typedef struct cadb_net_config {
    const cadb_net_ops_t *ops;
    void *context;
    uint32_t default_timeout_ms;
} cadb_net_config_t;

CADB_API cadb_err_t cadb_net_create(const cadb_net_config_t *config,
                                    cadb_net_t **out_net);
CADB_API void cadb_net_destroy(cadb_net_t *net);

CADB_API cadb_err_t cadb_net_connect(cadb_net_t *net,
                                     const cadb_endpoint_t *endpoint,
                                     uint32_t timeout_ms,
                                     const cadb_cancel_t *cancel,
                                     cadb_socket_t *out_handle);
CADB_API cadb_err_t cadb_net_send_all(cadb_net_t *net, cadb_socket_t handle,
                                      const uint8_t *data, size_t length,
                                      uint32_t timeout_ms,
                                      const cadb_cancel_t *cancel);
CADB_API cadb_err_t cadb_net_receive_exact(cadb_net_t *net,
                                           cadb_socket_t handle,
                                           uint8_t *buffer, size_t length,
                                           uint32_t timeout_ms,
                                           const cadb_cancel_t *cancel);
/**
 * Receives up to capacity bytes in a single transport operation.
 * *out_received == 0 with CADB_OK means the peer closed the connection.
 * CADB_ERR_TIMEOUT means no bytes arrived within timeout_ms and none
 * were consumed. A zero-capacity receive is a no-op returning 0 bytes.
 */
CADB_API cadb_err_t cadb_net_receive_some(cadb_net_t *net,
                                          cadb_socket_t handle,
                                          uint8_t *buffer, size_t capacity,
                                          uint32_t timeout_ms,
                                          const cadb_cancel_t *cancel,
                                          size_t *out_received);
CADB_API void cadb_net_close(cadb_net_t *net, cadb_socket_t handle);
/* Returns CADB_ERR_NOT_SUPPORTED when the transport has no start_tls hook. */
CADB_API cadb_err_t cadb_net_start_tls(cadb_net_t *net, cadb_socket_t handle,
                                       uint32_t timeout_ms,
                                       const cadb_cancel_t *cancel);

#ifdef __cplusplus
}
#endif

#endif /* CADB_NET_H */

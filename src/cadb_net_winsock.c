/* SPDX-License-Identifier: MIT */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "cadb/net.h"
#include "cadb_internal.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

static INIT_ONCE g_winsock_once = INIT_ONCE_STATIC_INIT;
static bool g_winsock_ready = false;

static BOOL CALLBACK initialize_winsock(PINIT_ONCE once, PVOID parameter,
                                        PVOID *context)
{
    WSADATA data;

    (void)once;
    (void)parameter;
    (void)context;
    g_winsock_ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    return TRUE;
}

static cadb_err_t ensure_winsock(void)
{
    if (!InitOnceExecuteOnce(&g_winsock_once, initialize_winsock, NULL,
                             NULL)) {
        return CADB_ERR_IO;
    }
    return g_winsock_ready ? CADB_OK : CADB_ERR_IO;
}

static uint64_t monotonic_ms(void)
{
    return (uint64_t)GetTickCount64();
}

static bool handle_to_socket(cadb_socket_t handle, SOCKET *out_socket)
{
    if (handle == CADB_INVALID_SOCKET || out_socket == NULL) {
        return false;
    }
    *out_socket = (SOCKET)(uintptr_t)handle;
    return *out_socket != INVALID_SOCKET;
}

static cadb_err_t wait_ready_ex(SOCKET socket_handle, short events,
                                uint64_t deadline_ms,
                                const cadb_cancel_t *cancel,
                                short *out_revents)
{
    WSAPOLLFD pfd;

    pfd.fd = socket_handle;
    pfd.events = events;
    pfd.revents = 0;

    for (;;) {
        uint64_t now = monotonic_ms();
        int wait_ms;
        int rc;

        if (cadb_cancel_is_triggered(cancel)) {
            return CADB_ERR_CANCELLED;
        }
        if (now >= deadline_ms) {
            return CADB_ERR_TIMEOUT;
        }

        wait_ms = (deadline_ms - now) > 100u ? 100 : (int)(deadline_ms - now);
        pfd.revents = 0;
        rc = WSAPoll(&pfd, 1, wait_ms);
        if (rc > 0) {
            if (out_revents != NULL) {
                *out_revents = pfd.revents;
            }
            if ((pfd.revents & POLLNVAL) != 0) {
                return CADB_ERR_IO;
            }
            if ((pfd.revents & (events | POLLERR | POLLHUP)) != 0) {
                /* Let the following send/recv (or SO_ERROR check for a
                 * connecting socket) surface the real outcome: on Windows
                 * a graceful peer shutdown may report only POLLHUP, and a
                 * refused connect may report POLLERR without POLLOUT. */
                return CADB_OK;
            }
        } else if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEINTR) {
            return CADB_ERR_IO;
        }
    }
}

static cadb_err_t wait_ready(SOCKET socket_handle, short events,
                             uint64_t deadline_ms,
                             const cadb_cancel_t *cancel)
{
    return wait_ready_ex(socket_handle, events, deadline_ms, cancel, NULL);
}

static cadb_err_t set_nonblocking(SOCKET socket_handle, bool enabled)
{
    u_long mode = enabled ? 1u : 0u;

    return ioctlsocket(socket_handle, FIONBIO, &mode) == 0 ? CADB_OK
                                                           : CADB_ERR_IO;
}

static cadb_err_t connect_winsock(void *context,
                                  const cadb_endpoint_t *endpoint,
                                  uint32_t timeout_ms,
                                  const cadb_cancel_t *cancel,
                                  cadb_socket_t *out_handle)
{
    struct addrinfo hints;
    struct addrinfo *list = NULL;
    struct addrinfo *it;
    char port_text[6];
    cadb_err_t result = CADB_ERR_IO;
    uint64_t deadline_ms;

    (void)context;

    if (endpoint == NULL || out_handle == NULL || endpoint->host[0] == '\0' ||
        memchr(endpoint->host, '\0', sizeof(endpoint->host)) == NULL ||
        endpoint->port == 0u) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }
    *out_handle = CADB_INVALID_SOCKET;

    result = ensure_winsock();
    if (result != CADB_OK) {
        return result;
    }
    result = CADB_ERR_IO;
    deadline_ms = monotonic_ms() + (uint64_t)timeout_ms;

    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;

    (void)snprintf(port_text, sizeof(port_text), "%u",
                   (unsigned int)endpoint->port);
    {
        int gai_error = getaddrinfo(endpoint->host, port_text, &hints, &list);
        if (cadb_cancel_is_triggered(cancel)) {
            if (list != NULL) {
                freeaddrinfo(list);
            }
            return CADB_ERR_CANCELLED;
        }
        if (monotonic_ms() >= deadline_ms) {
            if (list != NULL) {
                freeaddrinfo(list);
            }
            return CADB_ERR_TIMEOUT;
        }
        if (gai_error != 0) {
            /* AI_NUMERICHOST/AI_NUMERICSERV: any failure here means the
             * endpoint was not a numeric host/port. Windows reports this
             * with several codes (WSAHOST_NOT_FOUND, WSANO_DATA,
             * WSATRY_AGAIN, ...), unlike POSIX EAI_NONAME. */
            return CADB_ERR_INVALID_ARGUMENT;
        }
    }

    for (it = list; it != NULL; it = it->ai_next) {
        SOCKET socket_handle;
        int rc;

        if (cadb_cancel_is_triggered(cancel)) {
            result = CADB_ERR_CANCELLED;
            break;
        }

        socket_handle = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (socket_handle == INVALID_SOCKET) {
            continue;
        }

        if (set_nonblocking(socket_handle, true) != CADB_OK) {
            (void)closesocket(socket_handle);
            continue;
        }

        rc = connect(socket_handle, it->ai_addr, (int)it->ai_addrlen);
        if (rc == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
            for (;;) {
                int so_err = 0;
                int len = (int)sizeof(so_err);
                struct sockaddr_storage peer_addr;
                int peer_len = (int)sizeof(peer_addr);

                short revents = 0;
                result = wait_ready_ex(socket_handle, POLLOUT, deadline_ms,
                                       cancel, &revents);
                if (result != CADB_OK) {
                    break;
                }
                if ((revents & (POLLERR | POLLHUP)) != 0) {
                    /* A refused/failed connect may report only
                     * POLLERR/POLLHUP with SO_ERROR still 0, and the
                     * error indication is consumed by this poll, so
                     * waiting again would run into the deadline and
                     * misreport the failure as a timeout. */
                    result = CADB_ERR_IO;
                    break;
                }
                if (getsockopt(socket_handle, SOL_SOCKET, SO_ERROR,
                               (char *)&so_err, &len) == SOCKET_ERROR ||
                    so_err != 0) {
                    result = CADB_ERR_IO;
                    break;
                }
                if (getpeername(socket_handle,
                                (struct sockaddr *)&peer_addr,
                                &peer_len) == 0) {
                    result = CADB_OK;
                    break;
                }
                if (WSAGetLastError() != WSAENOTCONN) {
                    result = CADB_ERR_IO;
                    break;
                }
                /* WSAPoll can report POLLERR/POLLHUP before SO_ERROR is
                 * latched on Windows; keep waiting until the deadline. */
                if (monotonic_ms() >= deadline_ms) {
                    result = CADB_ERR_TIMEOUT;
                    break;
                }
                Sleep(1u);
            }
        } else {
            result = rc == 0 ? CADB_OK : CADB_ERR_IO;
        }

        /* Keep the socket non-blocking so send/receive can enforce their
         * deadlines and cancellation token after WSAPoll reports readiness. */
        if (result == CADB_OK) {
            *out_handle = (cadb_socket_t)(uintptr_t)socket_handle;
            break;
        }

        (void)closesocket(socket_handle);
        if (result == CADB_ERR_CANCELLED || result == CADB_ERR_TIMEOUT) {
            break;
        }
    }

    freeaddrinfo(list);
    return result;
}

static cadb_err_t io_winsock(SOCKET socket_handle, uint8_t *buffer,
                             size_t length, size_t *out_done,
                             uint32_t timeout_ms,
                             const cadb_cancel_t *cancel, bool send_data)
{
    uint64_t deadline_ms = monotonic_ms() + (uint64_t)timeout_ms;
    int chunk = length > (size_t)INT_MAX ? INT_MAX : (int)length;

    if (out_done != NULL) {
        *out_done = 0;
    }

    for (;;) {
        cadb_err_t err = wait_ready(socket_handle,
                                    send_data ? POLLOUT : POLLIN,
                                    deadline_ms, cancel);
        int n;

        if (err != CADB_OK) {
            return err;
        }

        n = send_data ? send(socket_handle, (const char *)buffer, chunk, 0)
                      : recv(socket_handle, (char *)buffer, chunk, 0);
        if (n == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if (error == WSAEINTR || error == WSAEWOULDBLOCK) {
                continue;
            }
            return CADB_ERR_IO;
        }
        if (n == 0 && !send_data) {
            /* Orderly peer shutdown: end-of-stream. */
            return CADB_OK;
        }
        if (n <= 0) {
            return CADB_ERR_IO;
        }
        if (out_done != NULL) {
            *out_done = (size_t)n;
        }
        return CADB_OK;
    }
}

static cadb_err_t send_winsock(void *context, cadb_socket_t handle,
                               const uint8_t *data, size_t length,
                               uint32_t timeout_ms,
                               const cadb_cancel_t *cancel, size_t *out_sent)
{
    SOCKET socket_handle;

    (void)context;

    if (!handle_to_socket(handle, &socket_handle) ||
        (data == NULL && length > 0u) || out_sent == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_sent = 0;
    if (length == 0u) {
        return CADB_OK;
    }
    if (ensure_winsock() != CADB_OK) {
        return CADB_ERR_IO;
    }

    return io_winsock(socket_handle, (uint8_t *)(uintptr_t)data, length,
                      out_sent, timeout_ms, cancel, true);
}

static cadb_err_t receive_winsock(void *context, cadb_socket_t handle,
                                  uint8_t *buffer, size_t capacity,
                                  uint32_t timeout_ms,
                                  const cadb_cancel_t *cancel,
                                  size_t *out_received)
{
    SOCKET socket_handle;

    (void)context;

    if (!handle_to_socket(handle, &socket_handle) ||
        (buffer == NULL && capacity > 0u) || out_received == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_received = 0;
    if (capacity == 0u) {
        return CADB_OK;
    }
    if (ensure_winsock() != CADB_OK) {
        return CADB_ERR_IO;
    }

    return io_winsock(socket_handle, buffer, capacity, out_received,
                      timeout_ms, cancel, false);
}

static void close_winsock(void *context, cadb_socket_t handle)
{
    SOCKET socket_handle;

    (void)context;

    if (handle_to_socket(handle, &socket_handle) &&
        ensure_winsock() == CADB_OK) {
        (void)closesocket(socket_handle);
    }
}

static const cadb_net_ops_t g_winsock_ops = {
    connect_winsock,
    send_winsock,
    receive_winsock,
    close_winsock,
    NULL
};

const cadb_net_ops_t *cadb_net_winsock_ops(void)
{
    return &g_winsock_ops;
}

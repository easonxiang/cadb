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

/*
 * Wait for readability/writability with select() rather than WSAPoll().
 * WSAPoll's revents for a refused connect or a peer shutdown are not
 * reliable on Windows (POLLERR/POLLHUP may appear without POLLOUT/POLLIN
 * and SO_ERROR may not be latched yet), which made connect/EOF outcomes
 * timing-dependent. select() has deterministic semantics here: a
 * completed connect is writable, a failed connect is in the exception
 * set, and an orderly peer shutdown is readable (recv then returns 0).
 * Only one socket is waited on, so FD_SETSIZE does not apply (on
 * Windows fd_set holds SOCKET values, not descriptor indices).
 */
static cadb_err_t wait_ready_ex(SOCKET socket_handle, short events,
                                uint64_t deadline_ms,
                                const cadb_cancel_t *cancel,
                                short *out_revents)
{
    for (;;) {
        uint64_t now = monotonic_ms();
        int wait_ms;
        fd_set read_set;
        fd_set write_set;
        fd_set except_set;
        struct timeval timeout;
        int rc;

        if (cadb_cancel_is_triggered(cancel)) {
            return CADB_ERR_CANCELLED;
        }
        if (now >= deadline_ms) {
            return CADB_ERR_TIMEOUT;
        }

        wait_ms = (deadline_ms - now) > 100u ? 100 : (int)(deadline_ms - now);
        FD_ZERO(&read_set);
        FD_ZERO(&write_set);
        FD_ZERO(&except_set);
        if ((events & POLLIN) != 0) {
            FD_SET(socket_handle, &read_set);
        }
        if ((events & POLLOUT) != 0) {
            FD_SET(socket_handle, &write_set);
        }
        FD_SET(socket_handle, &except_set);
        timeout.tv_sec = wait_ms / 1000;
        timeout.tv_usec = (wait_ms % 1000) * 1000;

        rc = select(0, (events & POLLIN) != 0 ? &read_set : NULL,
                    (events & POLLOUT) != 0 ? &write_set : NULL, &except_set,
                    &timeout);
        if (rc > 0) {
            short revents = 0;

            if (FD_ISSET(socket_handle, &read_set)) {
                revents = (short)(revents | POLLIN);
            }
            if (FD_ISSET(socket_handle, &write_set)) {
                revents = (short)(revents | POLLOUT);
            }
            if (FD_ISSET(socket_handle, &except_set)) {
                revents = (short)(revents | POLLERR);
            }
            if (out_revents != NULL) {
                *out_revents = revents;
            }
            return CADB_OK;
        }
        if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEINTR) {
            return CADB_ERR_IO;
        }
        /* rc == 0: slice expired; re-check deadline/cancellation. */
    }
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

        /*
         * Use FD_CONNECT event notification for the connect outcome:
         * it reports the definitive error code via
         * WSAEnumNetworkEvents, unlike select()/WSAPoll() readiness
         * plus SO_ERROR, whose writable/exception signalling and
         * error latching race on Windows (a refused connect could
         * look writable with SO_ERROR still 0).
         */
        {
            WSAEVENT connect_event = WSACreateEvent();

            if (connect_event == WSA_INVALID_EVENT ||
                WSAEventSelect(socket_handle, connect_event,
                               FD_CONNECT) == SOCKET_ERROR) {
                if (connect_event != WSA_INVALID_EVENT) {
                    (void)WSACloseEvent(connect_event);
                }
                (void)closesocket(socket_handle);
                continue;
            }

            rc = connect(socket_handle, it->ai_addr, (int)it->ai_addrlen);
            if (rc == 0) {
                result = CADB_OK;
            } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
                result = CADB_ERR_IO;
            } else {
                result = CADB_ERR_TIMEOUT;
                for (;;) {
                    uint64_t now = monotonic_ms();
                    DWORD wait_ms;
                    DWORD wait_rc;

                    if (cadb_cancel_is_triggered(cancel)) {
                        result = CADB_ERR_CANCELLED;
                        break;
                    }
                    if (now >= deadline_ms) {
                        result = CADB_ERR_TIMEOUT;
                        break;
                    }
                    wait_ms = (deadline_ms - now) > 100u
                                  ? 100u
                                  : (DWORD)(deadline_ms - now);
                    wait_rc = WSAWaitForMultipleEvents(
                        1, &connect_event, FALSE, wait_ms, FALSE);
                    if (wait_rc == WSA_WAIT_EVENT_0) {
                        WSANETWORKEVENTS network_events;

                        if (WSAEnumNetworkEvents(socket_handle,
                                                 connect_event,
                                                 &network_events) ==
                                SOCKET_ERROR ||
                            (network_events.lNetworkEvents & FD_CONNECT) ==
                                0 ||
                            network_events.iErrorCode[FD_CONNECT_BIT] != 0) {
                            result = CADB_ERR_IO;
                        } else {
                            result = CADB_OK;
                        }
                        break;
                    }
                    if (wait_rc != WSA_WAIT_TIMEOUT) {
                        result = CADB_ERR_IO;
                        break;
                    }
                }
            }

            (void)WSAEventSelect(socket_handle, NULL, 0);
            (void)WSACloseEvent(connect_event);
        }

        /* Keep the socket non-blocking so send/receive can enforce their
         * deadlines and cancellation token after select reports readiness. */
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
        short revents = 0;
        cadb_err_t err = wait_ready_ex(socket_handle,
                                       send_data ? POLLOUT : POLLIN,
                                       deadline_ms, cancel, &revents);
        int n;

        if (err != CADB_OK) {
            return err;
        }

        n = send_data ? send(socket_handle, (const char *)buffer, chunk, 0)
                      : recv(socket_handle, (char *)buffer, chunk, 0);
        if (n == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if ((revents & POLLERR) != 0 && error == WSAEWOULDBLOCK) {
                /* Exception condition with no transferable data: the
                 * connection is broken. Do not spin until the deadline
                 * or misreport this as a timeout/EOF. */
                return CADB_ERR_IO;
            }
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

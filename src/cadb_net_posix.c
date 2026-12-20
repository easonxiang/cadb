/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L

#include "cadb/net.h"
#include "cadb_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int socket_to_fd(cadb_socket_t handle)
{
    if (handle < 0 || handle > (cadb_socket_t)INT_MAX) {
        return -1;
    }
    return (int)handle;
}

static cadb_err_t wait_ready(int fd, short events, uint64_t deadline_ms,
                             const cadb_cancel_t *cancel)
{
    struct pollfd pfd;

    pfd.fd = fd;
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
        rc = poll(&pfd, 1, wait_ms);
        if (rc > 0) {
            if (pfd.revents & POLLNVAL) {
                return CADB_ERR_IO;
            }
            if (pfd.revents & events) {
                return CADB_OK;
            }
            if (pfd.revents & (POLLERR | POLLHUP)) {
                return CADB_ERR_IO;
            }
        } else if (rc < 0 && errno != EINTR) {
            return CADB_ERR_IO;
        }
    }
}

static void configure_socket_flags(int fd)
{
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

static cadb_err_t connect_posix(void *context, const cadb_endpoint_t *endpoint,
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
        endpoint->port == 0u) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (cadb_cancel_is_triggered(cancel)) {
        return CADB_ERR_CANCELLED;
    }
    *out_handle = CADB_INVALID_SOCKET;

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
            return gai_error == EAI_NONAME ? CADB_ERR_INVALID_ARGUMENT
                                           : CADB_ERR_IO;
        }
    }

    for (it = list; it != NULL; it = it->ai_next) {
        int fd;
        int flags;
        int rc;

        if (cadb_cancel_is_triggered(cancel)) {
            result = CADB_ERR_CANCELLED;
            break;
        }

        fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) {
            continue;
        }

        configure_socket_flags(fd);

        flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            (void)close(fd);
            continue;
        }

        rc = connect(fd, it->ai_addr, it->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            result = wait_ready(fd, POLLOUT, deadline_ms, cancel);
            if (result == CADB_OK) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0 ||
                    so_err != 0) {
                    result = CADB_ERR_IO;
                }
            }
        } else {
            result = (rc == 0) ? CADB_OK : CADB_ERR_IO;
        }

        if (result == CADB_OK) {
            (void)fcntl(fd, F_SETFL, flags);
            *out_handle = (cadb_socket_t)fd;
            break;
        }

        (void)close(fd);
        if (result == CADB_ERR_CANCELLED || result == CADB_ERR_TIMEOUT) {
            break;
        }
    }

    freeaddrinfo(list);
    return result;
}

static cadb_err_t io_posix(int fd, uint8_t *buffer, size_t length,
                           size_t *out_done, uint32_t timeout_ms,
                           const cadb_cancel_t *cancel, bool send_data)
{
    uint64_t deadline_ms = monotonic_ms() + (uint64_t)timeout_ms;
    int send_flags = 0;

    if (out_done != NULL) {
        *out_done = 0;
    }

#ifdef MSG_NOSIGNAL
    if (send_data) {
        send_flags = MSG_NOSIGNAL;
    }
#endif

    for (;;) {
        cadb_err_t err = wait_ready(fd, send_data ? POLLOUT : POLLIN,
                                    deadline_ms, cancel);
        ssize_t n;

        if (err != CADB_OK) {
            return err;
        }

        n = send_data ? send(fd, buffer, length, send_flags)
                      : recv(fd, buffer, length, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN ||
                      errno == EWOULDBLOCK)) {
            continue;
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

static cadb_err_t send_posix(void *context, cadb_socket_t handle,
                             const uint8_t *data, size_t length,
                             uint32_t timeout_ms, const cadb_cancel_t *cancel,
                             size_t *out_sent)
{
    int fd = socket_to_fd(handle);

    (void)context;

    if (fd < 0 || (data == NULL && length > 0u) || out_sent == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_sent = 0;
    if (length == 0u) {
        return CADB_OK;
    }

    return io_posix(fd, (uint8_t *)(uintptr_t)data, length, out_sent,
                    timeout_ms, cancel, true);
}

static cadb_err_t receive_posix(void *context, cadb_socket_t handle,
                                uint8_t *buffer, size_t capacity,
                                uint32_t timeout_ms,
                                const cadb_cancel_t *cancel,
                                size_t *out_received)
{
    int fd = socket_to_fd(handle);

    (void)context;

    if (fd < 0 || (buffer == NULL && capacity > 0u) || out_received == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_received = 0;
    if (capacity == 0u) {
        return CADB_OK;
    }

    return io_posix(fd, buffer, capacity, out_received, timeout_ms, cancel,
                    false);
}

static void close_posix(void *context, cadb_socket_t handle)
{
    int fd = socket_to_fd(handle);

    (void)context;

    if (fd >= 0) {
        (void)close(fd);
    }
}

static const cadb_net_ops_t g_posix_ops = {
    connect_posix,
    send_posix,
    receive_posix,
    close_posix,
    NULL
};

const cadb_net_ops_t *cadb_net_posix_ops(void)
{
    return &g_posix_ops;
}

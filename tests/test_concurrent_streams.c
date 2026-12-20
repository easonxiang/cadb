/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/adb.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <stdatomic.h>
#endif

typedef struct mock_net {
    uint8_t incoming[16384];
    size_t incoming_length;
    size_t incoming_offset;
    uint32_t next_remote_id;
#if defined(_WIN32)
    volatile LONG lock;
#else
    atomic_bool lock;
#endif
} mock_net_t;

static void mock_lock(mock_net_t *m)
{
#if defined(_WIN32)
    while (InterlockedExchange(&m->lock, 1) != 0) {
    }
#else
    while (atomic_exchange_explicit(&m->lock, true, memory_order_acquire)) {
    }
#endif
}

static void mock_unlock(mock_net_t *m)
{
#if defined(_WIN32)
    InterlockedExchange(&m->lock, 0);
#else
    atomic_store_explicit(&m->lock, false, memory_order_release);
#endif
}

/* Caller holds m->lock. */
static void queue_packet(mock_net_t *m, uint32_t command, uint32_t arg0,
                         uint32_t arg1, const uint8_t *payload, uint32_t n)
{
    cadb_packet_t p = {command, arg0, arg1, payload, n, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    assert(m->incoming_length + sizeof(header) + n <= sizeof(m->incoming));
    assert(cadb_encode_header(&p, header) == CADB_OK);
    memcpy(m->incoming + m->incoming_length, header, sizeof(header));
    m->incoming_length += sizeof(header);
    if (n > 0u) {
        memcpy(m->incoming + m->incoming_length, payload, n);
        m->incoming_length += n;
    }
}

static cadb_err_t mock_connect(void *ctx, const cadb_endpoint_t *ep,
                               uint32_t ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *handle)
{
    (void)ctx; (void)ep; (void)ms; (void)cancel;
    *handle = 7;
    return CADB_OK;
}

static cadb_err_t mock_send(void *ctx, cadb_socket_t handle,
                            const uint8_t *data, size_t n, uint32_t ms,
                            const cadb_cancel_t *cancel, size_t *sent)
{
    mock_net_t *m = ctx;
    cadb_packet_t p;
    (void)handle; (void)ms; (void)cancel;
    *sent = n;
    if (n != CADB_HEADER_SIZE || cadb_decode_header(data, &p) != CADB_OK) {
        return CADB_OK;
    }
    mock_lock(m);
    if (p.command == CADB_CMD_CNXN) {
        static const uint8_t banner[] = "device::ro.product.model=TestTV;";
        queue_packet(m, CADB_CMD_CNXN, 0x01000001u, 4096u, banner,
                     (uint32_t)(sizeof(banner) - 1u));
    } else if (p.command == CADB_CMD_OPEN) {
        uint32_t remote = ++m->next_remote_id;
        char payload[32];
        int len = snprintf(payload, sizeof(payload), "stream-%u",
                           (unsigned int)remote);
        assert(len > 0);
        queue_packet(m, CADB_CMD_OKAY, remote, p.arg0, NULL, 0u);
        queue_packet(m, CADB_CMD_WRTE, remote, p.arg0,
                     (const uint8_t *)payload, (uint32_t)len);
        queue_packet(m, CADB_CMD_CLSE, remote, p.arg0, NULL, 0u);
    } else if (p.command == CADB_CMD_WRTE) {
        queue_packet(m, CADB_CMD_OKAY, p.arg1, p.arg0, NULL, 0u);
    }
    mock_unlock(m);
    return CADB_OK;
}

static cadb_err_t mock_receive(void *ctx, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity, uint32_t ms,
                               const cadb_cancel_t *cancel, size_t *received)
{
    mock_net_t *m = ctx;
    size_t available;
    size_t n;
    uint32_t waited = 0u;
    (void)handle; (void)cancel;
    /* Honor the transport contract: CADB_ERR_TIMEOUT only after waiting
     * the full interval, so a peer thread can queue its reply meanwhile. */
    for (;;) {
        mock_lock(m);
        available = m->incoming_length - m->incoming_offset;
        if (available > 0u || waited >= ms) {
            break;
        }
        mock_unlock(m);
#if defined(_WIN32)
        Sleep(1u);
#else
        {
            struct timespec ts = {0, 1000000L};
            nanosleep(&ts, NULL);
        }
#endif
        waited += 1u;
    }
    n = available < capacity ? available : capacity;
    if (n == 0u) {
        mock_unlock(m);
        return CADB_ERR_TIMEOUT;
    }
    memcpy(buffer, m->incoming + m->incoming_offset, n);
    m->incoming_offset += n;
    *received = n;
    if (m->incoming_offset == m->incoming_length) {
        m->incoming_offset = 0u;
        m->incoming_length = 0u;
    }
    mock_unlock(m);
    return CADB_OK;
}

static void mock_close(void *ctx, cadb_socket_t handle)
{
    (void)ctx; (void)handle;
}

typedef struct exec_job {
    cadb_t *adb;
    const char *service;
    uint8_t output[64];
    size_t output_length;
    cadb_err_t result;
} exec_job_t;

static void run_exec(exec_job_t *job)
{
    job->result = cadb_exec(job->adb, job->service, job->output,
                            sizeof(job->output) - 1u, &job->output_length,
                            NULL);
    job->output[job->output_length] = '\0';
}

#if defined(_WIN32)
static DWORD WINAPI exec_thread(LPVOID arg)
{
    run_exec((exec_job_t *)arg);
    return 0;
}
#else
static void *exec_thread(void *arg)
{
    run_exec((exec_job_t *)arg);
    return NULL;
}
#endif

int main(void)
{
    mock_net_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t nc = {&ops, &mock, 1000u};
    cadb_config_t ac = {0};
    cadb_endpoint_t ep = {{0}, 1u};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;
    exec_job_t jobs[2];
    int i;

#if !defined(_WIN32)
    atomic_init(&mock.lock, false);
#endif
    assert(cadb_net_create(&nc, &net) == CADB_OK);
    assert(cadb_net_connect(net, &ep, 1000u, NULL, &ac.socket_handle) ==
           CADB_OK);
    ac.net = net;
    ac.timeout_ms = 5000u;
    assert(cadb_create(&ac, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);

    memset(jobs, 0, sizeof(jobs));
    jobs[0].adb = adb;
    jobs[0].service = "shell:one";
    jobs[1].adb = adb;
    jobs[1].service = "shell:two";

#if defined(_WIN32)
    {
        HANDLE threads[2];
        for (i = 0; i < 2; ++i) {
            threads[i] = CreateThread(NULL, 0, exec_thread, &jobs[i], 0,
                                      NULL);
            assert(threads[i] != NULL);
        }
        assert(WaitForMultipleObjects(2, threads, TRUE, INFINITE) ==
               WAIT_OBJECT_0);
        for (i = 0; i < 2; ++i) {
            CloseHandle(threads[i]);
        }
    }
#else
    {
        pthread_t threads[2];
        for (i = 0; i < 2; ++i) {
            assert(pthread_create(&threads[i], NULL, exec_thread,
                                  &jobs[i]) == 0);
        }
        for (i = 0; i < 2; ++i) {
            assert(pthread_join(threads[i], NULL) == 0);
        }
    }
#endif

    for (i = 0; i < 2; ++i) {
        assert(jobs[i].result == CADB_OK);
        assert(strncmp((const char *)jobs[i].output, "stream-", 7u) == 0);
    }
    /* Each stream received its own payload, not the other stream's. */
    assert(strcmp((const char *)jobs[0].output,
                  (const char *)jobs[1].output) != 0);

    cadb_destroy(adb);
    cadb_net_close(net, ac.socket_handle);
    cadb_net_destroy(net);
    puts("concurrent stream tests passed");
    return 0;
}

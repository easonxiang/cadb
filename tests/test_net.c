/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/net.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct mock {
    unsigned send_calls;
    unsigned recv_calls;
    unsigned closes;
    uint8_t sent[8];
    size_t sent_n;
    uint8_t source[8];
    size_t source_n;
    size_t source_at;
    uint32_t timeout;
    const cadb_cancel_t *cancel;
    bool zero_send;
    bool zero_receive;
    bool oversized_send;
    bool oversized_receive;
    cadb_err_t connect_result;
    cadb_err_t send_result;
    cadb_err_t receive_result;
    cadb_socket_t connect_handle;
} mock_t;

static cadb_err_t mconnect(void *v, const cadb_endpoint_t *e, uint32_t t,
                           const cadb_cancel_t *c, cadb_socket_t *h)
{
    mock_t *m = v;
    (void)e;
    m->timeout = t;
    m->cancel = c;
    *h = m->connect_handle;
    return m->connect_result;
}

static cadb_err_t msend(void *v, cadb_socket_t h, const uint8_t *b, size_t n,
                        uint32_t t, const cadb_cancel_t *c, size_t *out)
{
    mock_t *m = v;
    (void)h;
    m->send_calls++;
    m->timeout = t;
    m->cancel = c;
    if (m->send_result != CADB_OK) {
        return m->send_result;
    }
    if (m->zero_send) {
        *out = 0;
        return CADB_OK;
    }
    if (m->oversized_send) {
        *out = n + 1u;
        return CADB_OK;
    }
    *out = n > 2u ? 2u : n;
    memcpy(m->sent + m->sent_n, b, *out);
    m->sent_n += *out;
    return CADB_OK;
}

static cadb_err_t mrecv(void *v, cadb_socket_t h, uint8_t *b, size_t n,
                        uint32_t t, const cadb_cancel_t *c, size_t *out)
{
    mock_t *m = v;
    (void)h;
    m->recv_calls++;
    m->timeout = t;
    m->cancel = c;
    if (m->receive_result != CADB_OK) {
        return m->receive_result;
    }
    if (m->zero_receive) {
        *out = 0u;
        return CADB_OK;
    }
    if (m->oversized_receive) {
        *out = n + 1u;
        return CADB_OK;
    }
    *out = n > 1u ? 1u : n;
    if (*out > m->source_n - m->source_at) {
        *out = m->source_n - m->source_at;
    }
    if (*out > 0u) {
        memcpy(b, m->source + m->source_at, *out);
    }
    m->source_at += *out;
    return CADB_OK;
}

static void mclose(void *v, cadb_socket_t h)
{
    mock_t *m = v;
    (void)h;
    m->closes++;
}

static void test_short_io(void)
{
    mock_t m = {0};
    const cadb_net_ops_t ops = {mconnect, msend, mrecv, mclose, NULL};
    cadb_net_config_t c = {&ops, &m, 77u};
    cadb_net_t *n = NULL;
    cadb_cancel_t *cancel = NULL;
    uint8_t data[] = {1u, 2u, 3u, 4u};
    uint8_t out[4] = {0};

    assert(cadb_cancel_create(&cancel) == CADB_OK);
    assert(!cadb_cancel_is_triggered(cancel));
    assert(cadb_net_create(&c, &n) == CADB_OK);
    assert(cadb_net_send_all(n, 9, data, 4u, 0u, cancel) == CADB_OK);
    assert(m.sent_n == 4u && memcmp(m.sent, data, 4u) == 0 &&
           m.send_calls == 2u);

    memcpy(m.source, data, 4u);
    m.source_n = 4u;
    assert(cadb_net_receive_exact(n, 9, out, 4u, 0u, cancel) == CADB_OK);
    assert(memcmp(data, out, 4u) == 0 && m.recv_calls == 4u);
    assert(m.timeout == 77u && m.cancel == cancel);

    cadb_net_close(n, 9);
    assert(m.closes == 1u);
    cadb_net_destroy(n);
    cadb_cancel_destroy(cancel);
}

static void test_no_progress(void)
{
    mock_t m = {0};
    const cadb_net_ops_t ops = {mconnect, msend, mrecv, mclose, NULL};
    cadb_net_config_t c = {&ops, &m, 10u};
    cadb_net_t *n = NULL;
    uint8_t x = 1u;

    m.zero_send = true;
    assert(cadb_net_create(&c, &n) == CADB_OK);
    assert(cadb_net_send_all(n, 1, &x, 1u, 5u, NULL) == CADB_ERR_IO);
    m.zero_send = false;
    m.zero_receive = true;
    assert(cadb_net_receive_exact(n, 1, &x, 1u, 5u, NULL) == CADB_ERR_IO);
    cadb_net_destroy(n);
}

static void test_custom_callback_contracts(void)
{
    mock_t m = {0};
    const cadb_net_ops_t ops = {mconnect, msend, mrecv, mclose, NULL};
    cadb_net_config_t c = {&ops, &m, 10u};
    cadb_net_t *n = NULL;
    cadb_endpoint_t endpoint = {{0}, 5555u};
    cadb_socket_t handle = 123;
    uint8_t byte = 1u;

    m.connect_result = CADB_ERR_TIMEOUT;
    m.connect_handle = 9;
    assert(cadb_net_create(&c, &n) == CADB_OK);
    assert(cadb_net_connect(n, &endpoint, 10u, NULL, &handle) ==
           CADB_ERR_TIMEOUT);
    assert(handle == CADB_INVALID_SOCKET && m.closes == 1u);

    m.connect_result = CADB_OK;
    m.connect_handle = CADB_INVALID_SOCKET;
    assert(cadb_net_connect(n, &endpoint, 10u, NULL, &handle) == CADB_ERR_IO);
    assert(handle == CADB_INVALID_SOCKET);

    m.oversized_send = true;
    assert(cadb_net_send_all(n, 9, &byte, 1u, 10u, NULL) == CADB_ERR_IO);
    m.oversized_send = false;
    m.send_result = CADB_ERR_TIMEOUT;
    assert(cadb_net_send_all(n, 9, &byte, 1u, 10u, NULL) ==
           CADB_ERR_TIMEOUT);

    m.send_result = CADB_OK;
    m.oversized_receive = true;
    assert(cadb_net_receive_exact(n, 9, &byte, 1u, 10u, NULL) == CADB_ERR_IO);
    m.oversized_receive = false;
    m.receive_result = CADB_ERR_CANCELLED;
    assert(cadb_net_receive_exact(n, 9, &byte, 1u, 10u, NULL) ==
           CADB_ERR_CANCELLED);
    cadb_net_destroy(n);
}

static void test_pre_cancelled_io(void)
{
    mock_t m = {0};
    const cadb_net_ops_t ops = {mconnect, msend, mrecv, mclose, NULL};
    cadb_net_config_t c = {&ops, &m, 10u};
    cadb_net_t *n = NULL;
    cadb_cancel_t *cancel = NULL;
    uint8_t x = 1u;

    assert(cadb_cancel_create(&cancel) == CADB_OK);
    cadb_cancel_trigger(cancel);
    assert(cadb_cancel_is_triggered(cancel));
    assert(cadb_net_create(&c, &n) == CADB_OK);
    assert(cadb_net_send_all(n, 1, &x, 1u, 5u, cancel) == CADB_ERR_CANCELLED);
    assert(m.send_calls == 0u);

    cadb_cancel_reset(cancel);
    assert(!cadb_cancel_is_triggered(cancel));
    cadb_net_destroy(n);
    cadb_cancel_destroy(cancel);
}

static void test_missing_tls_hook(void)
{
    mock_t m = {0};
    const cadb_net_ops_t ops = {mconnect, msend, mrecv, mclose, NULL};
    cadb_net_config_t c = {&ops, &m, 10u};
    cadb_net_t *n = NULL;

    assert(cadb_net_create(&c, &n) == CADB_OK);
    assert(cadb_net_start_tls(n, 1, 10u, NULL) == CADB_ERR_NOT_SUPPORTED);
    assert(m.send_calls == 0u && m.recv_calls == 0u);
    cadb_net_destroy(n);
}

int main(void)
{
    test_short_io();
    test_no_progress();
    test_custom_callback_contracts();
    test_pre_cancelled_io();
    test_missing_tls_hook();
    puts("Net abstraction tests passed");
    return 0;
}

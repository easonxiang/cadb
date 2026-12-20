/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/discovery.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct scan_mock {
    unsigned close_count;
    unsigned found_count;
    unsigned connect_count;
    unsigned duplicate_count;
    bool cancel_on_connect;
    cadb_cancel_t *cancel_token;
    char last_found_host[sizeof(((cadb_endpoint_t *)0)->host)];
} scan_mock_t;

static cadb_err_t mock_connect(void *context, const cadb_endpoint_t *endpoint,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *out_handle)
{
    scan_mock_t *mock = context;
    (void)timeout_ms;
    (void)cancel;
    mock->connect_count++;
    if (mock->cancel_on_connect) {
        mock->cancel_on_connect = false;
        cadb_cancel_trigger(mock->cancel_token);
        return CADB_ERR_CANCELLED;
    }
    if (strcmp(endpoint->host, "10.0.0.2") != 0) {
        return CADB_ERR_IO;
    }
    *out_handle = 2;
    return CADB_OK;
}

static cadb_err_t mock_send(void *context, cadb_socket_t handle,
                            const uint8_t *data, size_t length,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            size_t *out_sent)
{
    (void)context;
    (void)handle;
    (void)data;
    (void)length;
    (void)timeout_ms;
    (void)cancel;
    (void)out_sent;
    return CADB_ERR_IO;
}

static cadb_err_t mock_receive(void *context, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               size_t *out_received)
{
    (void)context;
    (void)handle;
    (void)buffer;
    (void)capacity;
    (void)timeout_ms;
    (void)cancel;
    (void)out_received;
    return CADB_ERR_IO;
}

static void mock_close(void *context, cadb_socket_t handle)
{
    scan_mock_t *mock = context;
    assert(handle == 2);
    mock->close_count++;
}

static cadb_err_t on_found(void *context, const cadb_device_info_t *device)
{
    scan_mock_t *mock = context;
    assert(device->kind == CADB_DEVICE_KIND_GENERIC_LAN);
    assert(device->state == CADB_DEVICE_DISCONNECTED);
    assert(strcmp(device->endpoint.host, "10.0.0.2") == 0);
    assert(device->endpoint.port == 5555u);
    if (strcmp(mock->last_found_host, device->endpoint.host) == 0) {
        mock->duplicate_count++;
    }
    (void)snprintf(mock->last_found_host, sizeof(mock->last_found_host), "%s",
                   device->endpoint.host);
    mock->found_count++;
    return CADB_OK;
}

static void test_invalid_prefixes_are_rejected(void)
{
    static const char *const invalid_prefixes[] = {
        "", "10", "10.0", "10.0.0.1", "256.0.0", "10.999.0",
        "10..0", "10.0.", ".10.0", "010.0.0", "10.00.0",
        "10.0.0/24", "10.0.-1", "10.0.0x",
    };
    scan_mock_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t config = {&ops, &mock, 100u};
    cadb_discovery_options_t options = {"10.0.0", 1u, 1u, 5555u, 100u};
    cadb_net_t *net = NULL;
    size_t i;

    assert(cadb_net_create(&config, &net) == CADB_OK);
    for (i = 0u; i < sizeof(invalid_prefixes) / sizeof(invalid_prefixes[0]);
         ++i) {
        options.ipv4_subnet_prefix = invalid_prefixes[i];
        assert(cadb_discover_ipv4_range(net, &options, on_found, &mock, NULL) ==
               CADB_ERR_INVALID_ARGUMENT);
    }
    assert(mock.connect_count == 0u);
    cadb_net_destroy(net);
}

static cadb_err_t on_found_error(void *context,
                                const cadb_device_info_t *device)
{
    scan_mock_t *mock = context;
    (void)device;
    mock->found_count++;
    return CADB_ERR_IO;
}

static void test_callback_error_stops_scan(void)
{
    scan_mock_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t config = {&ops, &mock, 100u};
    cadb_discovery_options_t options = {"10.0.0", 1u, 3u, 5555u, 100u};
    cadb_net_t *net = NULL;

    assert(cadb_net_create(&config, &net) == CADB_OK);
    assert(cadb_discover_ipv4_range(net, &options, on_found_error, &mock,
                                    NULL) == CADB_ERR_IO);
    assert(mock.connect_count == 2u);
    assert(mock.found_count == 1u && mock.close_count == 1u);
    cadb_net_destroy(net);
}

static void test_cancel_during_connect_stops_scan(void)
{
    scan_mock_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t config = {&ops, &mock, 100u};
    cadb_discovery_options_t options = {"10.0.0", 1u, 3u, 5555u, 100u};
    cadb_net_t *net = NULL;
    cadb_cancel_t *cancel = NULL;

    assert(cadb_cancel_create(&cancel) == CADB_OK);
    mock.cancel_token = cancel;
    mock.cancel_on_connect = true;
    assert(cadb_net_create(&config, &net) == CADB_OK);
    assert(cadb_discover_ipv4_range(net, &options, on_found, &mock, cancel) ==
           CADB_ERR_CANCELLED);
    assert(mock.connect_count == 1u);
    assert(mock.found_count == 0u && mock.close_count == 0u);
    cadb_net_destroy(net);
    cadb_cancel_destroy(cancel);
}

int main(void)
{
    scan_mock_t mock = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t config = {&ops, &mock, 100u};
    cadb_discovery_options_t options = {"10.0.0", 1u, 3u, 5555u, 100u};
    cadb_net_t *net = NULL;
    cadb_cancel_t *cancel = NULL;

    assert(cadb_cancel_create(&cancel) == CADB_OK);
    assert(cadb_net_create(&config, &net) == CADB_OK);
    assert(cadb_discover_ipv4_range(net, &options, on_found, &mock, cancel) ==
           CADB_OK);
    assert(mock.found_count == 1u && mock.close_count == 1u);
    assert(mock.duplicate_count == 0u);

    cadb_cancel_trigger(cancel);
    assert(cadb_discover_ipv4_range(net, &options, on_found, &mock, cancel) ==
           CADB_ERR_CANCELLED);
    assert(mock.found_count == 1u && mock.close_count == 1u);

    cadb_net_destroy(net);
    cadb_cancel_destroy(cancel);
    test_invalid_prefixes_are_rejected();
    test_callback_error_stops_scan();
    test_cancel_during_connect_stops_scan();
    puts("IPv4 ADB discovery tests passed");
    return 0;
}

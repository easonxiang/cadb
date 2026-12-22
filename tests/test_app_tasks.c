/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/cadb.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PEER_CAPACITY (512u * 1024u)

typedef struct mock_peer {
    uint8_t response[PEER_CAPACITY];
    size_t response_length;
    size_t response_offset;
    uint32_t remote_id;
    unsigned int scenario;
    unsigned int opened;
    char last_command[512];
    uint8_t generated[256u * 1024u];
    uint8_t outgoing[64u * 1024u];
    size_t outgoing_length;
} mock_peer_t;

typedef struct update_observer {
    unsigned int calls;
    cadb_task_kind_t last_kind;
    cadb_task_state_t last_state;
} update_observer_t;

static void observe_task(void *context, const cadb_task_info_t *task)
{
    update_observer_t *observer = context;
    ++observer->calls;
    observer->last_kind = task->kind;
    observer->last_state = task->state;
}

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void queue_packet(mock_peer_t *peer, uint32_t command, uint32_t arg0,
                         uint32_t arg1, const uint8_t *payload, uint32_t length)
{
    cadb_packet_t packet = {command, arg0, arg1, payload, length, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    assert(peer->response_length + sizeof(header) + length <=
           sizeof(peer->response));
    assert(cadb_encode_header(&packet, header) == CADB_OK);
    memcpy(peer->response + peer->response_length, header, sizeof(header));
    peer->response_length += sizeof(header);
    if (length != 0u) {
        memcpy(peer->response + peer->response_length, payload, length);
        peer->response_length += length;
    }
}

static void queue_shell_record(mock_peer_t *peer, uint32_t remote,
                               uint32_t local, uint8_t id,
                               const uint8_t *data, size_t length)
{
    size_t offset = 0u;
    while (offset < length || (length == 0u && offset == 0u)) {
        uint8_t record[4096];
        size_t chunk = length - offset;
        if (chunk > sizeof(record) - 5u) chunk = sizeof(record) - 5u;
        record[0] = id;
        put_le32(record + 1u, (uint32_t)chunk);
        if (chunk != 0u) memcpy(record + 5u, data + offset, chunk);
        queue_packet(peer, CADB_CMD_WRTE, remote, local, record,
                     (uint32_t)(5u + chunk));
        offset += chunk;
        if (length == 0u) break;
    }
}

static cadb_err_t unused_sign(void *c, const uint8_t *n, size_t nl, uint8_t *s,
                              size_t sc, size_t *sl)
{
    (void)c; (void)n; (void)nl; (void)s; (void)sc; (void)sl;
    return CADB_ERR_AUTH;
}

static cadb_err_t unused_key(void *c, uint8_t *p, size_t cap, size_t *len)
{
    (void)c; (void)p; (void)cap; (void)len;
    return CADB_ERR_AUTH;
}

static cadb_err_t mock_connect(void *c, const cadb_endpoint_t *e,
                               uint32_t t, const cadb_cancel_t *cancel,
                               cadb_socket_t *h)
{
    (void)c; (void)e; (void)t; (void)cancel;
    *h = 1;
    return CADB_OK;
}

static size_t shell_stdout(mock_peer_t *peer, const char *cmd,
                           const uint8_t **out)
{
    static const char all[] =
        "package:com.example.tv versionCode:42\n"
        "package:com.android.tv versionCode:7\n";
    static const char all_users[] =
        "package:com.example.tv versionCode:42\n"
        "package:com.android.tv versionCode:7\n"
        "package:com.weenas.castbay.qa versionCode:11\n";
    static const char system[] = "package:com.android.tv\n";
    static const char enabled[] =
        "package:com.example.tv\npackage:com.android.tv\n";
    static const char empty[] = "";
    static const char malformed[] = "not-a-package-line\n";
    static const char disabled[] = "Package com.example.tv new state: disabled-user\n";
    static const char failure[] = "Failure [device policy rejected request]\n";
    static const char metrics_full[] =
        "--CADB_STAT--\n"
        "cpu  1000 100 500 8400 100 0 0 0 0 0\n"
        "cpu0 500 50 250 4200 50 0 0 0 0 0\n"
        "cpu1 500 50 250 4200 50 0 0 0 0 0\n"
        "--CADB_MEM--\n"
        "MemTotal:        3027540 kB\n"
        "MemFree:          129152 kB\n"
        "MemAvailable:    1308948 kB\n"
        "--CADB_NET--\n"
        "    lo:  1000    10    0 0 0 0 0 0  1000 10 0 0 0 0 0 0\n"
        "  eth0: 138722239 213212 0 0 0 0 0 0 70504904 271917 0 0 0 0 0 0\n"
        "--CADB_UP--\n"
        "37055.97 125343.43\n"
        "--CADB_DF--\n"
        "Filesystem            1K-blocks    Used Available Use% Mounted on\n"
        "/dev/block/mmcblk0p50  19266428 4595044  14523928  25% /data/user/0\n"
        "--CADB_BAT--\n"
        "  AC powered: false\n"
        "  USB powered: true\n"
        "  status: 2\n"
        "  present: true\n"
        "  level: 85\n"
        "--CADB_BUILD--\n"
        "BRAVIA_VH22_M_CN-user 12 STT2.220315.001\n";
    static const char metrics_partial[] =
        "--CADB_STAT--\n"
        "cpu  bad\n"
        "--CADB_MEM--\n"
        "MemTotal:        2048000 kB\n"
        "MemFree:          512000 kB\n"
        "--CADB_BAT--\n"
        "  AC powered: true\n"
        "  present: false\n"
        "  level: 100\n"
        "--CADB_BUILD--\n\n";
    size_t n = 0u;

    if (peer->scenario == 10u && strstr(cmd, "--CADB_STAT--") != NULL) {
        *out = (const uint8_t *)metrics_full;
        return sizeof(metrics_full) - 1u;
    }
    if (peer->scenario == 11u && strstr(cmd, "--CADB_STAT--") != NULL) {
        *out = (const uint8_t *)metrics_partial;
        return sizeof(metrics_partial) - 1u;
    }

    if (peer->scenario == 1u) {
        *out = (const uint8_t *)empty;
        return 0u;
    }
    if (peer->scenario == 2u && strstr(cmd, "--show-versioncode") != NULL) {
        n = 0u;
        for (unsigned int i = 0; i < 3000u; ++i) {
            n += (size_t)snprintf((char *)peer->generated + n,
                                  sizeof(peer->generated) - n,
                                  "package:com.example.app%03u versionCode:%u\n",
                                  i, i + 1u);
        }
        *out = peer->generated;
        return n;
    }
    if (peer->scenario == 3u && strstr(cmd, "--show-versioncode") != NULL) {
        *out = (const uint8_t *)malformed;
        return sizeof(malformed) - 1u;
    }
    if (strstr(cmd, "list packages") != NULL && strstr(cmd, " -s") != NULL) {
        *out = (const uint8_t *)system;
        return sizeof(system) - 1u;
    }
    if (strstr(cmd, "list packages") != NULL && strstr(cmd, " -e") != NULL) {
        *out = (const uint8_t *)enabled;
        return sizeof(enabled) - 1u;
    }
    if (strstr(cmd, "list packages") != NULL) {
        if (strstr(cmd, "--user 0") == NULL) {
            *out = (const uint8_t *)all_users;
            return sizeof(all_users) - 1u;
        }
        *out = (const uint8_t *)all;
        return sizeof(all) - 1u;
    }
    if (peer->scenario == 4u && strstr(cmd, "disable-user") != NULL) {
        *out = (const uint8_t *)failure;
        return sizeof(failure) - 1u;
    }
    if (strstr(cmd, "disable-user") != NULL) {
        *out = (const uint8_t *)disabled;
        return sizeof(disabled) - 1u;
    }
    if (peer->scenario == 4u && strstr(cmd, "uninstall") != NULL) {
        return 0u;
    }
    *out = (const uint8_t *)empty;
    return 0u;
}

static cadb_err_t mock_send(void *context, cadb_socket_t handle,
                            const uint8_t *data, size_t length,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            size_t *out_sent)
{
    mock_peer_t *peer = context;
    cadb_packet_t packet;
    size_t offset = 0u;
    (void)handle; (void)timeout_ms; (void)cancel;
    *out_sent = length;
    if (length > sizeof(peer->outgoing) - peer->outgoing_length) {
        return CADB_ERR_IO;
    }
    memcpy(peer->outgoing + peer->outgoing_length, data, length);
    peer->outgoing_length += length;
    while (peer->outgoing_length - offset >= CADB_HEADER_SIZE) {
        if (cadb_decode_header(peer->outgoing + offset, &packet) != CADB_OK) {
            return CADB_ERR_PROTOCOL;
        }
        size_t frame_length = CADB_HEADER_SIZE + packet.payload_length;
        if (peer->outgoing_length - offset < frame_length) break;
        packet.payload = peer->outgoing + offset + CADB_HEADER_SIZE;
        if (packet.command == CADB_CMD_CNXN) {
        queue_packet(peer, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u, NULL, 0u);
        } else if (packet.command == CADB_CMD_OPEN) {
        uint32_t remote = ++peer->remote_id;
        uint8_t exit_code = 0u;
        const uint8_t *stdout_data = NULL;
        size_t stdout_length;
        static const uint8_t stderr_data[] = "Permission denied by device\n";
        ++peer->opened;
        size_t service_length = packet.payload_length;
        char service_text[512];
        if (service_length >= sizeof(service_text)) return CADB_ERR_PROTOCOL;
        memcpy(service_text, packet.payload, service_length);
        service_text[service_length] = '\0';
        const char *service = service_text;
        const char *command = strstr(service, "shell,v2:");
        peer->last_command[0] = '\0';
        if (strcmp(service, "localabstract:crossadb_mirror") == 0) {
            static const uint8_t mirror_stream[] = {
                'C', 'M', 'I', 'R', 0x05, 0x00, 0x02, 0xD0,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x64,
                0x80, 0x00, 0x00, 0x04,
                0x00, 0x00, 0x00, 0x01,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC8,
                0x40, 0x00, 0x00, 0x05,
                0x00, 0x00, 0x00, 0x01, 0x65
            };
            static const uint8_t bad_mirror[] = {'B', 'A', 'D', '!', 0x05, 0x00, 0x02, 0xD0};
            queue_packet(peer, CADB_CMD_OKAY, remote, packet.arg0, NULL, 0u);
            if (peer->scenario == 12u) {
                queue_packet(peer, CADB_CMD_WRTE, remote, packet.arg0,
                             mirror_stream, sizeof(mirror_stream));
            } else {
                queue_packet(peer, CADB_CMD_WRTE, remote, packet.arg0,
                             bad_mirror, sizeof(bad_mirror));
            }
            queue_packet(peer, CADB_CMD_CLSE, remote, packet.arg0, NULL, 0u);
        } else {
        if (command != NULL) {
            command += strlen("shell,v2:");
            size_t copy = service_length - (size_t)(command - service);
            if (copy >= sizeof(peer->last_command)) copy = sizeof(peer->last_command) - 1u;
            memcpy(peer->last_command, command, copy);
            peer->last_command[copy] = '\0';
        }
        stdout_length = shell_stdout(peer, peer->last_command, &stdout_data);
        if (peer->scenario == 4u && strstr(peer->last_command, "disable-user") != NULL) {
            exit_code = 1u;
        }
        queue_packet(peer, CADB_CMD_OKAY, remote, packet.arg0, NULL, 0u);
        if (stdout_length != 0u) {
            queue_shell_record(peer, remote, packet.arg0, 1u, stdout_data,
                               stdout_length);
        }
        if (peer->scenario == 4u &&
            strstr(peer->last_command, "disable-user") != NULL) {
            queue_shell_record(peer, remote, packet.arg0, 2u, stderr_data,
                               sizeof(stderr_data) - 1u);
        }
        queue_shell_record(peer, remote, packet.arg0, 3u, &exit_code, 1u);
        queue_packet(peer, CADB_CMD_CLSE, remote, packet.arg0, NULL, 0u);
        }
        }
        offset += frame_length;
    }
    if (offset != 0u) {
        memmove(peer->outgoing, peer->outgoing + offset,
                peer->outgoing_length - offset);
        peer->outgoing_length -= offset;
    }
    return CADB_OK;
}

static cadb_err_t mock_receive(void *context, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               size_t *out_received)
{
    mock_peer_t *peer = context;
    size_t available = peer->response_length - peer->response_offset;
    size_t count = available < capacity ? available : capacity;
    (void)handle; (void)timeout_ms;
    if (peer->scenario == 5u) return CADB_ERR_IO;
    if (peer->scenario == 6u) return CADB_ERR_TIMEOUT;
    if (cancel != NULL && cadb_cancel_is_triggered(cancel)) return CADB_ERR_CANCELLED;
    if (count == 0u) return CADB_ERR_IO;
    memcpy(buffer, peer->response + peer->response_offset, count);
    peer->response_offset += count;
    *out_received = count;
    if (peer->response_offset == peer->response_length) {
        peer->response_offset = 0u;
        peer->response_length = 0u;
    }
    return CADB_OK;
}

static void mock_close(void *context, cadb_socket_t handle)
{
    (void)context; (void)handle;
}

int main(void)
{
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close, NULL};
    static mock_peer_t peer; /* ~832 KiB: exceeds default Windows stack */
    cadb_net_config_t net_config = {&ops, &peer, 100u};
    cadb_net_t *net = NULL;
    cadb_endpoint_t endpoint = {{0}, 5555u};
    cadb_config_t adb_config = {0};
    cadb_t *adb = NULL;
    cadb_task_config_t task_config = {0};
    cadb_task_runner_t *runner = NULL;
    cadb_task_info_t task = {0};
    update_observer_t observer = {0};
    cadb_app_info_t apps[8];
    cadb_app_query_t query = {NULL, CADB_APP_FILTER_ALL, 0u};
    size_t count = 0u;
    bool truncated = false;
    cadb_app_operation_t operation = {"com.example.tv", false};
    char stdout_text[64], stderr_text[64];
    cadb_task_command_output_t output = {{stdout_text, sizeof(stdout_text), 0u, false},
                                         {stderr_text, sizeof(stderr_text), 0u, false}, -1};
    cadb_cancel_t *cancel = NULL;

    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    assert(cadb_net_connect(net, &endpoint, 100u, NULL,
                            &adb_config.socket_handle) == CADB_OK);
    adb_config.net = net;
    adb_config.auth.sign = unused_sign;
    adb_config.auth.get_public_key = unused_key;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    task_config.adb = adb;
    task_config.progress_context = &observer;
    task_config.update = observe_task;
    assert(cadb_task_runner_create(&task_config, &runner) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);

    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_OK);
    assert(count == 2u && !truncated && task.kind == CADB_TASK_QUERY_APPS);
    assert(strstr(peer.last_command, "--user 0") != NULL);
    assert(observer.calls >= 2u && observer.last_kind == CADB_TASK_QUERY_APPS &&
           observer.last_state == CADB_TASK_SUCCEEDED);
    assert(strcmp(apps[0].package_name, "com.example.tv") == 0);
    assert(apps[0].version_code == 42u);
    assert((apps[0].available_fields & CADB_APP_FIELD_VERSION_NAME) == 0u);
    assert(apps[0].is_enabled && !apps[0].is_system_app);
    assert(apps[1].is_system_app && apps[1].is_enabled);

    query.system_filter = CADB_APP_FILTER_SYSTEM_ONLY;
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_OK);
    assert(count == 1u && apps[0].is_system_app);
    query.system_filter = CADB_APP_FILTER_USER_ONLY;
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_OK);
    assert(count == 1u && !apps[0].is_system_app);
    query.system_filter = CADB_APP_FILTER_ALL;

    query.keyword = "bad;command";
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_ERR_INVALID_ARGUMENT);
    query.keyword = NULL;
    operation.package_name = "com.bad;id";
    unsigned int opened_before = peer.opened;
    assert(cadb_task_disable_app(runner, &operation, &output, NULL, &task) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(peer.opened == opened_before);

    operation.package_name = "com.android.tv";
    assert(cadb_task_uninstall_app(runner, &operation, &output, NULL, &task) ==
           CADB_ERR_PERMISSION_DENIED);
    assert(task.state == CADB_TASK_FAILED && output.exit_code == -1);
    operation.allow_system_apps = true;
    assert(cadb_task_disable_app(runner, &operation, &output, NULL, &task) ==
           CADB_OK);
    assert(strstr(peer.last_command, "com.android.tv") != NULL);

    operation.package_name = "com.example.tv";
    operation.allow_system_apps = false;
    assert(cadb_task_uninstall_app(runner, &operation, &output, NULL, &task) ==
           CADB_OK);
    assert(task.kind == CADB_TASK_UNINSTALL_APP &&
           task.state == CADB_TASK_SUCCEEDED);
    assert(strstr(peer.last_command, "pm uninstall --user 0") == peer.last_command);
    assert(cadb_task_enable_app(runner, &operation, &output, NULL, &task) ==
           CADB_OK);
    assert(task.kind == CADB_TASK_ENABLE_APP &&
           strstr(peer.last_command, "pm enable --user 0") == peer.last_command);
    assert(cadb_task_disable_app(runner, &operation, &output, NULL, &task) ==
           CADB_OK);
    assert(task.kind == CADB_TASK_DISABLE_APP && task.state == CADB_TASK_SUCCEEDED);
    assert(observer.last_kind == CADB_TASK_DISABLE_APP &&
           observer.last_state == CADB_TASK_SUCCEEDED);
    assert(strstr(peer.last_command, "com.example.tv") != NULL);
    assert(strstr(stdout_text, "disabled-user") != NULL);

    peer.scenario = 4u;
    assert(cadb_task_disable_app(runner, &operation, &output, NULL, &task) ==
           CADB_ERR_COMMAND_FAILED);
    assert(output.exit_code == 1 && task.result == CADB_ERR_COMMAND_FAILED);
    assert(strstr(stdout_text, "device policy rejected") != NULL);
    assert(strstr(stderr_text, "Permission denied") != NULL);

    peer.scenario = 0u;
    assert(cadb_task_launch_app(runner, &operation, &output, NULL, &task) ==
           CADB_OK);
    assert(task.kind == CADB_TASK_LAUNCH_APP &&
           strstr(peer.last_command, "monkey -p com.example.tv") ==
               peer.last_command);
    assert(cadb_task_force_stop_app(runner, &operation, &output, NULL, &task) ==
           CADB_OK);
    assert(task.kind == CADB_TASK_FORCE_STOP_APP &&
           strstr(peer.last_command, "am force-stop --user 0 com.example.tv") ==
               peer.last_command);
    assert(cadb_task_clear_app_cache(runner, &operation, &output, NULL,
                                     &task) == CADB_OK);
    assert(task.kind == CADB_TASK_CLEAR_APP_CACHE &&
           strstr(peer.last_command, "pm clear --cache-only com.example.tv") ==
               peer.last_command);
    operation.allow_system_apps = false;
    operation.package_name = "com.android.tv";
    assert(cadb_task_clear_app_data(runner, &operation, &output, NULL, &task) ==
           CADB_ERR_PERMISSION_DENIED);
    operation.package_name = "com.example.tv";
    assert(cadb_task_clear_app_data(runner, &operation, &output, NULL, &task) ==
           CADB_OK);
    assert(task.kind == CADB_TASK_CLEAR_APP_DATA &&
           strstr(peer.last_command, "pm clear --user 0 com.example.tv") ==
               peer.last_command);
    operation.package_name = "com.bad;id";
    assert(cadb_task_launch_app(runner, &operation, &output, NULL, &task) ==
           CADB_ERR_INVALID_ARGUMENT);

    cadb_device_metrics_v1_t metrics = {0};
    metrics.struct_size = (uint32_t)sizeof(metrics);
    assert(cadb_task_query_metrics_v1(runner, NULL, &metrics, &task) == CADB_OK);
    assert(task.kind == CADB_TASK_QUERY_METRICS_V1 &&
           !metrics.cpu_available && !metrics.mem_available);

    peer.scenario = 10u;
    assert(cadb_task_query_metrics_v1(runner, NULL, &metrics, &task) == CADB_OK);
    assert(metrics.cpu_available && metrics.cpu_core_count == 2u &&
           metrics.cpu_total_ticks == 10100u && metrics.cpu_idle_ticks == 8500u);
    assert(metrics.mem_available && metrics.mem_total_kib == 3027540u &&
           metrics.mem_available_kib == 1308948u);
    assert(metrics.net_available && metrics.net_rx_bytes == 138722239u &&
           metrics.net_tx_bytes == 70504904u);
    assert(metrics.storage_available && metrics.storage_total_kib == 19266428u &&
           metrics.storage_available_kib == 14523928u);
    assert(metrics.battery_available && metrics.battery_level == 85u &&
           metrics.battery_usb_powered && !metrics.battery_ac_powered);
    assert(metrics.uptime_available && metrics.uptime_seconds > 37055.0);
    assert(metrics.build_id_available &&
           strstr(metrics.build_id, "BRAVIA_VH22_M_CN") != NULL);

    peer.scenario = 11u;
    assert(cadb_task_query_metrics_v1(runner, NULL, &metrics, &task) == CADB_OK);
    assert(!metrics.cpu_available);
    assert(metrics.mem_available && metrics.mem_available_kib == 512000u);
    assert(!metrics.battery_available && !metrics.net_available &&
           !metrics.storage_available && !metrics.build_id_available);

    peer.scenario = 1u;
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_OK);
    assert(count == 0u && !truncated);

    peer.scenario = 2u;
    query.max_results = 2u;
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_OK);
    assert(count == 2u && truncated);

    peer.scenario = 3u;
    query.max_results = 0u;
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_ERR_PROTOCOL);

    peer.scenario = 2u;
    query.keyword = NULL;
    query.max_results = CADB_APP_QUERY_MAX_LIMIT;
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_OK);
    assert(truncated && count == 8u);

    peer.scenario = 5u;
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_ERR_IO);
    peer.scenario = 6u;
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                NULL, &task) == CADB_ERR_TIMEOUT);

    peer.scenario = 0u;
    assert(cadb_cancel_create(&cancel) == CADB_OK);
    cadb_cancel_trigger(cancel);
    assert(cadb_task_query_apps(runner, &query, apps, 8u, &count, &truncated,
                                cancel, &task) == CADB_ERR_CANCELLED);
    assert(task.state == CADB_TASK_CANCELLED);
    cadb_cancel_destroy(cancel);

    /* Mirror framing tests */
    {
        cadb_stream_t *mstream = NULL;
        cadb_mirror_header_t mhdr = {0};
        cadb_mirror_frame_t mframe = {0};
        uint8_t mpayload[16] = {0};

        peer.scenario = 12u;
        assert(cadb_open_stream(adb, "localabstract:crossadb_mirror", NULL, &mstream) == CADB_OK);
        assert(cadb_mirror_read_header(mstream, &mhdr, NULL) == CADB_OK);
        assert(mhdr.width == 1280u && mhdr.height == 720u);
        assert(cadb_mirror_read_frame(mstream, mpayload, sizeof(mpayload), &mframe, NULL) == CADB_OK);
        assert(mframe.pts_us == 100u && mframe.is_config && !mframe.is_keyframe && mframe.payload_size == 4u);
        assert(cadb_mirror_read_frame(mstream, mpayload, 2u, &mframe, NULL) == CADB_ERR_NO_MEMORY);
        assert(mframe.payload_size == 5u);
        cadb_stream_close(mstream);

        peer.scenario = 13u;
        assert(cadb_open_stream(adb, "localabstract:crossadb_mirror", NULL, &mstream) == CADB_OK);
        assert(cadb_mirror_read_header(mstream, &mhdr, NULL) == CADB_ERR_PROTOCOL);
        cadb_stream_close(mstream);
    }

    cadb_task_runner_destroy(runner);
    cadb_destroy(adb);
    cadb_net_destroy(net);
    puts("app task tests passed");
    return 0;
}

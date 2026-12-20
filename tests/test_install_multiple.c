/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#define _POSIX_C_SOURCE 200809L
#include "cadb/sync.h"
#include "cadb/task.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct mock_peer {
    uint8_t incoming[131072];
    size_t incoming_length;
    size_t incoming_offset;
    uint8_t sync_record[70000];
    size_t sync_length;
    size_t total_data_bytes;
    uint32_t local_id;
    uint32_t remote_id;
    uint32_t pending_payload_length;
    uint32_t pending_command;
    uint32_t pending_arg0;
    char service[1024];
    size_t service_length;
    char install_service[1024];
    size_t install_attempts;
    uint64_t current_file_bytes;
    size_t progress_calls;
    uint64_t progress_id;
    cadb_progress_t last_progress;
    uint64_t cancel_after_bytes;
    uint32_t install_exit_code;
    uint32_t cleanup_exit_code;
    size_t cleanup_attempts;
    cadb_task_kind_t task_kinds[16];
    cadb_task_stage_t task_stages[16];
    cadb_task_state_t task_states[16];
    size_t task_update_count;
} mock_peer_t;

static void queue_packet(mock_peer_t *peer, uint32_t command, uint32_t arg0,
                         uint32_t arg1, const uint8_t *payload, uint32_t length)
{
    cadb_packet_t packet = {command, arg0, arg1, payload, length, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    assert(peer->incoming_length + sizeof(header) + length <=
           sizeof(peer->incoming));
    assert(cadb_encode_header(&packet, header) == CADB_OK);
    memcpy(peer->incoming + peer->incoming_length, header, sizeof(header));
    peer->incoming_length += sizeof(header);
    if (length > 0u) {
        memcpy(peer->incoming + peer->incoming_length, payload, length);
        peer->incoming_length += length;
    }
}

static cadb_err_t mock_connect(void *context, const cadb_endpoint_t *endpoint,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *out_handle)
{
    (void)context;
    (void)endpoint;
    (void)timeout_ms;
    (void)cancel;
    *out_handle = 1;
    return CADB_OK;
}

static void consume_sync_records(mock_peer_t *peer)
{
    while (peer->sync_length >= 8u) {
        uint32_t length = (uint32_t)peer->sync_record[4] |
                          ((uint32_t)peer->sync_record[5] << 8) |
                          ((uint32_t)peer->sync_record[6] << 16) |
                          ((uint32_t)peer->sync_record[7] << 24);
        size_t record_length = memcmp(peer->sync_record, "DONE", 4) == 0
                                   ? 8u
                                   : 8u + (size_t)length;

        assert(record_length <= sizeof(peer->sync_record));
        if (peer->sync_length < record_length) {
            return;
        }
        if (memcmp(peer->sync_record, "DATA", 4) == 0) {
            peer->total_data_bytes += length;
            peer->current_file_bytes += length;
        } else if (memcmp(peer->sync_record, "DONE", 4) == 0) {
            static const uint8_t reply[8] = {'O', 'K', 'A', 'Y', 0, 0, 0, 0};

            assert(length == (uint32_t)peer->current_file_bytes);
            queue_packet(peer, CADB_CMD_WRTE, peer->remote_id, peer->local_id,
                         reply, sizeof(reply));
            peer->current_file_bytes = 0u;
        }
        memmove(peer->sync_record, peer->sync_record + record_length,
                peer->sync_length - record_length);
        peer->sync_length -= record_length;
    }
}

static void queue_shell_result(mock_peer_t *peer, uint32_t remote_id,
                               uint32_t local_id, uint32_t exit_code,
                               const char *output)
{
    size_t output_length = output != NULL ? strlen(output) : 0u;
    uint8_t record[5u + 64u];
    uint8_t exit_record[6] = {3u, 1u, 0u, 0u, 0u, 0u};

    assert(output_length <= 64u);
    if (output_length > 0u) {
        record[0] = 1u;
        record[1] = (uint8_t)output_length;
        record[2] = (uint8_t)(output_length >> 8);
        record[3] = (uint8_t)(output_length >> 16);
        record[4] = (uint8_t)(output_length >> 24);
        memcpy(record + 5u, output, output_length);
        queue_packet(peer, CADB_CMD_WRTE, remote_id, local_id, record,
                     (uint32_t)(5u + output_length));
    }
    exit_record[5] = (uint8_t)exit_code;
    queue_packet(peer, CADB_CMD_WRTE, remote_id, local_id, exit_record,
                 sizeof(exit_record));
    queue_packet(peer, CADB_CMD_CLSE, remote_id, local_id, NULL, 0u);
}

static void complete_open(mock_peer_t *peer, uint32_t local_id)
{
    peer->local_id = local_id;
    peer->remote_id++;
    queue_packet(peer, CADB_CMD_OKAY, peer->remote_id, peer->local_id, NULL,
                 0u);
    peer->service[peer->service_length] = '\0';
    if (strcmp(peer->service, "sync:") == 0) {
        peer->current_file_bytes = 0u;
    } else if (strncmp(peer->service, "shell,v2:pm install", 19u) == 0) {
        peer->install_attempts++;
        (void)snprintf(peer->install_service, sizeof(peer->install_service),
                       "%s", peer->service);
        queue_shell_result(peer, peer->remote_id, peer->local_id,
                           peer->install_exit_code,
                           peer->install_exit_code == 0u ? "Success\n"
                                                          : "Failure\n");
    } else if (strncmp(peer->service, "shell,v2:rm -f -- ", 18u) == 0) {
        peer->cleanup_attempts++;
        queue_shell_result(peer, peer->remote_id, peer->local_id,
                           peer->cleanup_exit_code, NULL);
    } else if (strncmp(peer->service, "shell:", 6u) == 0) {
        queue_packet(peer, CADB_CMD_CLSE, peer->remote_id, peer->local_id,
                     NULL, 0u);
    }
}

static cadb_err_t capture_progress(void *context, uint64_t task_id,
                                   const cadb_progress_t *progress)
{
    mock_peer_t *peer = context;

    peer->progress_calls++;
    peer->progress_id = task_id;
    peer->last_progress = *progress;
    if (peer->cancel_after_bytes > 0u &&
        progress->completed_bytes > peer->cancel_after_bytes) {
        return CADB_ERR_CANCELLED;
    }
    return CADB_OK;
}

static void capture_update(void *context, const cadb_task_info_t *task)
{
    mock_peer_t *peer = context;
    size_t index = peer->task_update_count;

    assert(index < sizeof(peer->task_stages) / sizeof(peer->task_stages[0]));
    peer->task_kinds[index] = task->kind;
    peer->task_stages[index] = task->stage;
    peer->task_states[index] = task->state;
    peer->task_update_count++;
}

static cadb_err_t mock_send(void *context, cadb_socket_t handle,
                            const uint8_t *data, size_t length,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            size_t *out_sent)
{
    mock_peer_t *peer = context;
    cadb_packet_t packet;
    (void)handle;
    (void)timeout_ms;
    (void)cancel;
    *out_sent = length;

    if (peer->pending_payload_length > 0u) {
        assert(length <= peer->pending_payload_length);
        if (peer->pending_command == CADB_CMD_WRTE) {
            assert(peer->sync_length + length <= sizeof(peer->sync_record));
            memcpy(peer->sync_record + peer->sync_length, data, length);
            peer->sync_length += length;
            peer->pending_payload_length -= (uint32_t)length;
            if (peer->pending_payload_length == 0u) {
                queue_packet(peer, CADB_CMD_OKAY, peer->remote_id,
                             peer->local_id, NULL, 0u);
                consume_sync_records(peer);
            }
        } else {
            if (peer->pending_command == CADB_CMD_OPEN) {
                assert(peer->service_length + length < sizeof(peer->service));
                memcpy(peer->service + peer->service_length, data, length);
                peer->service_length += length;
            }
            peer->pending_payload_length -= (uint32_t)length;
            if (peer->pending_payload_length == 0u &&
                peer->pending_command == CADB_CMD_CNXN) {
                queue_packet(peer, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u,
                             NULL, 0u);
            } else if (peer->pending_payload_length == 0u &&
                       peer->pending_command == CADB_CMD_OPEN) {
                complete_open(peer, peer->pending_arg0);
            }
        }
        return CADB_OK;
    }

    if (length != CADB_HEADER_SIZE ||
        cadb_decode_header(data, &packet) != CADB_OK) {
        return CADB_OK;
    }
    if (packet.payload_length > 0u) {
        peer->pending_payload_length = packet.payload_length;
        peer->pending_command = packet.command;
        peer->pending_arg0 = packet.arg0;
        if (packet.command == CADB_CMD_WRTE) {
            peer->local_id = packet.arg0;
            peer->remote_id = packet.arg1;
        } else if (packet.command == CADB_CMD_OPEN) {
            peer->service_length = 0u;
        }
        return CADB_OK;
    }
    if (packet.command == CADB_CMD_CNXN) {
        queue_packet(peer, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u, NULL,
                     0u);
    } else if (packet.command == CADB_CMD_OPEN) {
        peer->service_length = 0u;
        complete_open(peer, packet.arg0);
    }
    return CADB_OK;
}

static cadb_err_t mock_receive(void *context, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               size_t *out_received)
{
    mock_peer_t *peer = context;
    size_t available = peer->incoming_length - peer->incoming_offset;
    size_t count = available < capacity ? available : capacity;
    (void)handle;
    (void)timeout_ms;
    (void)cancel;
    if (count == 0u) {
        return CADB_ERR_IO;
    }
    memcpy(buffer, peer->incoming + peer->incoming_offset, count);
    peer->incoming_offset += count;
    *out_received = count;
    if (peer->incoming_offset == peer->incoming_length) {
        peer->incoming_offset = 0u;
        peer->incoming_length = 0u;
    }
    return CADB_OK;
}

static void mock_close(void *context, cadb_socket_t handle)
{
    (void)context;
    (void)handle;
}

typedef struct fixture {
    mock_peer_t peer;
    cadb_net_t *net;
    cadb_t *adb;
    cadb_sync_t *sync;
    cadb_task_runner_t *runner;
    cadb_socket_t socket_handle;
    char local_paths[3][64];
} fixture_t;

static void make_local_file(char *path, size_t capacity, size_t size)
{
    int file;
    size_t written = 0;
    uint8_t data[64];

    (void)snprintf(path, capacity, "/tmp/cadb-split-XXXXXX");
    file = mkstemp(path);
    assert(file >= 0);
    memset(data, 'S', sizeof(data));
    while (written < size) {
        size_t chunk = size - written < sizeof(data) ? size - written
                                                     : sizeof(data);
        ssize_t count = write(file, data, chunk);
        assert(count > 0);
        written += (size_t)count;
    }
    assert(close(file) == 0);
}

static void fixture_init(fixture_t *fixture)
{
    static const cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive,
                                       mock_close, NULL};
    cadb_net_config_t net_config = {&ops, &fixture->peer, 100u};
    cadb_endpoint_t endpoint = {{0}, 1u};
    cadb_config_t adb_config = {0};
    cadb_sync_config_t sync_config = {0};
    cadb_task_config_t task_config = {0};

    memset(fixture, 0, sizeof(*fixture));
    make_local_file(fixture->local_paths[0], sizeof(fixture->local_paths[0]),
                    10u);
    make_local_file(fixture->local_paths[1], sizeof(fixture->local_paths[1]),
                    5u);
    make_local_file(fixture->local_paths[2], sizeof(fixture->local_paths[2]),
                    0u);

    assert(cadb_net_create(&net_config, &fixture->net) == CADB_OK);
    assert(cadb_net_connect(fixture->net, &endpoint, 100u, NULL,
                            &fixture->socket_handle) == CADB_OK);
    adb_config.net = fixture->net;
    adb_config.socket_handle = fixture->socket_handle;
    adb_config.max_payload = 4096u;
    assert(cadb_create(&adb_config, &fixture->adb) == CADB_OK);
    assert(cadb_connect(fixture->adb, NULL) == CADB_OK);
    sync_config.adb = fixture->adb;
    assert(cadb_sync_create(&sync_config, &fixture->sync) == CADB_OK);
    task_config.adb = fixture->adb;
    task_config.sync = fixture->sync;
    task_config.progress = capture_progress;
    task_config.progress_context = &fixture->peer;
    task_config.update = capture_update;
    assert(cadb_task_runner_create(&task_config, &fixture->runner) ==
           CADB_OK);
}

static void fixture_destroy(fixture_t *fixture)
{
    size_t i;

    cadb_task_runner_destroy(fixture->runner);
    cadb_sync_destroy(fixture->sync);
    cadb_destroy(fixture->adb);
    cadb_net_close(fixture->net, fixture->socket_handle);
    cadb_net_destroy(fixture->net);
    for (i = 0; i < 3u; ++i) {
        assert(unlink(fixture->local_paths[i]) == 0);
    }
}

static void fill_request(fixture_t *fixture,
                         cadb_install_multiple_request_t *request,
                         const char **locals, const char **remotes,
                         char *output, size_t output_capacity,
                         size_t *output_length, bool *output_truncated)
{
    locals[0] = fixture->local_paths[0];
    locals[1] = fixture->local_paths[1];
    locals[2] = fixture->local_paths[2];
    remotes[0] = "/data/local/tmp/base.apk";
    remotes[1] = "/data/local/tmp/split_config.apk";
    remotes[2] = "/data/local/tmp/split_empty.apk";
    memset(request, 0, sizeof(*request));
    request->local_apk_paths = locals;
    request->remote_temp_paths = remotes;
    request->apk_count = 3u;
    request->install_output = output;
    request->install_output_capacity = output_capacity;
    request->install_output_length = output_length;
    request->install_output_truncated = output_truncated;
}

static void check_success(void)
{
    fixture_t fixture;
    const char *locals[3];
    const char *remotes[3];
    cadb_install_multiple_request_t request;
    cadb_task_info_t task = {0};
    char output[32];
    size_t output_length = 0u;
    bool output_truncated = false;

    fixture_init(&fixture);
    fill_request(&fixture, &request, locals, remotes, output, sizeof(output),
                 &output_length, &output_truncated);
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_OK);
    assert(task.kind == CADB_TASK_INSTALL_MULTIPLE);
    assert(task.state == CADB_TASK_SUCCEEDED);
    assert(task.stage == CADB_TASK_STAGE_COMPLETE);
    assert(task.cleanup_result == CADB_OK);
    assert(fixture.peer.total_data_bytes == 15u);
    assert(fixture.peer.install_attempts == 1u);
    assert(strcmp(fixture.peer.install_service,
                  "shell,v2:pm install-multiple -r -- "
                  "/data/local/tmp/base.apk "
                  "/data/local/tmp/split_config.apk "
                  "/data/local/tmp/split_empty.apk") == 0);
    assert(fixture.peer.cleanup_attempts == 3u);
    assert(fixture.peer.progress_id == task.task_id);
    assert(fixture.peer.last_progress.completed_bytes == 15u);
    assert(fixture.peer.last_progress.total_bytes == 15u);
    assert(fixture.peer.last_progress.percent == 100u);
    assert(strcmp(output, "Success\n") == 0);
    assert(output_length == strlen("Success\n"));
    assert(!output_truncated);
    assert(fixture.peer.task_update_count == 4u);
    assert(fixture.peer.task_kinds[0] == CADB_TASK_INSTALL_MULTIPLE);
    assert(fixture.peer.task_stages[0] == CADB_TASK_STAGE_FILE_TRANSFER);
    assert(fixture.peer.task_stages[1] == CADB_TASK_STAGE_INSTALL_COMMAND);
    assert(fixture.peer.task_stages[2] == CADB_TASK_STAGE_CLEANUP);
    assert(fixture.peer.task_stages[3] == CADB_TASK_STAGE_COMPLETE);
    assert(fixture.peer.task_states[3] == CADB_TASK_SUCCEEDED);
    fixture_destroy(&fixture);
}

static void check_install_failure_and_cleanup_failure(void)
{
    fixture_t fixture;
    const char *locals[3];
    const char *remotes[3];
    cadb_install_multiple_request_t request;
    cadb_task_info_t task = {0};
    char output[32];
    size_t output_length = 0u;
    bool output_truncated = false;

    fixture_init(&fixture);
    fill_request(&fixture, &request, locals, remotes, output, sizeof(output),
                 &output_length, &output_truncated);
    fixture.peer.install_exit_code = 1u;
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_ERR_INSTALL);
    assert(task.state == CADB_TASK_FAILED);
    assert(task.stage == CADB_TASK_STAGE_INSTALL_COMMAND);
    assert(task.cleanup_result == CADB_OK);
    assert(fixture.peer.cleanup_attempts == 3u);
    assert(strcmp(output, "Failure\n") == 0);
    fixture_destroy(&fixture);

    fixture_init(&fixture);
    fill_request(&fixture, &request, locals, remotes, output, sizeof(output),
                 &output_length, &output_truncated);
    fixture.peer.cleanup_exit_code = 1u;
    memset(&task, 0, sizeof(task));
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_ERR_COMMAND_FAILED);
    assert(task.state == CADB_TASK_FAILED);
    assert(task.stage == CADB_TASK_STAGE_CLEANUP);
    assert(task.cleanup_result == CADB_ERR_COMMAND_FAILED);
    /* Cleanup continues past individual failures: all three attempted. */
    assert(fixture.peer.cleanup_attempts == 3u);
    fixture_destroy(&fixture);
}

static void check_progress_cancellation(void)
{
    fixture_t fixture;
    const char *locals[3];
    const char *remotes[3];
    cadb_install_multiple_request_t request;
    cadb_task_info_t task = {0};
    char output[32];
    size_t output_length = 0u;
    bool output_truncated = false;

    fixture_init(&fixture);
    fill_request(&fixture, &request, locals, remotes, output, sizeof(output),
                 &output_length, &output_truncated);
    /* Cancel once aggregated progress passes the first (10-byte) APK, i.e.
     * during the second split. */
    fixture.peer.cancel_after_bytes = 10u;
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_ERR_CANCELLED);
    assert(task.state == CADB_TASK_CANCELLED);
    assert(task.stage == CADB_TASK_STAGE_FILE_TRANSFER);
    assert(fixture.peer.install_attempts == 0u);
    /* Failed split removed by SYNC cleanup plus the first split. */
    assert(fixture.peer.cleanup_attempts == 2u);
    fixture_destroy(&fixture);
}

static void check_invalid_requests(void)
{
    fixture_t fixture;
    const char *locals[3];
    const char *remotes[3];
    cadb_install_multiple_request_t request;
    cadb_task_info_t task = {0};
    char output[32];
    size_t output_length = 0u;
    bool output_truncated = false;

    fixture_init(&fixture);
    fill_request(&fixture, &request, locals, remotes, output, sizeof(output),
                 &output_length, &output_truncated);

    request.apk_count = 0u;
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_ERR_INVALID_ARGUMENT);
    request.apk_count = CADB_INSTALL_MULTIPLE_MAX_APKS + 1u;
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_ERR_INVALID_ARGUMENT);
    request.apk_count = 3u;
    remotes[1] = remotes[0];
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_ERR_INVALID_ARGUMENT);
    remotes[1] = "/data/local/tmp/../bad.apk";
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_ERR_INVALID_ARGUMENT);
    remotes[1] = "/data/local/tmp/split_config.apk";
    locals[1] = "/tmp/cadb-split-missing-file.apk";
    assert(cadb_task_install_multiple(fixture.runner, &request, NULL,
                                      &task) == CADB_ERR_IO);
    /* Missing local file is caught before any transfer or cleanup. */
    assert(fixture.peer.total_data_bytes == 0u);
    assert(fixture.peer.install_attempts == 0u);
    assert(fixture.peer.cleanup_attempts == 0u);
    assert(cadb_task_install_multiple(fixture.runner, NULL, NULL, &task) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(task.kind == CADB_TASK_INSTALL_MULTIPLE);
    fixture_destroy(&fixture);
}

int main(void)
{
    check_success();
    check_install_failure_and_cleanup_failure();
    check_progress_cancellation();
    check_invalid_requests();
    puts("install-multiple tests passed");
    return 0;
}

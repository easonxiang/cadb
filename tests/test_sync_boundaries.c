/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/sync.h"
#include "cadb/task.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "test_temp_file.h"

typedef struct mock_peer {
    uint8_t incoming[131072];
    size_t incoming_length;
    size_t incoming_offset;
    uint8_t sync_record[70000];
    size_t sync_length;
    size_t data_chunks;
    size_t max_data_chunk;
    size_t min_data_chunk;
    size_t total_data_bytes;
    uint32_t local_id;
    uint32_t remote_id;
    uint32_t pending_payload_length;
    uint32_t pending_command;
    uint32_t pending_arg0;
    uint32_t pending_arg1;
    char service[256];
    size_t service_length;
    uint64_t current_file_bytes;
    size_t task_progress_calls;
    uint64_t task_progress_id;
    cadb_progress_t last_progress;
    cadb_err_t progress_error;
    uint32_t install_exit_code;
    char install_output[64];
    size_t install_output_length;
    uint32_t cleanup_exit_code;
    size_t cleanup_attempts;
    cadb_task_stage_t task_stages[16];
    cadb_task_state_t task_states[16];
    cadb_err_t task_cleanup_results[16];
    uint64_t task_update_ids[16];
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
        size_t record_length;

        /* DONE has no payload: its size field is the file size, not a
           payload length, so the record is exactly 8 bytes. */
        if (memcmp(peer->sync_record, "DONE", 4) == 0) {
            record_length = 8u;
        } else {
            record_length = 8u + (size_t)length;
        }
        assert(record_length <= sizeof(peer->sync_record));
        if (peer->sync_length < record_length) {
            return;
        }
        if (memcmp(peer->sync_record, "DATA", 4) == 0) {
            peer->data_chunks++;
            peer->total_data_bytes += length;
            peer->current_file_bytes += length;
            if (length > peer->max_data_chunk) {
                peer->max_data_chunk = length;
            }
            if (peer->min_data_chunk == 0u || length < peer->min_data_chunk) {
                peer->min_data_chunk = length;
            }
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
                               const char *output, size_t output_length)
{
    uint8_t record[5u + 64u];
    uint8_t exit_record[6] = {3u, 1u, 0u, 0u, 0u, 0u};

    assert(output_length <= 64u);
    record[0] = 1u;
    record[1] = (uint8_t)output_length;
    record[2] = (uint8_t)(output_length >> 8);
    record[3] = (uint8_t)(output_length >> 16);
    record[4] = (uint8_t)(output_length >> 24);
    if (output_length > 0u) {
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
        queue_shell_result(peer, peer->remote_id, peer->local_id,
                           peer->install_exit_code, peer->install_output,
                           peer->install_output_length);
    } else if (strncmp(peer->service, "shell,v2:rm -f -- ", 18u) == 0) {
        peer->cleanup_attempts++;
        queue_shell_result(peer, peer->remote_id, peer->local_id,
                           peer->cleanup_exit_code, NULL, 0u);
    } else if (strncmp(peer->service, "shell:", 6u) == 0) {
        queue_packet(peer, CADB_CMD_CLSE, peer->remote_id, peer->local_id,
                     NULL, 0u);
    }
}

static cadb_err_t capture_task_progress(void *context, uint64_t task_id,
                                       const cadb_progress_t *progress)
{
    mock_peer_t *peer = context;
    peer->task_progress_calls++;
    peer->task_progress_id = task_id;
    peer->last_progress = *progress;
    return peer->progress_error;
}

static void capture_task_update(void *context, const cadb_task_info_t *task)
{
    mock_peer_t *peer = context;
    size_t index = peer->task_update_count;

    assert(index < sizeof(peer->task_stages) / sizeof(peer->task_stages[0]));
    peer->task_stages[index] = task->stage;
    peer->task_states[index] = task->state;
    peer->task_cleanup_results[index] = task->cleanup_result;
    peer->task_update_ids[index] = task->task_id;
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
        peer->pending_arg1 = packet.arg1;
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

static void check_file_size(size_t size, size_t expected_chunks)
{
    mock_peer_t peer = {0};
    cadb_net_ops_t ops = {mock_connect, mock_send, mock_receive, mock_close,
                          NULL};
    cadb_net_config_t net_config = {&ops, &peer, 100u};
    cadb_endpoint_t endpoint = {{0}, 1u};
    cadb_config_t adb_config = {0};
    cadb_sync_config_t sync_config = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;
    cadb_sync_t *sync = NULL;
    cadb_task_config_t task_config = {0};
    cadb_task_runner_t *runner = NULL;
    cadb_install_apk_request_t install_request = {0};
    cadb_task_info_t task = {0};
    char path[64];
    char install_output[16];
    size_t install_output_length = 0u;
    bool install_output_truncated = false;
    FILE *file = cadb_test_create_temp_file(path, sizeof(path),
                                            "cadb-sync-boundary");
    uint8_t data[65537];
    size_t written = 0;

    memset(data, 'X', sizeof(data));
    while (written < size) {
        size_t count = fwrite(data + written, 1u, size - written, file);
        assert(count > 0u);
        written += count;
    }
    assert(fclose(file) == 0);

    assert(cadb_net_create(&net_config, &net) == CADB_OK);
    assert(cadb_net_connect(net, &endpoint, 100u, NULL,
                            &adb_config.socket_handle) == CADB_OK);
    adb_config.net = net;
    adb_config.max_payload = 4096u;
    assert(cadb_create(&adb_config, &adb) == CADB_OK);
    assert(cadb_connect(adb, NULL) == CADB_OK);

    sync_config.adb = adb;
    sync_config.chunk_size = CADB_SYNC_MAX_CHUNK_SIZE;
    assert(cadb_sync_create(&sync_config, &sync) == CADB_OK);
    assert(cadb_sync_push_file(sync, path, "/data/local/tmp/../bad.apk",
                               0644u, NULL) == CADB_ERR_INVALID_ARGUMENT);
    assert(cadb_sync_push_file(sync, path, "/data/local/tmp/a,b.apk", 0644u,
                               NULL) == CADB_ERR_INVALID_ARGUMENT);
    assert(cadb_sync_push_file(sync, path, "/data/local/tmp/./bad.apk",
                               0644u, NULL) == CADB_ERR_INVALID_ARGUMENT);
    assert(cadb_sync_push_file(sync, path, "/", 0644u, NULL) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(cadb_sync_push_file(sync, path, "relative.apk", 0644u, NULL) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(peer.data_chunks == 0u);
    assert(cadb_sync_push_file(sync, path, "/data/local/tmp/test.apk", 0644u,
                               NULL) == CADB_OK);
    assert(peer.data_chunks == expected_chunks);
    assert(peer.max_data_chunk <= CADB_SYNC_MAX_CHUNK_SIZE);
    assert(peer.total_data_bytes == size);
    if (size <= CADB_SYNC_MAX_CHUNK_SIZE) {
        assert(peer.max_data_chunk == size);
    }
    if (size == CADB_SYNC_MAX_CHUNK_SIZE + 1u) {
        assert(peer.max_data_chunk == CADB_SYNC_MAX_CHUNK_SIZE);
        assert(peer.min_data_chunk == 1u);
    }

    task_config.adb = adb;
    task_config.sync = sync;
    task_config.progress = capture_task_progress;
    task_config.progress_context = &peer;
    task_config.update = capture_task_update;
    assert(cadb_task_runner_create(&task_config, &runner) == CADB_OK);
    install_request.local_apk_path = path;
    install_request.remote_temp_path = "/data/local/tmp/task-test.apk";
    install_request.install_output = install_output;
    install_request.install_output_capacity = 4u;
    install_request.install_output_length = &install_output_length;
    install_request.install_output_truncated = &install_output_truncated;
    (void)snprintf(peer.install_output, sizeof(peer.install_output),
                   "Success\n");
    peer.install_output_length = strlen(peer.install_output);
    assert(cadb_task_install_apk(runner, &install_request, NULL, &task) ==
           CADB_OK);
    assert(task.state == CADB_TASK_SUCCEEDED);
    assert(task.stage == CADB_TASK_STAGE_COMPLETE);
    assert(task.cleanup_result == CADB_OK);
    assert(peer.cleanup_attempts == 1u);
    assert(peer.task_update_count == 4u);
    assert(peer.task_stages[0] == CADB_TASK_STAGE_FILE_TRANSFER);
    assert(peer.task_stages[1] == CADB_TASK_STAGE_INSTALL_COMMAND);
    assert(peer.task_stages[2] == CADB_TASK_STAGE_CLEANUP);
    assert(peer.task_stages[3] == CADB_TASK_STAGE_COMPLETE);
    assert(peer.task_states[0] == CADB_TASK_RUNNING);
    assert(peer.task_states[3] == CADB_TASK_SUCCEEDED);
    assert(peer.task_update_ids[0] == task.task_id &&
           peer.task_update_ids[3] == task.task_id);
    assert(task.task_id > 0u);
    assert(install_output_length == 3u);
    assert(strcmp(install_output, "Suc") == 0);
    assert(install_output_truncated);
    if (size > 0u) {
        assert(peer.task_progress_calls > 0u);
        assert(peer.task_progress_id == task.task_id);
        assert(peer.last_progress.completed_bytes == size);
        assert(peer.last_progress.total_bytes == size);
        assert(peer.last_progress.percent == 100u);
    }

    if (size > 0u) {
        peer.progress_error = CADB_ERR_CANCELLED;
        peer.cleanup_exit_code = 1u;
        peer.task_update_count = 0u;
        memset(&task, 0, sizeof(task));
        assert(cadb_task_install_apk(runner, &install_request, NULL, &task) ==
               CADB_ERR_CANCELLED);
        assert(task.state == CADB_TASK_CANCELLED);
        assert(task.stage == CADB_TASK_STAGE_FILE_TRANSFER);
        assert(task.result == CADB_ERR_CANCELLED);
        assert(task.cleanup_result == CADB_ERR_COMMAND_FAILED);
        assert(peer.task_update_count == 3u);
        assert(peer.task_stages[0] == CADB_TASK_STAGE_FILE_TRANSFER);
        assert(peer.task_stages[1] == CADB_TASK_STAGE_CLEANUP);
        assert(peer.task_stages[2] == CADB_TASK_STAGE_FILE_TRANSFER);
        assert(peer.task_cleanup_results[2] == CADB_ERR_COMMAND_FAILED);
        assert(peer.task_progress_id == task.task_id);

        peer.progress_error = CADB_OK;
        peer.cleanup_exit_code = 0u;
        peer.install_exit_code = 1u;
        (void)snprintf(peer.install_output, sizeof(peer.install_output),
                       "Failure");
        peer.install_output_length = strlen(peer.install_output);
        install_request.install_output_capacity = sizeof(install_output);
        peer.task_update_count = 0u;
        memset(&task, 0, sizeof(task));
        assert(cadb_task_install_apk(runner, &install_request, NULL, &task) ==
               CADB_ERR_INSTALL);
        assert(task.state == CADB_TASK_FAILED);
        assert(task.stage == CADB_TASK_STAGE_INSTALL_COMMAND);
        assert(task.cleanup_result == CADB_OK);
        assert(strcmp(install_output, "Failure") == 0);
        assert(install_output_length == strlen("Failure"));
        assert(!install_output_truncated);

        peer.install_exit_code = 0u;
        peer.cleanup_exit_code = 1u;
        peer.task_update_count = 0u;
        memset(&task, 0, sizeof(task));
        assert(cadb_task_install_apk(runner, &install_request, NULL, &task) ==
               CADB_ERR_COMMAND_FAILED);
        assert(task.state == CADB_TASK_FAILED);
        assert(task.stage == CADB_TASK_STAGE_CLEANUP);
        assert(task.result == CADB_ERR_COMMAND_FAILED);
        assert(task.cleanup_result == CADB_ERR_COMMAND_FAILED);
        assert(peer.task_update_count == 4u);
        assert(peer.task_stages[2] == CADB_TASK_STAGE_CLEANUP);
        assert(peer.task_stages[3] == CADB_TASK_STAGE_CLEANUP);
        assert(peer.task_states[3] == CADB_TASK_FAILED);
        assert(peer.task_cleanup_results[3] == CADB_ERR_COMMAND_FAILED);
    }

    cadb_task_runner_destroy(runner);

    cadb_sync_destroy(sync);
    cadb_destroy(adb);
    cadb_net_close(net, adb_config.socket_handle);
    cadb_net_destroy(net);
    assert(remove(path) == 0);
}

int main(void)
{
    check_file_size(0u, 0u);
    check_file_size(65535u, 1u);
    check_file_size(65536u, 1u);
    check_file_size(65537u, 2u);
    puts("SYNC chunk boundary tests passed");
    return 0;
}

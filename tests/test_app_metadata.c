/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/cadb.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MOCK_BUFFER_CAPACITY (6u * 1024u * 1024u)

typedef struct mock_peer {
    uint8_t incoming[MOCK_BUFFER_CAPACITY];
    size_t incoming_length;
    size_t incoming_offset;
    uint8_t outgoing[MOCK_BUFFER_CAPACITY];
    size_t outgoing_length;
    uint8_t sync_record[70000];
    size_t sync_length;
    uint8_t helper_output[300000];
    size_t helper_output_length;
    uint8_t png[140000];
    size_t png_length;
    uint32_t local_id;
    uint32_t remote_id;
    uint32_t next_remote_id;
    char service[65536];
    size_t service_length;
    char last_command[65536];
    bool remote_helper_exists;
    unsigned int helper_pushes;
    unsigned int helper_removals;
    unsigned int helper_runs;
    unsigned int metadata_extended_flag;
    unsigned int update_count;
    cadb_task_stage_t last_stage;
    cadb_task_state_t last_state;
    unsigned int fail_mode;
    unsigned int icon_mode;
    unsigned int label_mode;
    unsigned int metadata_mode;
    unsigned int path_mode;
    unsigned int cleanup_exit;
    bool zero_sync_send;
    cadb_cancel_t *cancel_during_progress;
    cadb_err_t progress_result;
} mock_peer_t;

typedef struct capture {
    size_t count;
    char packages[4][CADB_APP_PACKAGE_NAME_CAPACITY];
    char labels[4][CADB_APP_METADATA_V1_LABEL_MAX_BYTES + 1u];
    size_t label_lengths[4];
    size_t icon_lengths[4];
    bool label_available[4];
    bool icon_available[4];
    bool version_available[4];
    bool volume_available[4];
    bool app_bytes_available[4];
    bool data_bytes_available[4];
    bool cache_bytes_available[4];
    uint64_t app_bytes[4];
    uint64_t data_bytes[4];
    uint64_t cache_bytes[4];
    uint64_t task_ids[4];
    char versions[4][CADB_APP_METADATA_V2_VERSION_MAX_BYTES + 1u];
    char volume_uuids[4][64u];
    cadb_err_t item_results[4];
    cadb_err_t callback_result;
} capture_t;

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value; p[1] = (uint8_t)(value >> 8u);
    p[2] = (uint8_t)(value >> 16u); p[3] = (uint8_t)(value >> 24u);
}

static void put_be32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24u); p[1] = (uint8_t)(value >> 16u);
    p[2] = (uint8_t)(value >> 8u); p[3] = (uint8_t)value;
}

static void put_be64(uint8_t *p, uint64_t value)
{
    for (unsigned int i = 0u; i < 8u; ++i)
        p[i] = (uint8_t)(value >> (56u - 8u * i));
}

static uint32_t crc32_bytes(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0u; i < length; ++i) {
        crc ^= data[i];
        for (unsigned int bit = 0u; bit < 8u; ++bit)
            crc = (crc >> 1u) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static size_t add_png_chunk(uint8_t *png, size_t offset, const char type[4],
                            const uint8_t *data, size_t length)
{
    put_be32(png + offset, (uint32_t)length);
    memcpy(png + offset + 4u, type, 4u);
    if (length != 0u) memcpy(png + offset + 8u, data, length);
    put_be32(png + offset + 8u + length,
             crc32_bytes(png + offset + 4u, length + 4u));
    return offset + length + 12u;
}

static size_t make_png(uint8_t *png, size_t capacity, size_t idat_length,
                       bool corrupt_crc)
{
    static const uint8_t signature[8] =
        {0x89u, 'P', 'N', 'G', 0x0du, 0x0au, 0x1au, 0x0au};
    uint8_t header[13] = {0};
    uint8_t *idat;
    size_t offset = 8u;
    size_t total = 8u + 25u + idat_length + 12u + 12u;
    assert(total <= capacity);
    memcpy(png, signature, sizeof(signature));
    put_be32(header, CADB_APP_METADATA_V1_ICON_SIZE);
    put_be32(header + 4u, CADB_APP_METADATA_V1_ICON_SIZE);
    header[8] = 8u; header[9] = 6u;
    offset = add_png_chunk(png, offset, "IHDR", header, sizeof(header));
    idat = calloc(idat_length == 0u ? 1u : idat_length, 1u);
    assert(idat != NULL);
    offset = add_png_chunk(png, offset, "IDAT", idat, idat_length);
    free(idat);
    offset = add_png_chunk(png, offset, "IEND", NULL, 0u);
    if (corrupt_crc) png[offset - 1u] ^= 0x01u;
    return offset;
}

static void queue_packet(mock_peer_t *peer, uint32_t command, uint32_t arg0,
                         uint32_t arg1, const uint8_t *payload, uint32_t length)
{
    cadb_packet_t packet = {command, arg0, arg1, payload, length, 0u};
    uint8_t header[CADB_HEADER_SIZE];
    if (peer->incoming_offset == peer->incoming_length) {
        peer->incoming_offset = 0u;
        peer->incoming_length = 0u;
    }
    assert(peer->incoming_length + sizeof(header) + length <=
           sizeof(peer->incoming));
    assert(cadb_encode_header(&packet, header) == CADB_OK);
    memcpy(peer->incoming + peer->incoming_length, header, sizeof(header));
    peer->incoming_length += sizeof(header);
    if (length != 0u) {
        memcpy(peer->incoming + peer->incoming_length, payload, length);
        peer->incoming_length += length;
    }
}

static void queue_shell_response(mock_peer_t *peer, const uint8_t *output,
                                 size_t length, uint32_t exit_code)
{
    size_t offset = 0u;
    uint8_t exit_record[6] = {3u, 1u, 0u, 0u, 0u, 0u};
    while (offset < length) {
        uint8_t record[2048u + 5u];
        size_t count = length - offset;
        if (count > 2048u) count = 2048u;
        record[0] = 1u; put_le32(record + 1u, (uint32_t)count);
        memcpy(record + 5u, output + offset, count);
        queue_packet(peer, CADB_CMD_WRTE, peer->remote_id, peer->local_id,
                     record, (uint32_t)(count + 5u));
        offset += count;
    }
    exit_record[5] = (uint8_t)exit_code;
    queue_packet(peer, CADB_CMD_WRTE, peer->remote_id, peer->local_id,
                 exit_record, sizeof(exit_record));
    queue_packet(peer, CADB_CMD_CLSE, peer->remote_id, peer->local_id,
                 NULL, 0u);
}

static void write_field(uint8_t *buffer, size_t *offset, const uint8_t *data,
                        size_t length)
{
    assert(length <= UINT32_MAX);
    put_be32(buffer + *offset, (uint32_t)length); *offset += 4u;
    if (length != 0u) memcpy(buffer + *offset, data, length);
    *offset += length;
}

static void make_metadata_result(mock_peer_t *peer)
{
    static const char *const packages[] =
        {"com.example.tv", "com.example.missing"};
    static const char label[] = "客厅电视";
    static const uint8_t invalid_label[] = {0xc0u, 0xafu};
    const uint8_t *png = peer->png;
    size_t png_length = peer->png_length;
    size_t offset = 0u;
    peer->helper_output_length = 0u;
    memcpy(peer->helper_output, "CMP4", 4u); offset = 4u;
    put_be32(peer->helper_output + offset, 2u); offset += 4u;
    if (peer->icon_mode == 1u)
        png_length = make_png(peer->png, sizeof(peer->png), 2u, true);
    else if (peer->icon_mode == 2u)
        png_length = make_png(peer->png, sizeof(peer->png),
                              CADB_APP_METADATA_V1_ICON_MAX_BYTES + 1u,
                              false);
    else
        png_length = make_png(peer->png, sizeof(peer->png), 2u, false);
    if (peer->fail_mode == 4u) peer->helper_output[0] = 'X';
    png = peer->png;
    for (size_t i = 0u; i < 2u; ++i) {
        put_be32(peer->helper_output + offset,
                 i != 0u ? 4u : (peer->metadata_mode == 4u ? 2u : 0u));
        offset += 4u;
        write_field(peer->helper_output, &offset, (const uint8_t *)"zh-CN", 5u);
        write_field(peer->helper_output, &offset,
                    (const uint8_t *)packages[i], strlen(packages[i]));
        peer->helper_output[offset++] = i == 0u ? 1u : 0u;
        write_field(peer->helper_output, &offset,
                    i == 0u ? (peer->label_mode == 1u
                                   ? invalid_label : (const uint8_t *)label)
                            : NULL,
                    i == 0u ? (peer->label_mode == 1u
                                   ? sizeof(invalid_label) : sizeof(label) - 1u)
                            : 0u);
        peer->helper_output[offset++] = i == 0u && peer->metadata_mode != 6u;
        write_field(peer->helper_output, &offset,
                    i == 0u && peer->metadata_mode != 6u
                        ? (const uint8_t *)(peer->metadata_mode == 1u
                                                ? "" : "4.40.303")
                        : NULL,
                    i == 0u ? (peer->metadata_mode == 1u ||
                               peer->metadata_mode == 6u ? 0u : 8u) : 0u);
        peer->helper_output[offset++] = i == 0u;
        write_field(peer->helper_output, &offset,
                    i == 0u ? (const uint8_t *)"41217664-9172-527a-b3d5-edabb50a7d69"
                            : NULL,
                    i == 0u ? 36u : 0u);
        peer->helper_output[offset++] = i == 0u && peer->metadata_mode != 2u &&
                                        peer->metadata_mode != 4u;
        put_be64(peer->helper_output + offset,
                 i == 0u ? (peer->metadata_mode == 2u ||
                            peer->metadata_mode == 4u ? 0u :
                            (peer->metadata_mode == 3u ? 0u :
                            (peer->metadata_mode == 5u ? UINT64_MAX :
                             UINT64_C(5368709120)))) : 0u);
        offset += 8u;
        peer->helper_output[offset++] = i == 0u && peer->metadata_mode != 4u;
        put_be64(peer->helper_output + offset,
                 i == 0u ? (peer->metadata_mode == 3u ||
                            peer->metadata_mode == 4u ? 0u :
                            UINT64_C(9876543210)) : 0u);
        offset += 8u;
        peer->helper_output[offset++] = i == 0u && peer->metadata_mode != 2u &&
                                        peer->metadata_mode != 4u;
        put_be64(peer->helper_output + offset,
                 i == 0u ? (peer->metadata_mode == 3u ||
                            peer->metadata_mode == 2u ||
                            peer->metadata_mode == 4u ? 0u :
                            UINT64_C(1234567)) : 0u);
        offset += 8u;
        write_field(peer->helper_output, &offset,
                    i == 0u ? (const uint8_t *)"android.graphics.drawable.BitmapDrawable"
                            : (const uint8_t *)"",
                    i == 0u ? 40u : 0u);
        peer->helper_output[offset++] = i == 0u && peer->icon_mode != 3u;
        write_field(peer->helper_output, &offset, png,
                    i == 0u && peer->icon_mode != 3u ? png_length : 0u);
    }
    peer->helper_output_length = offset;
}

static void answer_shell(mock_peer_t *peer)
{
    const char *command = peer->last_command;
    static const char paths[] =
        "\nCADB_APP_META_00\n"
        "package:/data/app/com.example.tv/base.apk\n"
        "\nCADB_APP_META_01\n"
        "package:/system/app/com.example.missing/base.apk\n";
    uint32_t exit_code = 0u;
    if (strncmp(command, "rm -f -- ", 9u) == 0) {
        ++peer->helper_removals;
        peer->remote_helper_exists = false;
        exit_code = peer->cleanup_exit;
        queue_shell_response(peer, NULL, 0u, exit_code);
    } else if (strstr(command, "pm path") != NULL) {
        if (peer->path_mode == 1u) {
            static const char bad[] =
                "\nCADB_APP_META_00\npackage:/data/app/x;id/base.apk\n"
                "\nCADB_APP_META_01\npackage:/system/app/x;id/base.apk\n";
            queue_shell_response(peer, (const uint8_t *)bad,
                                 sizeof(bad) - 1u, 0u);
        } else if (peer->path_mode == 2u) {
            static const char adopted[] =
                "\nCADB_APP_META_00\n"
                "package:/mnt/expand/01234567-89ab-cdef-0123-456789abcdef/app/com.example.tv/base.apk\n"
                "\nCADB_APP_META_01\n"
                "package:/system/app/com.example.missing/base.apk\n";
            queue_shell_response(peer, (const uint8_t *)adopted,
                                 sizeof(adopted) - 1u, 0u);
        } else {
            queue_shell_response(peer, (const uint8_t *)paths,
                                 sizeof(paths) - 1u, 0u);
        }
    } else if (strstr(command, "app_process") != NULL) {
        const char *args = strstr(command, "com.cadb.probe.BatchMain");
        unsigned int count = 0u;
        unsigned int extended = 9u;
        assert(args != NULL);
        args += strlen("com.cadb.probe.BatchMain");
        assert(sscanf(args, "%u %u", &count, &extended) == 2);
        assert(count <= CADB_APP_METADATA_V1_MAX_PACKAGES);
        peer->metadata_extended_flag = extended;
        ++peer->helper_runs;
        if (peer->fail_mode == 5u) {
            size_t oversized_length = CADB_APP_METADATA_V1_QUERY_MAX_BYTES +
                                      128u * 1024u;
            uint8_t *oversized = malloc(oversized_length);
            assert(oversized != NULL);
            memset(oversized, 0x5au, oversized_length);
            queue_shell_response(peer, oversized, oversized_length, 0u);
            free(oversized);
        } else {
            make_metadata_result(peer);
            queue_shell_response(peer, peer->helper_output,
                                 peer->helper_output_length,
                                 peer->fail_mode == 3u ? 1u : 0u);
        }
    } else {
        queue_shell_response(peer, NULL, 0u, 0u);
    }
}

static void process_sync_record(mock_peer_t *peer)
{
    while (peer->sync_length >= 8u) {
        uint32_t length = (uint32_t)peer->sync_record[4] |
                          ((uint32_t)peer->sync_record[5] << 8u) |
                          ((uint32_t)peer->sync_record[6] << 16u) |
                          ((uint32_t)peer->sync_record[7] << 24u);
        size_t full = memcmp(peer->sync_record, "DONE", 4u) == 0
                          ? 8u : (size_t)length + 8u;
        if (peer->sync_length < full) return;
        if (memcmp(peer->sync_record, "SEND", 4u) == 0) {
            peer->remote_helper_exists = true;
            ++peer->helper_pushes;
        } else if (memcmp(peer->sync_record, "DONE", 4u) == 0) {
            uint8_t okay[8] = {'O', 'K', 'A', 'Y', 0, 0, 0, 0};
            queue_packet(peer, CADB_CMD_WRTE, peer->remote_id, peer->local_id,
                         okay, sizeof(okay));
        }
        memmove(peer->sync_record, peer->sync_record + full,
                peer->sync_length - full);
        peer->sync_length -= full;
    }
}

static cadb_err_t process_packet(mock_peer_t *peer, const uint8_t *frame,
                                 size_t frame_length)
{
    cadb_packet_t packet;
    if (frame_length < CADB_HEADER_SIZE ||
        cadb_decode_header(frame, &packet) != CADB_OK ||
        frame_length != CADB_HEADER_SIZE + packet.payload_length)
        return CADB_ERR_PROTOCOL;
    packet.payload = frame + CADB_HEADER_SIZE;
    if (packet.command == CADB_CMD_CNXN) {
        queue_packet(peer, CADB_CMD_CNXN, CADB_PROTOCOL_VERSION, 4096u,
                     NULL, 0u);
    } else if (packet.command == CADB_CMD_OPEN) {
        peer->local_id = packet.arg0;
        peer->remote_id = ++peer->next_remote_id;
        peer->service_length = packet.payload_length;
        if (peer->service_length >= sizeof(peer->service))
            return CADB_ERR_PROTOCOL;
        memcpy(peer->service, packet.payload, peer->service_length);
        if (peer->service_length > 0u &&
            peer->service[peer->service_length - 1u] == '\0')
            --peer->service_length;
        peer->service[peer->service_length] = '\0';
        queue_packet(peer, CADB_CMD_OKAY, peer->remote_id, peer->local_id,
                     NULL, 0u);
        if (strncmp(peer->service, "shell,v2:", 9u) == 0) {
            const char *cmd = peer->service + 9u;
            if (strlen(cmd) >= sizeof(peer->last_command))
                return CADB_ERR_PROTOCOL;
            /* cmd points into peer->service, which shares this struct with
               last_command; use overlap-safe copying for strict GCC builds. */
            memmove(peer->last_command, cmd, strlen(cmd) + 1u);
            if (peer->fail_mode == 1u && strstr(cmd, "pm path") != NULL)
                return CADB_OK;
            answer_shell(peer);
        }
    } else if (packet.command == CADB_CMD_WRTE) {
        queue_packet(peer, CADB_CMD_OKAY, peer->remote_id, peer->local_id,
                     NULL, 0u);
        if (strcmp(peer->service, "sync:") == 0) {
            assert(peer->sync_length + packet.payload_length <=
                   sizeof(peer->sync_record));
            memcpy(peer->sync_record + peer->sync_length, packet.payload,
                   packet.payload_length);
            peer->sync_length += packet.payload_length;
            process_sync_record(peer);
        }
    } else if (packet.command == CADB_CMD_CLSE) {
        peer->service[0] = '\0';
    }
    return CADB_OK;
}

static cadb_err_t mock_connect(void *context, const cadb_endpoint_t *endpoint,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               cadb_socket_t *out_handle)
{
    (void)context; (void)endpoint; (void)timeout_ms; (void)cancel;
    *out_handle = 1u;
    return CADB_OK;
}

static cadb_err_t mock_send(void *context, cadb_socket_t handle,
                            const uint8_t *data, size_t length,
                            uint32_t timeout_ms, const cadb_cancel_t *cancel,
                            size_t *out_sent)
{
    mock_peer_t *peer = context;
    size_t count = length > 13u ? 13u : length;
    (void)handle; (void)timeout_ms; (void)cancel;
    if (peer->zero_sync_send && strcmp(peer->service, "sync:") == 0) {
        peer->zero_sync_send = false;
        *out_sent = 0u;
        return CADB_OK;
    }
    *out_sent = count;
    assert(peer->outgoing_length + count <= sizeof(peer->outgoing));
    memcpy(peer->outgoing + peer->outgoing_length, data, count);
    peer->outgoing_length += count;
    while (peer->outgoing_length >= CADB_HEADER_SIZE) {
        cadb_packet_t packet;
        size_t frame_length;
        if (cadb_decode_header(peer->outgoing, &packet) != CADB_OK)
            return CADB_ERR_PROTOCOL;
        frame_length = CADB_HEADER_SIZE + packet.payload_length;
        if (peer->outgoing_length < frame_length) break;
        if (process_packet(peer, peer->outgoing, frame_length) != CADB_OK)
            return CADB_ERR_PROTOCOL;
        memmove(peer->outgoing, peer->outgoing + frame_length,
                peer->outgoing_length - frame_length);
        peer->outgoing_length -= frame_length;
    }
    return CADB_OK;
}

static cadb_err_t mock_receive(void *context, cadb_socket_t handle,
                               uint8_t *buffer, size_t capacity,
                               uint32_t timeout_ms, const cadb_cancel_t *cancel,
                               size_t *out_received)
{
    mock_peer_t *peer = context;
    size_t available, count;
    (void)handle; (void)timeout_ms;
    if (peer->fail_mode == 1u) return CADB_ERR_TIMEOUT;
    if (peer->fail_mode == 2u) return CADB_ERR_IO;
    if (cancel != NULL && cadb_cancel_is_triggered(cancel))
        return CADB_ERR_CANCELLED;
    available = peer->incoming_length - peer->incoming_offset;
    if (available == 0u) return CADB_ERR_IO;
    count = available < capacity ? available : capacity;
    if (count > 17u) count = 17u;
    memcpy(buffer, peer->incoming + peer->incoming_offset, count);
    peer->incoming_offset += count;
    *out_received = count;
    return CADB_OK;
}

static void mock_close(void *context, cadb_socket_t handle)
{
    (void)context; (void)handle;
}

static cadb_err_t mock_sync_progress(void *context,
                                     const cadb_progress_t *progress)
{
    mock_peer_t *peer = context;
    (void)progress;
    if (peer->cancel_during_progress != NULL)
        cadb_cancel_trigger(peer->cancel_during_progress);
    return peer->progress_result;
}

static void mock_task_update(void *context, const cadb_task_info_t *task)
{
    mock_peer_t *peer = context;
    ++peer->update_count;
    peer->last_stage = task->stage;
    peer->last_state = task->state;
}

static cadb_err_t capture_metadata(void *context,
                                   const cadb_app_metadata_v2_t *metadata)
{
    capture_t *capture = context;
    size_t i = capture->count++;
    assert(i < 4u);
    assert(metadata->task_id != 0u);
    strcpy(capture->packages[i], metadata->package_name);
    capture->task_ids[i] = metadata->task_id;
    capture->label_available[i] = metadata->display_name_available;
    capture->icon_available[i] = metadata->icon_available;
    capture->version_available[i] = metadata->version_name_available;
    capture->volume_available[i] = metadata->storage_volume_available;
    capture->app_bytes_available[i] = metadata->app_bytes_available;
    capture->data_bytes_available[i] = metadata->data_bytes_available;
    capture->cache_bytes_available[i] = metadata->cache_bytes_available;
    capture->app_bytes[i] = metadata->app_bytes;
    capture->data_bytes[i] = metadata->data_bytes;
    capture->cache_bytes[i] = metadata->cache_bytes;
    capture->item_results[i] = metadata->item_result;
    capture->label_lengths[i] = metadata->display_name_length;
    capture->icon_lengths[i] = metadata->icon_png_length;
    if (metadata->display_name_available) {
        assert(metadata->display_name_length <= CADB_APP_METADATA_V1_LABEL_MAX_BYTES);
        memcpy(capture->labels[i], metadata->display_name_utf8,
               metadata->display_name_length);
        capture->labels[i][metadata->display_name_length] = '\0';
    }
    if (metadata->version_name_available) {
        assert(metadata->version_name_length <= CADB_APP_METADATA_V2_VERSION_MAX_BYTES);
        memcpy(capture->versions[i], metadata->version_name_utf8,
               metadata->version_name_length);
        capture->versions[i][metadata->version_name_length] = '\0';
    }
    if (metadata->storage_volume_available) {
        assert(metadata->storage_volume_uuid_utf8 != NULL &&
               metadata->storage_volume_uuid_length < sizeof(capture->volume_uuids[i]));
        memcpy(capture->volume_uuids[i], metadata->storage_volume_uuid_utf8,
               metadata->storage_volume_uuid_length);
        capture->volume_uuids[i][metadata->storage_volume_uuid_length] = '\0';
    }
    if (metadata->icon_available)
        assert(metadata->icon_png != NULL && metadata->icon_png_length > 0u);
    return capture->callback_result;
}

typedef struct legacy_capture {
    size_t count;
    bool first_label_available;
    bool first_icon_available;
    uint64_t first_task_id;
} legacy_capture_t;

static cadb_err_t capture_metadata_v1(void *context,
                                      const cadb_app_metadata_v1_t *metadata)
{
    legacy_capture_t *capture = context;
    if (capture->count == 0u) {
        capture->first_label_available = metadata->display_name_available;
        capture->first_icon_available = metadata->icon_available;
        capture->first_task_id = metadata->task_id;
    }
    ++capture->count;
    return CADB_OK;
}

static void setup(mock_peer_t *peer, cadb_t **adb, cadb_net_t **net,
                  cadb_sync_t **sync, cadb_task_runner_t **runner)
{
    static const cadb_net_ops_t ops =
        {mock_connect, mock_send, mock_receive, mock_close, NULL};
    cadb_net_config_t net_config = {&ops, peer, 1000u};
    cadb_endpoint_t endpoint = {{0}, 5555u};
    cadb_config_t adb_config = {0};
    cadb_sync_config_t sync_config = {0};
    cadb_task_config_t task_config = {0};
    assert(cadb_net_create(&net_config, net) == CADB_OK);
    assert(cadb_net_connect(*net, &endpoint, 1000u, NULL,
                            &adb_config.socket_handle) == CADB_OK);
    adb_config.net = *net;
    assert(cadb_create(&adb_config, adb) == CADB_OK);
    sync_config.adb = *adb;
    sync_config.chunk_size = 4096u;
    sync_config.progress = mock_sync_progress;
    sync_config.progress_context = peer;
    assert(cadb_sync_create(&sync_config, sync) == CADB_OK);
    task_config.adb = *adb;
    task_config.sync = *sync;
    task_config.progress_context = peer;
    task_config.update = mock_task_update;
    assert(cadb_task_runner_create(&task_config, runner) == CADB_OK);
    assert(cadb_connect(*adb, NULL) == CADB_OK);
}

static void teardown(cadb_t *adb, cadb_net_t *net, cadb_sync_t *sync,
                     cadb_task_runner_t *runner)
{
    cadb_task_runner_destroy(runner);
    cadb_sync_destroy(sync);
    cadb_destroy(adb);
    cadb_net_destroy(net);
}

int main(void)
{
    static mock_peer_t peer;
    cadb_t *adb = NULL;
    cadb_net_t *net = NULL;
    cadb_sync_t *sync = NULL;
    cadb_task_runner_t *runner = NULL;
    cadb_task_info_t task = {0};
    cadb_cancel_t *cancel = NULL;
    capture_t capture = {0};
    const char *packages[] = {"com.example.tv", "com.example.missing"};
    cadb_app_metadata_query_v2_t query = {packages, 2u, capture_metadata,
                                          &capture};

    peer.png_length = make_png(peer.png, sizeof(peer.png), 2u, false);
    setup(&peer, &adb, &net, &sync, &runner);

    cadb_err_t first_result =
        cadb_task_query_app_metadata_v2(runner, &query, NULL, &task);
    if (first_result != CADB_OK)
        fprintf(stderr, "metadata initial result: %s stage=%d cleanup=%s\n",
                cadb_err_str(first_result), (int)task.stage,
                cadb_err_str(task.cleanup_result));
    assert(first_result == CADB_OK);
    assert(task.kind == CADB_TASK_QUERY_APP_METADATA_V2 &&
           task.state == CADB_TASK_SUCCEEDED && task.task_id != 0u);
    assert(capture.task_ids[0] == task.task_id &&
           capture.task_ids[1] == task.task_id);
    assert(peer.last_stage == CADB_TASK_STAGE_COMPLETE &&
           peer.last_state == CADB_TASK_SUCCEEDED && peer.update_count >= 4u);
    assert(capture.count == 2u);
    assert(strcmp(capture.labels[0], "客厅电视") == 0);
    assert(capture.label_available[0] && capture.icon_available[0]);
    assert(capture.item_results[0] == CADB_OK);
    assert(capture.version_available[0] &&
           strcmp(capture.versions[0], "4.40.303") == 0);
    assert(capture.volume_available[0] && capture.app_bytes_available[0] &&
           capture.data_bytes_available[0] && capture.cache_bytes_available[0]);
    assert(strcmp(capture.volume_uuids[0],
                  "41217664-9172-527a-b3d5-edabb50a7d69") == 0);
    assert(capture.app_bytes[0] == UINT64_C(5368709120));
    assert(capture.data_bytes[0] == UINT64_C(9876543210));
    assert(capture.cache_bytes[0] == UINT64_C(1234567));
    assert(!capture.label_available[1] && !capture.icon_available[1]);
    assert(capture.item_results[1] == CADB_ERR_COMMAND_FAILED);
    assert(!capture.version_available[1] && !capture.app_bytes_available[1]);
    assert(peer.helper_pushes == 1u && peer.helper_runs == 1u &&
           peer.helper_removals == 1u && !peer.remote_helper_exists);
    assert(peer.metadata_extended_flag == 1u);

    /* Keep the original v1 result layout and task identity functional. */
    legacy_capture_t legacy_capture = {0};
    cadb_app_metadata_query_v1_t legacy_query = {
        packages, 2u, capture_metadata_v1, &legacy_capture
    };
    assert(cadb_task_query_app_metadata_v1(runner, &legacy_query, NULL,
                                           &task) == CADB_OK);
    assert(task.kind == CADB_TASK_QUERY_APP_METADATA_V1 &&
           task.state == CADB_TASK_SUCCEEDED);
    assert(legacy_capture.count == 2u && legacy_capture.first_task_id == task.task_id);
    assert(legacy_capture.first_label_available && legacy_capture.first_icon_available);
    assert(peer.metadata_extended_flag == 0u);

    capture = (capture_t){0};
    peer.icon_mode = 1u; /* invalid PNG CRC: label still survives */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_OK);
    assert(capture.count == 2u && capture.label_available[0] &&
           !capture.icon_available[0]);
    peer.icon_mode = 2u; /* beyond the per-icon byte cap */
    capture = (capture_t){0};
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_OK);
    assert(capture.label_available[0] && !capture.icon_available[0]);
    peer.icon_mode = 0u;

    capture = (capture_t){0};
    peer.metadata_mode = 1u; /* PackageManager can supply an empty versionName. */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) == CADB_OK);
    assert(capture.version_available[0] && capture.versions[0][0] == '\0');
    capture = (capture_t){0};
    peer.metadata_mode = 2u; /* Independent field availability. */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) == CADB_OK);
    assert(!capture.app_bytes_available[0] && capture.data_bytes_available[0] &&
           !capture.cache_bytes_available[0]);
    capture = (capture_t){0};
    peer.metadata_mode = 3u; /* Available zero is not the unavailable sentinel. */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) == CADB_OK);
    assert(capture.app_bytes_available[0] && capture.app_bytes[0] == 0u &&
           capture.data_bytes_available[0] && capture.data_bytes[0] == 0u &&
           capture.cache_bytes_available[0] && capture.cache_bytes[0] == 0u);
    capture = (capture_t){0};
    peer.metadata_mode = 4u; /* Permission failure leaves names/versions intact. */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) == CADB_OK);
    assert(capture.item_results[0] == CADB_ERR_PERMISSION_DENIED &&
           capture.version_available[0] && !capture.app_bytes_available[0]);
    peer.metadata_mode = 0u;

    capture = (capture_t){0};
    peer.metadata_mode = 5u; /* Preserve the full unsigned 64-bit wire value. */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) == CADB_OK);
    assert(capture.app_bytes_available[0] &&
           capture.app_bytes[0] == UINT64_MAX);
    peer.metadata_mode = 6u; /* Version may be absent while stats remain available. */
    capture = (capture_t){0};
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) == CADB_OK);
    assert(!capture.version_available[0] && capture.app_bytes_available[0]);
    peer.metadata_mode = 0u;

    capture = (capture_t){0};
    peer.label_mode = 1u; /* invalid UTF-8 name is unavailable, icon survives */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_OK);
    assert(!capture.label_available[0] && capture.icon_available[0]);
    peer.label_mode = 0u;

    peer.path_mode = 1u; /* untrusted path rejected; no helper deployed */
    capture = (capture_t){0};
    unsigned int pushes_before = peer.helper_pushes;
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_OK);
    assert(capture.count == 2u && capture.item_results[0] == CADB_ERR_PROTOCOL);
    assert(peer.helper_pushes == pushes_before);
    peer.path_mode = 0u;

    peer.path_mode = 2u; /* Adopted storage APK paths are accepted safely. */
    capture = (capture_t){0};
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_OK);
    assert(capture.count == 2u && capture.item_results[0] == CADB_OK);
    peer.path_mode = 0u;

    const char *bad_packages[] = {"com.example.tv;id"};
    query.package_names = bad_packages; query.package_count = 1u;
    unsigned int runs_before = peer.helper_runs;
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(peer.helper_runs == runs_before);
    query.package_names = packages; query.package_count = 2u;

    const char *too_many[CADB_APP_METADATA_V1_MAX_PACKAGES + 1u];
    for (size_t i = 0u; i < sizeof(too_many) / sizeof(too_many[0]); ++i)
        too_many[i] = "com.example.tv";
    query.package_names = too_many;
    query.package_count = sizeof(too_many) / sizeof(too_many[0]);
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_INVALID_ARGUMENT);
    query.package_names = packages;
    query.package_count = 2u;

    assert(cadb_cancel_create(&cancel) == CADB_OK);
    cadb_cancel_trigger(cancel);
    assert(cadb_task_query_app_metadata_v2(runner, &query, cancel, &task) ==
           CADB_ERR_CANCELLED);
    assert(task.state == CADB_TASK_CANCELLED);
    cadb_cancel_reset(cancel);

    peer.fail_mode = 1u;
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_TIMEOUT);
    peer.incoming_offset = peer.incoming_length = 0u;
    peer.fail_mode = 2u;
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_IO);
    peer.incoming_offset = peer.incoming_length = 0u;
    peer.fail_mode = 0u;

    peer.cleanup_exit = 1u;
    capture = (capture_t){0};
    cadb_err_t cleanup_test_result =
        cadb_task_query_app_metadata_v2(runner, &query, NULL, &task);
    if (cleanup_test_result != CADB_ERR_COMMAND_FAILED)
        fprintf(stderr, "cleanup result=%s cleanup=%s stage=%d\n",
                cadb_err_str(cleanup_test_result),
                cadb_err_str(task.cleanup_result), (int)task.stage);
    assert(cleanup_test_result == CADB_ERR_COMMAND_FAILED);
    assert(task.cleanup_result == CADB_ERR_COMMAND_FAILED);
    assert(capture.count == 2u);
    peer.cleanup_exit = 0u;

    peer.fail_mode = 3u; /* device helper exits with an error */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_COMMAND_FAILED);
    assert(task.cleanup_result == CADB_OK && !peer.remote_helper_exists);
    peer.fail_mode = 0u;

    peer.fail_mode = 4u; /* malformed helper frame is rejected and cleaned up */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_PROTOCOL);
    assert(task.cleanup_result == CADB_OK && !peer.remote_helper_exists);
    peer.fail_mode = 0u;

    peer.fail_mode = 5u; /* stdout beyond the bounded helper buffer is rejected */
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_PROTOCOL);
    assert(task.cleanup_result == CADB_OK && !peer.remote_helper_exists);
    peer.fail_mode = 0u;

    capture.callback_result = CADB_ERR_INTERNAL;
    capture.count = 0u;
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_INTERNAL);
    assert(capture.count == 1u && !peer.remote_helper_exists);
    capture.callback_result = CADB_OK;

    peer.progress_result = CADB_ERR_INTERNAL;
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_INTERNAL);
    assert(peer.helper_removals >= 4u && !peer.remote_helper_exists);
    peer.progress_result = CADB_OK;

    peer.zero_sync_send = true;
    assert(cadb_task_query_app_metadata_v2(runner, &query, NULL, &task) ==
           CADB_ERR_IO);
    assert(!peer.remote_helper_exists);

    peer.cancel_during_progress = cancel;
    assert(cadb_task_query_app_metadata_v2(runner, &query, cancel, &task) ==
           CADB_ERR_CANCELLED);
    assert(task.state == CADB_TASK_CANCELLED && !peer.remote_helper_exists);
    peer.cancel_during_progress = NULL;
    cadb_cancel_destroy(cancel);
    teardown(adb, net, sync, runner);
    puts("app metadata tests passed");
    return 0;
}

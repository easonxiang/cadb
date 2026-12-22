/* SPDX-License-Identifier: MIT */
#include "cadb/task.h"
#include "cadb/apps.h"
#include "cadb_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cadb_app_metadata_helper_dex.h"

struct cadb_task_runner {
    cadb_task_config_t config;
    uint64_t next_id;
};

static void finish_task_with_id(cadb_task_info_t *out_task,
                                cadb_task_kind_t kind,
                                cadb_task_stage_t stage, cadb_err_t err,
                                uint64_t task_id)
{
    if (out_task != NULL) {
        out_task->task_id = task_id;
        out_task->kind = kind;
        out_task->result = err;
        out_task->state =
            (err == CADB_OK)
                ? CADB_TASK_SUCCEEDED
                : ((err == CADB_ERR_CANCELLED) ? CADB_TASK_CANCELLED
                                               : CADB_TASK_FAILED);
        out_task->stage = stage;
        out_task->cleanup_result = CADB_OK;
    }
}

static void report_task_update(cadb_task_runner_t *runner, uint64_t task_id,
                               cadb_task_kind_t kind,
                               cadb_task_stage_t stage,
                               cadb_task_state_t state, cadb_err_t result,
                               cadb_err_t cleanup_result)
{
    cadb_task_info_t update;

    if (runner == NULL || runner->config.update == NULL) {
        return;
    }
    update.task_id = task_id;
    update.kind = kind;
    update.state = state;
    update.result = result;
    update.stage = stage;
    update.cleanup_result = cleanup_result;
    runner->config.update(runner->config.progress_context, &update);
}

static void finish_task(cadb_task_runner_t *runner, cadb_task_info_t *out_task,
                        cadb_task_kind_t kind, cadb_task_stage_t stage,
                        cadb_err_t err)
{
    uint64_t task_id = runner != NULL ? runner->next_id++ : 0u;
    finish_task_with_id(out_task, kind, stage, err, task_id);
}

typedef struct task_progress_context {
    cadb_task_runner_t *runner;
    uint64_t task_id;
    /* Aggregated split-install progress: bytes from completed files and
     * the total across every APK in the set. */
    uint64_t completed_base;
    uint64_t total_bytes;
    bool aggregate;
    uint32_t last_percent;
    bool emitted;
} task_progress_context_t;

static cadb_err_t forward_task_progress(void *context,
                                        const cadb_progress_t *progress)
{
    task_progress_context_t *task_context = context;

    cadb_progress_t aggregated;

    if (task_context == NULL || task_context->runner == NULL ||
        task_context->runner->config.progress == NULL) {
        return CADB_OK;
    }
    if (task_context->aggregate) {
        aggregated.completed_bytes =
            task_context->completed_base + progress->completed_bytes;
        if (aggregated.completed_bytes > task_context->total_bytes) {
            aggregated.completed_bytes = task_context->total_bytes;
        }
        aggregated.total_bytes = task_context->total_bytes;
        aggregated.percent =
            aggregated.total_bytes > 0u
                ? (uint32_t)(aggregated.completed_bytes * 100u /
                             aggregated.total_bytes)
                : 100u;
        progress = &aggregated;
    }
    task_context->emitted = true;
    task_context->last_percent = progress->percent;
    return task_context->runner->config.progress(
        task_context->runner->config.progress_context, task_context->task_id,
        progress);
}

static cadb_err_t run_shell(cadb_task_runner_t *runner, const char *command,
                            uint8_t *output, size_t capacity,
                            size_t *out_length,
                            cadb_shell_v2_result_t *out_result,
                            const cadb_cancel_t *cancel)
{
    cadb_shell_v2_result_t result = {0};
    cadb_shell_v2_result_t *result_out =
        out_result != NULL ? out_result : &result;
    cadb_err_t err;

    err = cadb_exec_shell_v2(runner->config.adb, command, output, capacity,
                             NULL, 0u, result_out, cancel);
    if (err != CADB_OK) {
        return err;
    }
    if (out_length != NULL) {
        *out_length = result_out->stdout_length;
    }
    if (result_out->exit_code < 0) {
        return CADB_ERR_PROTOCOL;
    }
    if (result_out->exit_code != 0) {
        return CADB_ERR_COMMAND_FAILED;
    }
    return CADB_OK;
}

static void copy_next_line(char *destination, size_t capacity,
                           const uint8_t *source, size_t length,
                           size_t *offset)
{
    size_t start;
    size_t end;
    size_t count;

    if (destination == NULL || capacity == 0u || offset == NULL ||
        *offset >= length) {
        return;
    }
    destination[0] = '\0';

    start = *offset;
    while (*offset < length && source[*offset] != '\r' &&
           source[*offset] != '\n') {
        ++(*offset);
    }
    end = *offset;

    count = end - start;
    if (count >= capacity) {
        count = capacity - 1u;
    }
    if (count > 0u) {
        memcpy(destination, source + start, count);
    }
    destination[count] = '\0';

    if (*offset < length) {
        uint8_t sep = source[(*offset)++];
        if (sep == '\r' && *offset < length && source[*offset] == '\n') {
            ++(*offset);
        }
    }
}

cadb_err_t cadb_task_runner_create(const cadb_task_config_t *config,
                                   cadb_task_runner_t **out_runner)
{
    cadb_task_runner_t *runner;

    if (config == NULL || out_runner == NULL || config->adb == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_runner = NULL;

    runner = calloc(1, sizeof(*runner));
    if (runner == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    runner->config = *config;
    runner->next_id = 1u;

    *out_runner = runner;
    return CADB_OK;
}

void cadb_task_runner_destroy(cadb_task_runner_t *runner)
{
    free(runner);
}

cadb_err_t cadb_task_exec_command(cadb_task_runner_t *runner,
                                  const char *command,
                                  const cadb_cancel_t *cancel,
                                  cadb_task_info_t *out_task)
{
    cadb_err_t err;

    if (runner == NULL || command == NULL || *command == '\0' ||
        strchr(command, '\n') != NULL || strchr(command, '\r') != NULL) {
        err = CADB_ERR_INVALID_ARGUMENT;
    } else {
        err = run_shell(runner, command, NULL, 0u, NULL, NULL, cancel);
    }

    finish_task(runner, out_task, CADB_TASK_EXEC_COMMAND, CADB_TASK_STAGE_NONE,
                err);
    return err;
}

cadb_err_t cadb_task_send_key(cadb_task_runner_t *runner, uint32_t key_code,
                              const cadb_cancel_t *cancel,
                              cadb_task_info_t *out_task)
{
    char command[64];
    cadb_err_t err;

    if (runner == NULL || key_code > 1000u) {
        err = CADB_ERR_INVALID_ARGUMENT;
    } else {
        (void)snprintf(command, sizeof(command), "input keyevent %u",
                       (unsigned int)key_code);
        err = run_shell(runner, command, NULL, 0u, NULL, NULL, cancel);
    }

    finish_task(runner, out_task, CADB_TASK_SEND_KEY, CADB_TASK_STAGE_NONE,
                err);
    return err;
}

cadb_err_t cadb_task_send_text(cadb_task_runner_t *runner,
                               const char *utf8_text,
                               const cadb_cancel_t *cancel,
                               cadb_task_info_t *out_task)
{
    char command[2048];
    size_t used = 0;
    size_t i;
    cadb_err_t err = CADB_OK;

    if (runner == NULL || utf8_text == NULL || *utf8_text == '\0') {
        err = CADB_ERR_INVALID_ARGUMENT;
        goto done;
    }

    memcpy(command, "input text '", 12);
    used = 12;

    for (i = 0; utf8_text[i] != '\0'; ++i) {
        unsigned char ch = (unsigned char)utf8_text[i];
        if (ch < 0x20u || ch == 0x7fu) {
            err = CADB_ERR_INVALID_ARGUMENT;
            break;
        }
        if (ch == '\'') {
            if (used + 4u >= sizeof(command)) {
                err = CADB_ERR_INVALID_ARGUMENT;
                break;
            }
            command[used++] = '\'';
            command[used++] = '\\';
            command[used++] = '\'';
            command[used++] = '\'';
        } else {
            if (used + 1u >= sizeof(command)) {
                err = CADB_ERR_INVALID_ARGUMENT;
                break;
            }
            command[used++] = (char)ch;
        }
    }

    if (err == CADB_OK) {
        if (used + 2u > sizeof(command)) {
            err = CADB_ERR_INVALID_ARGUMENT;
            goto done;
        }
        command[used++] = '\'';
        command[used] = '\0';
        err = run_shell(runner, command, NULL, 0u, NULL, NULL, cancel);
    }

done:
    finish_task(runner, out_task, CADB_TASK_SEND_TEXT, CADB_TASK_STAGE_NONE,
                err);
    return err;
}

cadb_err_t cadb_task_query_device(cadb_task_runner_t *runner,
                                  const cadb_cancel_t *cancel,
                                  cadb_device_info_t *out_device)
{
    uint8_t response[2048];
    size_t length = 0;
    size_t offset = 0;
    cadb_err_t err;

    if (runner == NULL || out_device == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    memset(out_device, 0, sizeof(*out_device));

    err = run_shell(
        runner,
        "settings get global device_name;"
        "getprop ro.product.model;"
        "getprop ro.product.brand;"
        "getprop ro.product.manufacturer;"
        "getprop ro.build.version.release;"
        "getprop ro.build.version.sdk;"
        "getprop ro.product.cpu.abi;"
        "getprop ro.serialno;"
        "getprop ro.product.device",
        response, sizeof(response) - 1u, &length, NULL, cancel);
    if (err != CADB_OK) {
        return err;
    }
    if (length >= sizeof(response)) {
        return CADB_ERR_PROTOCOL;
    }

    copy_next_line(out_device->name, sizeof(out_device->name), response, length,
                   &offset);
    copy_next_line(out_device->model, sizeof(out_device->model), response,
                   length, &offset);
    copy_next_line(out_device->brand, sizeof(out_device->brand), response,
                   length, &offset);
    copy_next_line(out_device->manufacturer, sizeof(out_device->manufacturer),
                   response, length, &offset);
    copy_next_line(out_device->android_version,
                   sizeof(out_device->android_version), response, length,
                   &offset);
    copy_next_line(out_device->api_level, sizeof(out_device->api_level),
                   response, length, &offset);
    copy_next_line(out_device->architecture, sizeof(out_device->architecture),
                   response, length, &offset);
    copy_next_line(out_device->serial, sizeof(out_device->serial), response,
                   length, &offset);
    copy_next_line(out_device->device, sizeof(out_device->device), response,
                   length, &offset);

    if (strcmp(out_device->name, "null") == 0) {
        out_device->name[0] = '\0';
    }
    if (out_device->name[0] == '\0') {
        size_t model_len = strlen(out_device->model);
        if (model_len >= sizeof(out_device->name)) {
            model_len = sizeof(out_device->name) - 1u;
        }
        memcpy(out_device->name, out_device->model, model_len);
        out_device->name[model_len] = '\0';
    }

    out_device->kind = CADB_DEVICE_KIND_GENERIC_LAN;
    out_device->state = CADB_DEVICE_READY;
    return CADB_OK;
}

typedef struct install_request_view {
    const char *const *local_apk_paths;
    const char *const *remote_temp_paths;
    size_t apk_count;
    char *install_output;
    size_t install_output_capacity;
    size_t *install_output_length;
    bool *install_output_truncated;
    cadb_task_kind_t kind;
    bool multiple;
} install_request_view_t;

static cadb_err_t local_file_size(const char *path, uint64_t *out_size)
{
    FILE *file = fopen(path, "rb");
    long size;

    if (file == NULL) {
        return CADB_ERR_IO;
    }
    if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 ||
        (uint64_t)size > UINT32_MAX) {
        (void)fclose(file);
        return CADB_ERR_IO;
    }
    (void)fclose(file);
    *out_size = (uint64_t)size;
    return CADB_OK;
}

/* Removes every listed remote temp file best effort, continuing past
 * individual failures. Returns the first cleanup error, if any. */
static cadb_err_t cleanup_remote_files(cadb_task_runner_t *runner,
                                       const char *const *remote_paths,
                                       size_t count)
{
    cadb_err_t first_err = CADB_OK;
    size_t i;

    for (i = 0; i < count; ++i) {
        cadb_err_t err = cadb_sync_remove_remote(runner->config.sync,
                                                 remote_paths[i], NULL);
        if (first_err == CADB_OK && err != CADB_OK) {
            first_err = err;
        }
    }
    return first_err;
}

static cadb_err_t task_install_common(cadb_task_runner_t *runner,
                                      const install_request_view_t *request,
                                      const cadb_cancel_t *cancel,
                                      cadb_task_info_t *out_task)
{
    cadb_err_t err = CADB_OK;
    cadb_err_t cleanup_err = CADB_OK;
    cadb_task_stage_t stage = CADB_TASK_STAGE_NONE;
    cadb_task_stage_t primary_stage = CADB_TASK_STAGE_NONE;
    char *command = NULL;
    uint8_t response[2048];
    size_t length = 0;
    uint64_t task_id = runner != NULL ? runner->next_id++ : 0u;
    task_progress_context_t progress_context = {runner, task_id, 0u, 0u,
                                                false, 0u, false};
    cadb_shell_v2_result_t shell_result = {0};
    uint64_t file_sizes[CADB_INSTALL_MULTIPLE_MAX_APKS] = {0};
    size_t pushed = 0;
    size_t i;

    if (request->install_output_length != NULL) {
        *request->install_output_length = 0;
    }
    if (request->install_output_truncated != NULL) {
        *request->install_output_truncated = false;
    }
    if (request->install_output != NULL &&
        request->install_output_capacity > 0u) {
        request->install_output[0] = '\0';
    }

    if (runner == NULL || runner->config.sync == NULL ||
        request->local_apk_paths == NULL ||
        request->remote_temp_paths == NULL || request->apk_count == 0u ||
        request->apk_count > CADB_INSTALL_MULTIPLE_MAX_APKS ||
        (request->install_output == NULL &&
         request->install_output_capacity > 0u)) {
        err = CADB_ERR_INVALID_ARGUMENT;
        goto done;
    }
    for (i = 0; i < request->apk_count; ++i) {
        size_t j;

        if (request->local_apk_paths[i] == NULL ||
            request->local_apk_paths[i][0] == '\0' ||
            !cadb_is_safe_remote_path(request->remote_temp_paths[i]) ||
            (request->multiple &&
             strlen(request->remote_temp_paths[i]) > 1190u)) {
            err = CADB_ERR_INVALID_ARGUMENT;
            goto done;
        }
        for (j = i + 1u; j < request->apk_count; ++j) {
            if (request->remote_temp_paths[j] != NULL &&
                strcmp(request->remote_temp_paths[i],
                       request->remote_temp_paths[j]) == 0) {
                err = CADB_ERR_INVALID_ARGUMENT;
                goto done;
            }
        }
    }

    /* Build the install command up front so an over-long command fails
     * before any file is transferred. */
    {
        const char *prefix = request->multiple
                                 ? "pm install-multiple -r --"
                                 : "pm install -r --";
        size_t command_length = strlen(prefix);
        size_t offset;
        uint32_t max_payload = cadb_get_max_payload(runner->config.adb);

        for (i = 0; i < request->apk_count; ++i) {
            command_length += 1u + strlen(request->remote_temp_paths[i]);
        }
        if (max_payload > 0u &&
            command_length + strlen("shell,v2:") + 1u > max_payload) {
            err = CADB_ERR_INVALID_ARGUMENT;
            goto done;
        }
        command = malloc(command_length + 1u);
        if (command == NULL) {
            err = CADB_ERR_NO_MEMORY;
            goto done;
        }
        memcpy(command, prefix, strlen(prefix));
        offset = strlen(prefix);
        for (i = 0; i < request->apk_count; ++i) {
            size_t path_length = strlen(request->remote_temp_paths[i]);

            command[offset++] = ' ';
            memcpy(command + offset, request->remote_temp_paths[i],
                   path_length);
            offset += path_length;
        }
        command[offset] = '\0';
    }

    stage = CADB_TASK_STAGE_FILE_TRANSFER;
    report_task_update(runner, task_id, request->kind, stage,
                       CADB_TASK_RUNNING, CADB_OK, CADB_OK);

    /* Check every local file before transferring any of them, and total
     * their sizes for aggregated progress reporting. */
    for (i = 0; i < request->apk_count; ++i) {
        err = local_file_size(request->local_apk_paths[i], &file_sizes[i]);
        if (err != CADB_OK) {
            goto done;
        }
        progress_context.total_bytes += file_sizes[i];
    }
    progress_context.aggregate = request->multiple;

    for (i = 0; i < request->apk_count; ++i) {
        cadb_err_t push_cleanup_err = CADB_OK;
        bool push_cleanup_attempted = false;

        err = cadb_sync_push_file_with_progress_ex(
            runner->config.sync, request->local_apk_paths[i],
            request->remote_temp_paths[i], 0644u,
            runner->config.progress != NULL ? forward_task_progress : NULL,
            &progress_context, cancel, &push_cleanup_err,
            &push_cleanup_attempted);
        if (err != CADB_OK) {
            /* The failed push already attempted removal of its own remote
             * file; remove the splits pushed before it as well. */
            cleanup_err = cleanup_remote_files(
                runner, request->remote_temp_paths, pushed);
            if (cleanup_err == CADB_OK) {
                cleanup_err = push_cleanup_err;
            }
            if (pushed > 0u || push_cleanup_attempted) {
                report_task_update(runner, task_id, request->kind,
                                   CADB_TASK_STAGE_CLEANUP, CADB_TASK_RUNNING,
                                   err, cleanup_err);
            }
            goto done;
        }
        pushed++;
        progress_context.completed_base += file_sizes[i];
    }

    /* Empty trailing splits produce no transfer progress; report the
     * completed aggregate once so observers reach 100%. */
    if (request->multiple && runner->config.progress != NULL &&
        (!progress_context.emitted ||
         progress_context.last_percent < 100u)) {
        cadb_progress_t progress = {progress_context.total_bytes,
                                    progress_context.total_bytes, 100u};

        err = runner->config.progress(runner->config.progress_context,
                                      task_id, &progress);
        if (err != CADB_OK) {
            cleanup_err = cleanup_remote_files(
                runner, request->remote_temp_paths, pushed);
            report_task_update(runner, task_id, request->kind,
                               CADB_TASK_STAGE_CLEANUP, CADB_TASK_RUNNING,
                               err, cleanup_err);
            goto done;
        }
    }

    stage = CADB_TASK_STAGE_INSTALL_COMMAND;
    report_task_update(runner, task_id, request->kind, stage,
                       CADB_TASK_RUNNING, CADB_OK, CADB_OK);
    err = run_shell(runner, command, response, sizeof(response), &length,
                    &shell_result, cancel);
    if (err == CADB_ERR_COMMAND_FAILED) {
        err = CADB_ERR_INSTALL;
    }

    if (request->install_output != NULL &&
        request->install_output_capacity > 0u) {
        size_t copied = length < request->install_output_capacity - 1u
                            ? length
                            : request->install_output_capacity - 1u;
        if (copied > 0u) {
            memcpy(request->install_output, response, copied);
        }
        request->install_output[copied] = '\0';
        if (request->install_output_length != NULL) {
            *request->install_output_length = copied;
        }
        if (request->install_output_truncated != NULL) {
            *request->install_output_truncated = shell_result.stdout_truncated ||
                                                 copied < length;
        }
    } else if (request->install_output_truncated != NULL) {
        *request->install_output_truncated =
            shell_result.stdout_total_bytes > 0u;
    }

    if (err == CADB_OK) {
        stage = CADB_TASK_STAGE_COMPLETE;
    }

    primary_stage = stage;
    stage = CADB_TASK_STAGE_CLEANUP;
    report_task_update(runner, task_id, request->kind, stage,
                       CADB_TASK_RUNNING, CADB_OK, CADB_OK);
    cleanup_err = cleanup_remote_files(runner, request->remote_temp_paths,
                                       pushed);
    if (err == CADB_OK && cleanup_err != CADB_OK) {
        err = cleanup_err;
        stage = CADB_TASK_STAGE_CLEANUP;
    } else {
        stage = primary_stage;
    }
    if (err == CADB_OK) {
        stage = CADB_TASK_STAGE_COMPLETE;
    }
done:
    free(command);
    finish_task_with_id(out_task, request->kind, stage, err, task_id);
    if (out_task != NULL) {
        out_task->cleanup_result = cleanup_err;
        report_task_update(runner, task_id, request->kind, out_task->stage,
                           out_task->state, out_task->result,
                           out_task->cleanup_result);
    } else {
        cadb_task_state_t state =
            err == CADB_OK
                ? CADB_TASK_SUCCEEDED
                : ((err == CADB_ERR_CANCELLED) ? CADB_TASK_CANCELLED
                                               : CADB_TASK_FAILED);
        report_task_update(runner, task_id, request->kind, stage, state, err,
                           cleanup_err);
    }
    return err;
}

cadb_err_t cadb_task_install_apk(cadb_task_runner_t *runner,
                                 const cadb_install_apk_request_t *request,
                                 const cadb_cancel_t *cancel,
                                 cadb_task_info_t *out_task)
{
    const char *local_paths[1];
    const char *remote_paths[1];
    install_request_view_t view = {0};

    if (request == NULL) {
        view.kind = CADB_TASK_INSTALL_APK;
        return task_install_common(runner, &view, cancel, out_task);
    }
    local_paths[0] = request->local_apk_path;
    remote_paths[0] = request->remote_temp_path;
    view.local_apk_paths = local_paths;
    view.remote_temp_paths = remote_paths;
    view.apk_count = 1u;
    view.install_output = request->install_output;
    view.install_output_capacity = request->install_output_capacity;
    view.install_output_length = request->install_output_length;
    view.install_output_truncated = request->install_output_truncated;
    view.kind = CADB_TASK_INSTALL_APK;
    view.multiple = false;
    return task_install_common(runner, &view, cancel, out_task);
}

cadb_err_t cadb_task_install_multiple(
    cadb_task_runner_t *runner,
    const cadb_install_multiple_request_t *request,
    const cadb_cancel_t *cancel, cadb_task_info_t *out_task)
{
    install_request_view_t view = {0};

    view.kind = CADB_TASK_INSTALL_MULTIPLE;
    view.multiple = true;
    if (request != NULL) {
        view.local_apk_paths = request->local_apk_paths;
        view.remote_temp_paths = request->remote_temp_paths;
        view.apk_count = request->apk_count;
        view.install_output = request->install_output;
        view.install_output_capacity = request->install_output_capacity;
        view.install_output_length = request->install_output_length;
        view.install_output_truncated = request->install_output_truncated;
    }
    return task_install_common(runner, &view, cancel, out_task);
}

#define CADB_APP_LIST_CAPTURE_CAPACITY (64u * 1024u)

static bool valid_package_name(const char *value)
{
    const unsigned char *p = (const unsigned char *)value;
    bool segment_start = true;

    if (value == NULL || *value == '\0' || strlen(value) >=
        CADB_APP_PACKAGE_NAME_CAPACITY) {
        return false;
    }
    for (; *p != '\0'; ++p) {
        if (*p == '.') {
            if (segment_start) {
                return false;
            }
            segment_start = true;
        } else if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                   (*p >= '0' && *p <= '9') || *p == '_') {
            if (segment_start && *p >= '0' && *p <= '9') {
                return false;
            }
            segment_start = false;
        } else {
            return false;
        }
    }
    return !segment_start;
}

static bool valid_app_keyword(const char *value)
{
    const unsigned char *p = (const unsigned char *)value;
    if (value == NULL) {
        return true;
    }
    if (strlen(value) >= CADB_APP_PACKAGE_NAME_CAPACITY) {
        return false;
    }
    for (; *p != '\0'; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '.')) {
            return false;
        }
    }
    return true;
}

static bool package_in_listing(const uint8_t *data, size_t length,
                               const char *package_name)
{
    size_t offset = 0u;
    char line[CADB_APP_PACKAGE_NAME_CAPACITY + 32u];

    while (offset < length) {
        size_t start = offset;
        while (offset < length && data[offset] != '\n' && data[offset] != '\r') {
            ++offset;
        }
        size_t line_length = offset - start;
        if (line_length >= sizeof(line)) {
            return false;
        }
        memcpy(line, data + start, line_length);
        line[line_length] = '\0';
        if (strncmp(line, "package:", 8u) == 0) {
            char *name = line + 8u;
            char *space = strpbrk(name, " \t");
            if (space != NULL) {
                *space = '\0';
            }
            if (strcmp(name, package_name) == 0) {
                return true;
            }
        }
        while (offset < length && (data[offset] == '\n' || data[offset] == '\r')) {
            ++offset;
        }
    }
    return false;
}

static bool is_valid_package_listing(const uint8_t *data, size_t length,
                                     bool require_at_least_one)
{
    size_t offset = 0u;
    size_t package_count = 0u;
    char line[CADB_APP_PACKAGE_NAME_CAPACITY + 64u];

    while (offset < length) {
        size_t start = offset;
        char *name;
        char *space;
        while (offset < length && data[offset] != '\n' && data[offset] != '\r') {
            ++offset;
        }
        size_t line_length = offset - start;
        while (offset < length && (data[offset] == '\n' || data[offset] == '\r')) {
            ++offset;
        }
        if (line_length == 0u) continue;
        if (line_length >= sizeof(line)) return false;
        memcpy(line, data + start, line_length);
        line[line_length] = '\0';
        if (strncmp(line, "package:", 8u) != 0) return false;
        name = line + 8u;
        space = strpbrk(name, " \t");
        if (space != NULL) *space = '\0';
        if (!valid_package_name(name)) return false;
        ++package_count;
    }
    return !require_at_least_one || package_count > 0u;
}

static cadb_err_t get_package_listing(cadb_task_runner_t *runner,
                                      const char *command,
                                      uint8_t *buffer, size_t capacity,
                                      size_t *length, bool *truncated,
                                      const cadb_cancel_t *cancel)
{
    cadb_shell_v2_result_t shell_result = {0};
    cadb_err_t err = run_shell(runner, command, buffer, capacity, length,
                               &shell_result, cancel);
    if (truncated != NULL) {
        *truncated = shell_result.stdout_truncated;
    }
    return err;
}

static bool parse_package_line(const uint8_t *data, size_t length,
                               size_t *offset, cadb_app_info_t *app)
{
    char line[CADB_APP_PACKAGE_NAME_CAPACITY + 64u];
    size_t start = *offset;
    size_t end;
    size_t line_length;
    const char *version;

    while (*offset < length && data[*offset] != '\n' && data[*offset] != '\r') {
        ++*offset;
    }
    end = *offset;
    while (*offset < length && (data[*offset] == '\n' || data[*offset] == '\r')) {
        ++*offset;
    }
    line_length = end - start;
    if (line_length == 0u) {
        return true;
    }
    if (line_length >= sizeof(line)) {
        return false;
    }
    memcpy(line, data + start, line_length);
    line[line_length] = '\0';
    if (strncmp(line, "package:", 8u) != 0) {
        return false;
    }
    char *name = line + 8u;
    char *space = strpbrk(name, " \t");
    if (space != NULL) {
        *space = '\0';
        version = strstr(space + 1u, "versionCode:");
        if (version == NULL) {
            version = strstr(space + 1u, "versionCode=");
        }
        if (version != NULL) {
            const char *digits = version + 12u;
            char *tail = NULL;
            errno = 0;
            unsigned long long parsed = strtoull(digits, &tail, 10);
            if (errno != ERANGE && parsed != ULLONG_MAX && tail != digits &&
                (*tail == '\0' || *tail == ' ' || *tail == '\t')) {
                app->version_code = (uint64_t)parsed;
                app->available_fields |= CADB_APP_FIELD_VERSION_CODE;
            }
        }
    }
    if (!valid_package_name(name)) {
        return false;
    }
    memcpy(app->package_name, name, strlen(name) + 1u);
    return true;
}

static void copy_task_text(cadb_task_text_output_t *output,
                           const uint8_t *source, size_t source_length,
                           uint64_t source_total, bool source_truncated)
{
    size_t copied = 0u;
    if (output == NULL) {
        return;
    }
    output->length = 0u;
    output->truncated = source_truncated || source_total > source_length;
    if (output->data == NULL || output->capacity == 0u) {
        output->truncated = output->truncated || source_total > 0u;
        return;
    }
    copied = source_length < output->capacity - 1u
                 ? source_length
                 : output->capacity - 1u;
    if (copied > 0u) {
        memcpy(output->data, source, copied);
    }
    output->data[copied] = '\0';
    output->length = copied;
    output->truncated = output->truncated || copied < source_length ||
                        source_total > copied;
}

static cadb_err_t run_app_mutation(cadb_task_runner_t *runner,
                                   const cadb_app_operation_t *request,
                                   const char *operation,
                                   cadb_task_kind_t kind,
                                   cadb_task_stage_t stage,
                                   cadb_task_command_output_t *out_output,
                                   const cadb_cancel_t *cancel,
                                   cadb_task_info_t *out_task)
{
    uint8_t system_packages[CADB_APP_LIST_CAPTURE_CAPACITY];
    uint8_t stdout_buffer[4096];
    uint8_t stderr_buffer[4096];
    size_t system_length = 0u;
    bool system_truncated = false;
    char command[CADB_APP_PACKAGE_NAME_CAPACITY + 64u];
    cadb_shell_v2_result_t shell_result = {0};
    cadb_err_t err;
    uint64_t task_id = runner != NULL ? runner->next_id++ : 0u;

    if (out_output != NULL) {
        out_output->exit_code = -1;
        if (out_output->stdout_output.data != NULL && out_output->stdout_output.capacity > 0u) {
            out_output->stdout_output.data[0] = '\0';
        }
        if (out_output->stderr_output.data != NULL && out_output->stderr_output.capacity > 0u) {
            out_output->stderr_output.data[0] = '\0';
        }
        out_output->stdout_output.length = 0u;
        out_output->stderr_output.length = 0u;
        out_output->stdout_output.truncated = false;
        out_output->stderr_output.truncated = false;
    }
    if (runner == NULL || request == NULL ||
        !valid_package_name(request->package_name) ||
        (out_output != NULL &&
         ((out_output->stdout_output.data == NULL && out_output->stdout_output.capacity > 0u) ||
          (out_output->stderr_output.data == NULL && out_output->stderr_output.capacity > 0u)))) {
        err = CADB_ERR_INVALID_ARGUMENT;
        goto done;
    }

    report_task_update(runner, task_id, kind, stage, CADB_TASK_RUNNING,
                       CADB_OK, CADB_OK);
    bool check_system_protection =
        strcmp(operation, "uninstall") == 0 ||
        strcmp(operation, "disable") == 0 ||
        strcmp(operation, "clear_data") == 0;
    if (check_system_protection && !request->allow_system_apps) {
        err = get_package_listing(
            runner, "pm list packages --user 0 -s", system_packages,
            sizeof(system_packages), &system_length, &system_truncated, cancel);
        if (err != CADB_OK) {
            goto done;
        }
        if (system_truncated) {
            err = CADB_ERR_PROTOCOL;
            goto done;
        }
        if (!is_valid_package_listing(system_packages, system_length, true)) {
            err = CADB_ERR_PROTOCOL;
            goto done;
        }
        if (package_in_listing(system_packages, system_length,
                               request->package_name)) {
            err = CADB_ERR_PERMISSION_DENIED;
            goto done;
        }
    }
    if (strcmp(operation, "uninstall") == 0) {
        (void)snprintf(command, sizeof(command), "pm uninstall --user 0 %s",
                       request->package_name);
    } else if (strcmp(operation, "enable") == 0) {
        (void)snprintf(command, sizeof(command), "pm enable --user 0 %s",
                       request->package_name);
    } else if (strcmp(operation, "disable") == 0) {
        (void)snprintf(command, sizeof(command), "pm disable-user --user 0 %s",
                       request->package_name);
    } else if (strcmp(operation, "launch") == 0) {
        (void)snprintf(command, sizeof(command),
                       "monkey -p %s -c android.intent.category.LAUNCHER 1",
                       request->package_name);
    } else if (strcmp(operation, "force_stop") == 0) {
        (void)snprintf(command, sizeof(command), "am force-stop --user 0 %s",
                       request->package_name);
    } else if (strcmp(operation, "clear_cache") == 0) {
        (void)snprintf(command, sizeof(command), "pm clear --cache-only %s",
                       request->package_name);
    } else if (strcmp(operation, "clear_data") == 0) {
        (void)snprintf(command, sizeof(command), "pm clear --user 0 %s",
                       request->package_name);
    } else {
        err = CADB_ERR_INVALID_ARGUMENT;
        goto done;
    }
    err = cadb_exec_shell_v2(runner->config.adb, command, stdout_buffer,
                             sizeof(stdout_buffer), stderr_buffer,
                             sizeof(stderr_buffer), &shell_result, cancel);
    if (err == CADB_OK) {
        if (out_output != NULL) {
            out_output->exit_code = shell_result.exit_code;
            copy_task_text(&out_output->stdout_output, stdout_buffer,
                           shell_result.stdout_length,
                           shell_result.stdout_total_bytes,
                           shell_result.stdout_truncated);
            copy_task_text(&out_output->stderr_output, stderr_buffer,
                           shell_result.stderr_length,
                           shell_result.stderr_total_bytes,
                           shell_result.stderr_truncated);
        }
        if (shell_result.exit_code < 0) {
            err = CADB_ERR_PROTOCOL;
        } else if (shell_result.exit_code != 0) {
            if (strcmp(operation, "clear_cache") == 0 &&
                (strstr((const char *)stderr_buffer, "Unknown option") != NULL ||
                 strstr((const char *)stdout_buffer, "Unknown option") != NULL ||
                 strstr((const char *)stderr_buffer, "IllegalArgumentException") != NULL)) {
                err = CADB_ERR_NOT_SUPPORTED;
            } else {
                err = CADB_ERR_COMMAND_FAILED;
            }
        }
    }
done:
    finish_task_with_id(out_task, kind,
                        err == CADB_OK ? CADB_TASK_STAGE_COMPLETE : stage,
                        err, task_id);
    cadb_task_info_t final_task;
    finish_task_with_id(&final_task, kind,
                        err == CADB_OK ? CADB_TASK_STAGE_COMPLETE : stage,
                        err, task_id);
    report_task_update(runner, task_id, kind, final_task.stage,
                       final_task.state, err, CADB_OK);
    return err;
}

static cadb_err_t task_mutate_app(cadb_task_runner_t *runner,
                                  const cadb_app_operation_t *request,
                                  const char *operation,
                                  cadb_task_kind_t kind,
                                  cadb_task_stage_t stage,
                                  cadb_task_command_output_t *output,
                                  const cadb_cancel_t *cancel,
                                  cadb_task_info_t *task)
{
    return run_app_mutation(runner, request, operation, kind, stage, output,
                            cancel, task);
}

cadb_err_t cadb_task_uninstall_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task)
{
    return task_mutate_app(runner, request, "uninstall",
                           CADB_TASK_UNINSTALL_APP,
                           CADB_TASK_STAGE_UNINSTALL_APP, out_output, cancel,
                           out_task);
}

cadb_err_t cadb_task_enable_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task)
{
    return task_mutate_app(runner, request, "enable", CADB_TASK_ENABLE_APP,
                           CADB_TASK_STAGE_ENABLE_APP, out_output, cancel,
                           out_task);
}

cadb_err_t cadb_task_disable_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task)
{
    return task_mutate_app(runner, request, "disable", CADB_TASK_DISABLE_APP,
                           CADB_TASK_STAGE_DISABLE_APP, out_output, cancel,
                           out_task);
}

cadb_err_t cadb_task_launch_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task)
{
    return task_mutate_app(runner, request, "launch", CADB_TASK_LAUNCH_APP,
                           CADB_TASK_STAGE_LAUNCH_APP, out_output, cancel,
                           out_task);
}

cadb_err_t cadb_task_force_stop_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task)
{
    return task_mutate_app(runner, request, "force_stop",
                           CADB_TASK_FORCE_STOP_APP,
                           CADB_TASK_STAGE_FORCE_STOP_APP, out_output, cancel,
                           out_task);
}

cadb_err_t cadb_task_clear_app_cache(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task)
{
    return task_mutate_app(runner, request, "clear_cache",
                           CADB_TASK_CLEAR_APP_CACHE,
                           CADB_TASK_STAGE_CLEAR_APP_CACHE, out_output, cancel,
                           out_task);
}

cadb_err_t cadb_task_clear_app_data(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task)
{
    return task_mutate_app(runner, request, "clear_data",
                           CADB_TASK_CLEAR_APP_DATA,
                           CADB_TASK_STAGE_CLEAR_APP_DATA, out_output, cancel,
                           out_task);
}

static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    return p;
}

static bool parse_u64_token(const char **cursor, uint64_t *out)
{
    const char *p = skip_ws(*cursor);
    char *end = NULL;
    unsigned long long v;
    if (*p < '0' || *p > '9') {
        return false;
    }
    v = strtoull(p, &end, 10);
    if (end == p) {
        return false;
    }
    *out = (uint64_t)v;
    *cursor = end;
    return true;
}

static void parse_metrics_section(const char *section, const char *text,
                                  cadb_device_metrics_v1_t *m)
{
    char line_buf[512];
    const char *p = text;
    if (strcmp(section, "STAT") == 0) {
        uint32_t cores = 0u;
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
            if (len >= sizeof(line_buf)) {
                len = sizeof(line_buf) - 1u;
            }
            memcpy(line_buf, p, len);
            line_buf[len] = '\0';
            if (strncmp(line_buf, "cpu ", 4) == 0) {
                const char *c = line_buf + 4;
                uint64_t fields[10] = {0};
                size_t n = 0u;
                while (n < 10u && parse_u64_token(&c, &fields[n])) {
                    ++n;
                }
                if (n >= 4u) {
                    uint64_t total = 0u;
                    for (size_t i = 0u; i < n; ++i) {
                        total += fields[i];
                    }
                    m->cpu_total_ticks = total;
                    m->cpu_idle_ticks = fields[3] + (n > 4u ? fields[4] : 0u);
                    m->cpu_available = true;
                }
            } else if (strncmp(line_buf, "cpu", 3) == 0 &&
                       line_buf[3] >= '0' && line_buf[3] <= '9') {
                ++cores;
            }
            if (nl == NULL) {
                break;
            }
            p = nl + 1;
        }
        if (m->cpu_available) {
            m->cpu_core_count = cores;
        }
    } else if (strcmp(section, "MEM") == 0) {
        bool has_total = false, has_avail = false, has_free = false;
        uint64_t total = 0u, avail = 0u, mem_free = 0u;
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
            if (len >= sizeof(line_buf)) {
                len = sizeof(line_buf) - 1u;
            }
            memcpy(line_buf, p, len);
            line_buf[len] = '\0';
            if (strncmp(line_buf, "MemTotal:", 9) == 0) {
                const char *c = line_buf + 9;
                has_total = parse_u64_token(&c, &total);
            } else if (strncmp(line_buf, "MemAvailable:", 13) == 0) {
                const char *c = line_buf + 13;
                has_avail = parse_u64_token(&c, &avail);
            } else if (strncmp(line_buf, "MemFree:", 8) == 0) {
                const char *c = line_buf + 8;
                has_free = parse_u64_token(&c, &mem_free);
            }
            if (nl == NULL) {
                break;
            }
            p = nl + 1;
        }
        if (has_total && (has_avail || has_free)) {
            m->mem_total_kib = total;
            m->mem_available_kib = has_avail ? avail : mem_free;
            m->mem_available = true;
        }
    } else if (strcmp(section, "NET") == 0) {
        uint64_t rx_sum = 0u, tx_sum = 0u;
        bool saw_iface = false;
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
            if (len >= sizeof(line_buf)) {
                len = sizeof(line_buf) - 1u;
            }
            memcpy(line_buf, p, len);
            line_buf[len] = '\0';
            char *colon = strchr(line_buf, ':');
            if (colon != NULL) {
                *colon = '\0';
                const char *ifname = skip_ws(line_buf);
                if (strcmp(ifname, "lo") != 0) {
                    const char *c = colon + 1;
                    uint64_t vals[9] = {0};
                    size_t n = 0u;
                    while (n < 9u && parse_u64_token(&c, &vals[n])) {
                        ++n;
                    }
                    if (n >= 9u) {
                        rx_sum += vals[0];
                        tx_sum += vals[8];
                        saw_iface = true;
                    }
                }
            }
            if (nl == NULL) {
                break;
            }
            p = nl + 1;
        }
        if (saw_iface) {
            m->net_rx_bytes = rx_sum;
            m->net_tx_bytes = tx_sum;
            m->net_available = true;
        }
    } else if (strcmp(section, "UP") == 0) {
        char *end = NULL;
        double up = strtod(skip_ws(p), &end);
        if (end != skip_ws(p) && up >= 0.0) {
            m->uptime_seconds = up;
            m->uptime_available = true;
        }
    } else if (strcmp(section, "DF") == 0) {
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
            if (len >= sizeof(line_buf)) {
                len = sizeof(line_buf) - 1u;
            }
            memcpy(line_buf, p, len);
            line_buf[len] = '\0';
            if (line_buf[0] == '/' && strstr(line_buf, "Filesystem") == NULL) {
                const char *c = line_buf;
                uint64_t total_k = 0u, used_k = 0u, avail_k = 0u;
                while (*c != '\0' && *c != ' ' && *c != '\t') {
                    ++c;
                }
                if (parse_u64_token(&c, &total_k) &&
                    parse_u64_token(&c, &used_k) &&
                    parse_u64_token(&c, &avail_k)) {
                    (void)used_k;
                    m->storage_total_kib = total_k;
                    m->storage_available_kib = avail_k;
                    m->storage_available = true;
                    break;
                }
            }
            if (nl == NULL) {
                break;
            }
            p = nl + 1;
        }
    } else if (strcmp(section, "BAT") == 0) {
        bool present = true, saw_present = false, has_level = false;
        uint64_t level = 0u, status = 0u;
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
            if (len >= sizeof(line_buf)) {
                len = sizeof(line_buf) - 1u;
            }
            memcpy(line_buf, p, len);
            line_buf[len] = '\0';
            const char *s = skip_ws(line_buf);
            if (strncmp(s, "present:", 8) == 0) {
                saw_present = true;
                present = strstr(s + 8, "true") != NULL;
            } else if (strncmp(s, "level:", 6) == 0) {
                const char *c = s + 6;
                has_level = parse_u64_token(&c, &level);
            } else if (strncmp(s, "status:", 7) == 0) {
                const char *c = s + 7;
                (void)parse_u64_token(&c, &status);
            } else if (strncmp(s, "AC powered:", 11) == 0) {
                m->battery_ac_powered = strstr(s + 11, "true") != NULL;
            } else if (strncmp(s, "USB powered:", 12) == 0) {
                m->battery_usb_powered = strstr(s + 12, "true") != NULL;
            }
            if (nl == NULL) {
                break;
            }
            p = nl + 1;
        }
        if ((!saw_present || present) && has_level && level <= 100u) {
            m->battery_level = (uint32_t)level;
            m->battery_status = (uint32_t)status;
            m->battery_available = true;
        }
    } else if (strcmp(section, "BUILD") == 0) {
        const char *s = skip_ws(p);
        size_t i = 0u;
        while (s[i] != '\0' && s[i] != '\r' && s[i] != '\n' &&
               i + 1u < sizeof(m->build_id)) {
            m->build_id[i] = s[i];
            ++i;
        }
        m->build_id[i] = '\0';
        if (i > 0u) {
            m->build_id_available = true;
        }
    }
}

cadb_err_t cadb_task_query_metrics_v1(
    cadb_task_runner_t *runner, const cadb_cancel_t *cancel,
    cadb_device_metrics_v1_t *out_metrics, cadb_task_info_t *out_task)
{
    static const char kMetricsCmd[] =
        "echo '--CADB_STAT--'; head -n 65 /proc/stat 2>/dev/null; "
        "echo '--CADB_MEM--'; head -n 8 /proc/meminfo 2>/dev/null; "
        "echo '--CADB_NET--'; cat /proc/net/dev 2>/dev/null; "
        "echo '--CADB_UP--'; cat /proc/uptime 2>/dev/null; "
        "echo '--CADB_DF--'; df -k /data 2>/dev/null; "
        "echo '--CADB_BAT--'; dumpsys battery 2>/dev/null | head -n 16; "
        "echo '--CADB_BUILD--'; getprop ro.build.display.id 2>/dev/null";
    uint8_t stdout_buffer[16384];
    uint8_t stderr_buffer[512];
    cadb_shell_v2_result_t shell_result = {0};
    cadb_err_t err = CADB_ERR_INVALID_ARGUMENT;
    uint64_t task_id = runner != NULL ? runner->next_id++ : 0u;
    if (runner == NULL || out_metrics == NULL ||
        (out_metrics->struct_size != 0u &&
         out_metrics->struct_size < sizeof(*out_metrics))) {
        goto done;
    }
    memset(out_metrics, 0, sizeof(*out_metrics));
    out_metrics->struct_size = (uint32_t)sizeof(*out_metrics);
    report_task_update(runner, task_id, CADB_TASK_QUERY_METRICS_V1,
                       CADB_TASK_STAGE_QUERY_METRICS, CADB_TASK_RUNNING,
                       CADB_OK, CADB_OK);
    err = cadb_exec_shell_v2(runner->config.adb, kMetricsCmd, stdout_buffer,
                             sizeof(stdout_buffer) - 1u, stderr_buffer,
                             sizeof(stderr_buffer) - 1u, &shell_result, cancel);
    if (err != CADB_OK) {
        goto done;
    }
    stdout_buffer[shell_result.stdout_length] = '\0';
    {
        const char *sections[] = {"STAT", "MEM", "NET", "UP", "DF", "BAT", "BUILD"};
        const char *markers[] = {
            "--CADB_STAT--", "--CADB_MEM--", "--CADB_NET--", "--CADB_UP--",
            "--CADB_DF--",   "--CADB_BAT--", "--CADB_BUILD--"
        };
        for (size_t i = 0u; i < 7u; ++i) {
            const char *start = strstr((const char *)stdout_buffer, markers[i]);
            const char *end = NULL;
            char body[8192];
            size_t len;
            if (start == NULL) {
                continue;
            }
            start += strlen(markers[i]);
            if (*start == '\r') {
                ++start;
            }
            if (*start == '\n') {
                ++start;
            }
            if (i + 1u < 7u) {
                end = strstr(start, markers[i + 1u]);
            }
            len = end != NULL ? (size_t)(end - start) : strlen(start);
            if (len >= sizeof(body)) {
                len = sizeof(body) - 1u;
            }
            memcpy(body, start, len);
            body[len] = '\0';
            parse_metrics_section(sections[i], body, out_metrics);
        }
    }
done:
    finish_task_with_id(out_task, CADB_TASK_QUERY_METRICS_V1,
                        err == CADB_OK ? CADB_TASK_STAGE_COMPLETE
                                       : CADB_TASK_STAGE_QUERY_METRICS,
                        err, task_id);
    return err;
}

cadb_err_t cadb_task_query_apps(
    cadb_task_runner_t *runner, const cadb_app_query_t *query,
    cadb_app_info_t *apps, size_t apps_capacity, size_t *out_count,
    bool *out_truncated, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task)
{
    uint8_t listing[CADB_APP_LIST_CAPTURE_CAPACITY];
    uint8_t system_listing[CADB_APP_LIST_CAPTURE_CAPACITY];
    uint8_t enabled_listing[CADB_APP_LIST_CAPTURE_CAPACITY];
    size_t listing_length = 0u, system_length = 0u, enabled_length = 0u;
    size_t limit, count = 0u, offset = 0u;
    bool truncated = false, capture_truncated = false;
    bool listing_capture_truncated = false;
    cadb_err_t err;
    cadb_task_stage_t stage = CADB_TASK_STAGE_QUERY_APPS;
    uint64_t task_id = runner != NULL ? runner->next_id++ : 0u;

    if (out_count != NULL) *out_count = 0u;
    if (out_truncated != NULL) *out_truncated = false;
    if (runner == NULL || query == NULL || out_count == NULL ||
        (apps == NULL && apps_capacity != 0u) ||
        !valid_app_keyword(query->keyword) ||
        query->system_filter < CADB_APP_FILTER_ALL ||
        query->system_filter > CADB_APP_FILTER_USER_ONLY ||
        query->max_results > CADB_APP_QUERY_MAX_LIMIT) {
        err = CADB_ERR_INVALID_ARGUMENT;
        goto done;
    }
    limit = query->max_results == 0u ? CADB_APP_QUERY_DEFAULT_LIMIT
                                     : query->max_results;
    report_task_update(runner, task_id, CADB_TASK_QUERY_APPS, stage,
                       CADB_TASK_RUNNING, CADB_OK, CADB_OK);
    err = get_package_listing(runner,
                              "pm list packages --user 0 --show-versioncode",
                              listing, sizeof(listing), &listing_length,
                              &listing_capture_truncated, cancel);
    if (err == CADB_ERR_COMMAND_FAILED) {
        err = get_package_listing(runner, "pm list packages --user 0", listing,
                                  sizeof(listing), &listing_length,
                                  &listing_capture_truncated, cancel);
    }
    if (err != CADB_OK) goto done;
    err = get_package_listing(
        runner, "pm list packages --user 0 -s", system_listing,
        sizeof(system_listing), &system_length, &capture_truncated, cancel);
    if (err != CADB_OK) goto done;
    if (capture_truncated) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    if (listing_length > 0u &&
        !is_valid_package_listing(system_listing, system_length, true)) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    err = get_package_listing(
        runner, "pm list packages --user 0 -e", enabled_listing,
        sizeof(enabled_listing), &enabled_length, &capture_truncated, cancel);
    if (err != CADB_OK) goto done;
    if (capture_truncated) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    if (listing_length > 0u &&
        !is_valid_package_listing(enabled_listing, enabled_length, true)) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    truncated = listing_capture_truncated;
    while (offset < listing_length) {
        cadb_app_info_t app;
        if (listing_capture_truncated) {
            size_t tail = offset;
            while (tail < listing_length && listing[tail] != '\n' &&
                   listing[tail] != '\r') {
                ++tail;
            }
            if (tail == listing_length) {
                truncated = true;
                break;
            }
        }
        memset(&app, 0, sizeof(app));
        if (!parse_package_line(listing, listing_length, &offset, &app)) {
            err = CADB_ERR_PROTOCOL;
            goto done;
        }
        if (app.package_name[0] == '\0') continue;
        app.is_system_app = package_in_listing(system_listing, system_length,
                                               app.package_name);
        app.is_enabled = package_in_listing(enabled_listing, enabled_length,
                                            app.package_name);
        app.available_fields |= CADB_APP_FIELD_SYSTEM_STATUS |
                                CADB_APP_FIELD_ENABLED;
        if ((query->system_filter == CADB_APP_FILTER_SYSTEM_ONLY &&
             !app.is_system_app) ||
            (query->system_filter == CADB_APP_FILTER_USER_ONLY &&
             app.is_system_app) ||
            (query->keyword != NULL &&
             strstr(app.package_name, query->keyword) == NULL)) {
            continue;
        }
        if (count >= apps_capacity || count >= limit) {
            truncated = true;
            continue;
        }
        apps[count++] = app;
    }
    err = CADB_OK;
done:
    if (err != CADB_OK) {
        count = 0u;
        truncated = false;
    }
    if (out_count != NULL) {
        *out_count = count;
    }
    if (out_truncated != NULL) *out_truncated = truncated;
    finish_task_with_id(out_task, CADB_TASK_QUERY_APPS,
                        err == CADB_OK ? CADB_TASK_STAGE_COMPLETE : stage,
                        err, task_id);
    cadb_task_info_t final_task;
    finish_task_with_id(&final_task, CADB_TASK_QUERY_APPS,
                        err == CADB_OK ? CADB_TASK_STAGE_COMPLETE : stage,
                        err, task_id);
    report_task_update(runner, task_id, CADB_TASK_QUERY_APPS, final_task.stage,
                       final_task.state, err, CADB_OK);
    return err;
}

#define CADB_METADATA_PATHS_PER_PACKAGE 16u
#define CADB_METADATA_PATH_CAPACITY 512u
#define CADB_METADATA_PATH_OUTPUT_CAPACITY (64u * 1024u)
#define CADB_METADATA_COMMAND_CAPACITY (64u * 1024u)
#define CADB_METADATA_HELPER_PATH_CAPACITY 96u
#define CADB_METADATA_HELPER_OUTPUT_CAPACITY \
    (CADB_APP_METADATA_V1_QUERY_MAX_BYTES + 64u * 1024u)

typedef struct metadata_path_set {
    char values[CADB_METADATA_PATHS_PER_PACKAGE]
               [CADB_METADATA_PATH_CAPACITY];
    size_t count;
    cadb_err_t item_result;
} metadata_path_set_t;

typedef struct metadata_decoded_item {
    char label[CADB_APP_METADATA_V1_LABEL_MAX_BYTES + 1u];
    size_t label_length;
    char version_name[CADB_APP_METADATA_V2_VERSION_MAX_BYTES + 1u];
    size_t version_name_length;
    char storage_volume_uuid[64u];
    size_t storage_volume_uuid_length;
    uint64_t app_bytes;
    uint64_t data_bytes;
    uint64_t cache_bytes;
    size_t png_offset;
    size_t png_length;
    cadb_err_t item_result;
    bool label_available;
    bool version_name_available;
    bool storage_volume_available;
    bool app_bytes_available;
    bool data_bytes_available;
    bool cache_bytes_available;
    bool icon_available;
} metadata_decoded_item_t;

typedef struct metadata_query_internal {
    const char *const *package_names;
    size_t package_count;
    cadb_app_metadata_v2_fn callback;
    void *callback_context;
    cadb_task_kind_t task_kind;
    bool include_extended;
} metadata_query_internal_t;

static bool metadata_utf8_valid(const uint8_t *text, size_t length)
{
    size_t i = 0u;
    while (i < length) {
        uint8_t c = text[i++];
        uint32_t value;
        size_t extra;
        if (c == 0u) return false;
        if (c < 0x80u) continue;
        if (c >= 0xc2u && c <= 0xdfu) {
            value = (uint32_t)(c & 0x1fu); extra = 1u;
        } else if (c >= 0xe0u && c <= 0xefu) {
            value = (uint32_t)(c & 0x0fu); extra = 2u;
        } else if (c >= 0xf0u && c <= 0xf4u) {
            value = (uint32_t)(c & 0x07u); extra = 3u;
        } else {
            return false;
        }
        if (extra > length - i) return false;
        for (size_t j = 0u; j < extra; ++j) {
            uint8_t next = text[i++];
            if ((next & 0xc0u) != 0x80u) return false;
            value = (value << 6u) | (uint32_t)(next & 0x3fu);
        }
        if ((extra == 1u && value < 0x80u) ||
            (extra == 2u && value < 0x800u) ||
            (extra == 3u && value < 0x10000u) || value > 0x10ffffu ||
            (value >= 0xd800u && value <= 0xdfffu)) return false;
    }
    return true;
}

static bool metadata_uuid_valid(const uint8_t *text, size_t length)
{
    if (length != 36u) return false;
    for (size_t i = 0u; i < length; ++i) {
        bool separator = i == 8u || i == 13u || i == 18u || i == 23u;
        uint8_t c = text[i];
        if (separator) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') ||
                     (c >= 'a' && c <= 'f') ||
                     (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

static bool metadata_safe_apk_path(const char *path)
{
    static const char *const roots[] = {
        "/data/app/", "/system/app/", "/system/priv-app/",
        "/system_ext/app/", "/system_ext/priv-app/", "/product/app/",
        "/product/priv-app/", "/product/overlay/", "/vendor/app/",
        "/vendor/priv-app/", "/odm/app/", "/odm/priv-app/",
        "/oem/app/", "/oem/priv-app/", "/system/product/app/",
        "/system/product/priv-app/", "/system/vendor/app/",
        "/system/vendor/priv-app/", "/apex/"
    };
    size_t length;
    bool root_ok = false;
    if (path == NULL) return false;
    length = strlen(path);
    if (length < 9u || length >= CADB_METADATA_PATH_CAPACITY ||
        strcmp(path + length - 4u, ".apk") != 0 || strstr(path, "..") != NULL)
        return false;
    for (size_t i = 0u; i < sizeof(roots) / sizeof(roots[0]); ++i) {
        size_t root_length = strlen(roots[i]);
        if (strncmp(path, roots[i], root_length) == 0) {
            root_ok = true;
            break;
        }
    }
    if (!root_ok && strncmp(path, "/mnt/expand/", 12u) == 0) {
        const char *uuid = path + 12u;
        const char *slash = strchr(uuid, '/');
        if (slash != NULL && slash > uuid &&
            (size_t)(slash - uuid) <= 64u &&
            strncmp(slash, "/app/", 5u) == 0) {
            bool uuid_ok = true;
            for (const char *p = uuid; p < slash; ++p) {
                if (!((*p >= 'a' && *p <= 'z') ||
                      (*p >= 'A' && *p <= 'Z') ||
                      (*p >= '0' && *p <= '9') || *p == '-')) {
                    uuid_ok = false;
                    break;
                }
            }
            root_ok = uuid_ok;
        }
    }
    if (!root_ok) return false;
    for (size_t i = 1u; i < length; ++i) {
        unsigned char c = (unsigned char)path[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '/' || c == '_' || c == '-' ||
              c == '.' || c == '~' || c == '=' || c == '+')) return false;
    }
    return true;
}

static bool metadata_find_bytes(const uint8_t *data, size_t length,
                                const char *needle, size_t from,
                                size_t *out_position)
{
    size_t needle_length = strlen(needle);
    if (needle_length == 0u || from > length || needle_length > length - from)
        return false;
    for (size_t i = from; i <= length - needle_length; ++i) {
        if (memcmp(data + i, needle, needle_length) == 0) {
            *out_position = i;
            return true;
        }
    }
    return false;
}

static cadb_err_t metadata_read_paths(cadb_task_runner_t *runner,
                                      const metadata_query_internal_t *query,
                                      metadata_path_set_t *sets,
                                      const cadb_cancel_t *cancel)
{
    char command[CADB_METADATA_PATH_OUTPUT_CAPACITY];
    uint8_t *output = malloc(CADB_METADATA_PATH_OUTPUT_CAPACITY);
    size_t used = 0u;
    cadb_shell_v2_result_t result = {0};
    cadb_err_t err = CADB_OK;
    if (output == NULL) return CADB_ERR_NO_MEMORY;
    command[0] = '\0';
    for (size_t i = 0u; i < query->package_count; ++i) {
        int n = snprintf(command + used, sizeof(command) - used,
                         "printf '\\nCADB_APP_META_%02u\\n'; pm path %s;",
                         (unsigned int)i, query->package_names[i]);
        if (n < 0 || (size_t)n >= sizeof(command) - used) {
            err = CADB_ERR_INVALID_ARGUMENT;
            goto done;
        }
        used += (size_t)n;
    }
    err = cadb_exec_shell_v2(runner->config.adb, command, output,
                             CADB_METADATA_PATH_OUTPUT_CAPACITY, NULL, 0u,
                             &result, cancel);
    if (err != CADB_OK) goto done;
    if (result.stdout_truncated || result.exit_code < 0) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    for (size_t i = 0u; i < query->package_count; ++i) {
        char marker[32];
        size_t marker_at, next_marker_at, body_start, body_end;
        int n = snprintf(marker, sizeof(marker), "CADB_APP_META_%02u",
                         (unsigned int)i);
        if (n <= 0 || (size_t)n >= sizeof(marker) ||
            !metadata_find_bytes(output, result.stdout_length, marker, 0u,
                                 &marker_at)) {
            sets[i].item_result = CADB_ERR_PROTOCOL;
            continue;
        }
        body_start = marker_at + (size_t)n;
        while (body_start < result.stdout_length &&
               output[body_start] != '\n' && output[body_start] != '\r')
            ++body_start;
        while (body_start < result.stdout_length &&
               (output[body_start] == '\n' || output[body_start] == '\r'))
            ++body_start;
        body_end = result.stdout_length;
        if (i + 1u < query->package_count &&
            metadata_find_bytes(output, result.stdout_length,
                                "CADB_APP_META_", body_start,
                                &next_marker_at)) body_end = next_marker_at;
        while (body_start < body_end) {
            size_t line_end = body_start;
            while (line_end < body_end && output[line_end] != '\n' &&
                   output[line_end] != '\r') ++line_end;
            if (line_end - body_start > 8u &&
                memcmp(output + body_start, "package:", 8u) == 0) {
                size_t path_length = line_end - body_start - 8u;
                char path[CADB_METADATA_PATH_CAPACITY];
                if (path_length >= sizeof(path) ||
                    sets[i].count >= CADB_METADATA_PATHS_PER_PACKAGE) {
                    sets[i].item_result = CADB_ERR_PROTOCOL;
                    sets[i].count = 0u;
                    break;
                }
                memcpy(path, output + body_start + 8u, path_length);
                path[path_length] = '\0';
                if (!metadata_safe_apk_path(path)) {
                    sets[i].item_result = CADB_ERR_PROTOCOL;
                    sets[i].count = 0u;
                    break;
                }
                memcpy(sets[i].values[sets[i].count++], path, path_length + 1u);
            }
            body_start = line_end;
            while (body_start < body_end &&
                   (output[body_start] == '\n' || output[body_start] == '\r'))
                ++body_start;
        }
        if (sets[i].count == 0u && sets[i].item_result == CADB_OK)
            sets[i].item_result = CADB_ERR_COMMAND_FAILED;
    }
done:
    free(output);
    return err;
}

static bool metadata_append(char *buffer, size_t capacity, size_t *used,
                            const char *format, ...)
{
    va_list args;
    int n;
    if (*used >= capacity) return false;
    va_start(args, format);
    n = vsnprintf(buffer + *used, capacity - *used, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= capacity - *used) return false;
    *used += (size_t)n;
    return true;
}

static uint32_t metadata_read_be32(const uint8_t *data)
{
    return ((uint32_t)data[0] << 24u) | ((uint32_t)data[1] << 16u) |
           ((uint32_t)data[2] << 8u) | (uint32_t)data[3];
}

static uint64_t metadata_read_be64(const uint8_t *data)
{
    uint64_t value = 0u;
    for (size_t i = 0u; i < 8u; ++i)
        value = (value << 8u) | data[i];
    return value;
}

static bool metadata_read_field(const uint8_t *data, size_t length,
                                size_t *offset, const uint8_t **field,
                                size_t *field_length)
{
    uint32_t n;
    if (*offset > length || length - *offset < 4u) return false;
    n = metadata_read_be32(data + *offset);
    *offset += 4u;
    if ((size_t)n > length - *offset) return false;
    *field = data + *offset;
    *field_length = (size_t)n;
    *offset += (size_t)n;
    return true;
}

static uint32_t metadata_crc32(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0u; i < length; ++i) {
        crc ^= data[i];
        for (unsigned int bit = 0u; bit < 8u; ++bit)
            crc = (crc >> 1u) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static bool metadata_png_valid(const uint8_t *png, size_t length)
{
    static const uint8_t signature[8] =
        {0x89u, 'P', 'N', 'G', 0x0du, 0x0au, 0x1au, 0x0au};
    size_t offset = sizeof(signature);
    bool saw_header = false, saw_data = false, saw_end = false;
    if (length < sizeof(signature) ||
        memcmp(png, signature, sizeof(signature)) != 0) return false;
    while (offset <= length && length - offset >= 12u) {
        uint32_t chunk_length = metadata_read_be32(png + offset);
        size_t full_length;
        const uint8_t *type = png + offset + 4u;
        if ((size_t)chunk_length > length - offset - 12u) return false;
        full_length = (size_t)chunk_length + 12u;
        if (metadata_crc32(type, (size_t)chunk_length + 4u) !=
            metadata_read_be32(png + offset + 8u + chunk_length)) return false;
        if (!saw_header) {
            if (memcmp(type, "IHDR", 4u) != 0 || chunk_length != 13u ||
                metadata_read_be32(png + offset + 8u) !=
                    CADB_APP_METADATA_V1_ICON_SIZE ||
                metadata_read_be32(png + offset + 12u) !=
                    CADB_APP_METADATA_V1_ICON_SIZE) return false;
            saw_header = true;
        } else if (memcmp(type, "IHDR", 4u) == 0) {
            return false;
        }
        if (memcmp(type, "IDAT", 4u) == 0) saw_data = true;
        if (memcmp(type, "IEND", 4u) == 0) {
            if (chunk_length != 0u || offset + full_length != length)
                return false;
            saw_end = true;
            break;
        }
        offset += full_length;
    }
    return saw_header && saw_data && saw_end;
}

static cadb_err_t metadata_decode(const uint8_t *output, size_t length,
                                  const char *const *packages, size_t count,
                                  metadata_decoded_item_t *items)
{
    static const uint8_t magic[4] = {'C', 'M', 'P', '4'};
    size_t offset = 0u;
    size_t metadata_bytes = 0u;
    if (length < 8u || memcmp(output, magic, sizeof(magic)) != 0 ||
        metadata_read_be32(output + 4u) != count) return CADB_ERR_PROTOCOL;
    offset = 8u;
    for (size_t i = 0u; i < count; ++i) {
        uint32_t status;
        const uint8_t *locale, *package, *label, *version_name, *volume_uuid;
        const uint8_t *icon_type, *png;
        size_t locale_length, package_length, label_length, version_name_length;
        size_t volume_uuid_length, icon_type_length;
        size_t png_length;
        bool label_available, version_available, volume_available;
        bool app_available, data_available, cache_available, icon_available;
        if (length - offset < 4u) return CADB_ERR_PROTOCOL;
        status = metadata_read_be32(output + offset); offset += 4u;
        if (!metadata_read_field(output, length, &offset, &locale,
                                 &locale_length) ||
            !metadata_read_field(output, length, &offset, &package,
                                 &package_length) ||
            length - offset < 1u) return CADB_ERR_PROTOCOL;
        (void)locale; (void)locale_length;
        if (package_length != strlen(packages[i]) ||
            memcmp(package, packages[i], package_length) != 0)
            return CADB_ERR_PROTOCOL;
        label_available = output[offset++] != 0u;
        if (!metadata_read_field(output, length, &offset, &label,
                                 &label_length) || length - offset < 1u)
            return CADB_ERR_PROTOCOL;
        if (!label_available && label_length != 0u) return CADB_ERR_PROTOCOL;
        version_available = output[offset++] != 0u;
        if (!metadata_read_field(output, length, &offset, &version_name,
                                 &version_name_length) || length - offset < 1u)
            return CADB_ERR_PROTOCOL;
        if (!version_available && version_name_length != 0u)
            return CADB_ERR_PROTOCOL;
        volume_available = output[offset++] != 0u;
        if (!metadata_read_field(output, length, &offset, &volume_uuid,
                                 &volume_uuid_length) || length - offset < 9u)
            return CADB_ERR_PROTOCOL;
        if (!volume_available && volume_uuid_length != 0u)
            return CADB_ERR_PROTOCOL;
        app_available = output[offset++] != 0u;
        items[i].app_bytes = metadata_read_be64(output + offset); offset += 8u;
        if (!app_available && items[i].app_bytes != 0u)
            return CADB_ERR_PROTOCOL;
        if (length - offset < 9u) return CADB_ERR_PROTOCOL;
        data_available = output[offset++] != 0u;
        items[i].data_bytes = metadata_read_be64(output + offset); offset += 8u;
        if (!data_available && items[i].data_bytes != 0u)
            return CADB_ERR_PROTOCOL;
        if (length - offset < 9u) return CADB_ERR_PROTOCOL;
        cache_available = output[offset++] != 0u;
        items[i].cache_bytes = metadata_read_be64(output + offset); offset += 8u;
        if (!cache_available && items[i].cache_bytes != 0u)
            return CADB_ERR_PROTOCOL;
        if (!metadata_read_field(output, length, &offset, &icon_type,
                                 &icon_type_length) ||
            length - offset < 1u) return CADB_ERR_PROTOCOL;
        (void)icon_type; (void)icon_type_length;
        icon_available = output[offset++] != 0u;
        if (!metadata_read_field(output, length, &offset, &png, &png_length))
            return CADB_ERR_PROTOCOL;
        if (!icon_available && png_length != 0u) return CADB_ERR_PROTOCOL;
        switch (status) {
        case 0u: items[i].item_result = CADB_OK; break;
        case 1u: items[i].item_result = CADB_ERR_PROTOCOL; break;
        case 2u: items[i].item_result = CADB_ERR_PERMISSION_DENIED; break;
        case 3u: items[i].item_result = CADB_ERR_IO; break;
        case 4u: items[i].item_result = CADB_ERR_COMMAND_FAILED; break;
        case 5u: items[i].item_result = CADB_ERR_INTERNAL; break;
        case 6u: items[i].item_result = CADB_ERR_NOT_SUPPORTED; break;
        default: return CADB_ERR_PROTOCOL;
        }
        if (label_available && label_length > 0u &&
            label_length <= CADB_APP_METADATA_V1_LABEL_MAX_BYTES &&
            metadata_utf8_valid(label, label_length)) {
            memcpy(items[i].label, label, label_length);
            items[i].label[label_length] = '\0';
            items[i].label_length = label_length;
            items[i].label_available = true;
        }
        if (version_available &&
            version_name_length <= CADB_APP_METADATA_V2_VERSION_MAX_BYTES &&
            metadata_utf8_valid(version_name, version_name_length)) {
            memcpy(items[i].version_name, version_name, version_name_length);
            items[i].version_name[version_name_length] = '\0';
            items[i].version_name_length = version_name_length;
            items[i].version_name_available = true;
        } else if (version_available && version_name_length != 0u) {
            return CADB_ERR_PROTOCOL;
        }
        if (volume_available &&
            volume_uuid_length < sizeof(items[i].storage_volume_uuid) &&
            metadata_uuid_valid(volume_uuid, volume_uuid_length)) {
            memcpy(items[i].storage_volume_uuid, volume_uuid,
                   volume_uuid_length);
            items[i].storage_volume_uuid[volume_uuid_length] = '\0';
            items[i].storage_volume_uuid_length = volume_uuid_length;
            items[i].storage_volume_available = true;
        } else if (volume_available) {
            return CADB_ERR_PROTOCOL;
        }
        items[i].app_bytes_available = app_available;
        items[i].data_bytes_available = data_available;
        items[i].cache_bytes_available = cache_available;
        if (icon_available && png_length > 0u &&
            png_length <= CADB_APP_METADATA_V1_ICON_MAX_BYTES &&
            metadata_png_valid(png, png_length)) {
            items[i].png_offset = (size_t)(png - output);
            items[i].png_length = png_length;
            items[i].icon_available = true;
        }
        {
            size_t item_bytes = items[i].label_available
                                    ? items[i].label_length : 0u;
            if (item_bytes > CADB_APP_METADATA_V1_QUERY_MAX_BYTES -
                                 metadata_bytes)
                return CADB_ERR_PROTOCOL;
            if (items[i].version_name_available) {
                if (items[i].version_name_length >
                    CADB_APP_METADATA_V1_QUERY_MAX_BYTES - metadata_bytes - item_bytes)
                    return CADB_ERR_PROTOCOL;
                item_bytes += items[i].version_name_length;
            }
            if (items[i].storage_volume_available) {
                if (items[i].storage_volume_uuid_length >
                    CADB_APP_METADATA_V1_QUERY_MAX_BYTES - metadata_bytes - item_bytes)
                    return CADB_ERR_PROTOCOL;
                item_bytes += items[i].storage_volume_uuid_length;
            }
            if (items[i].icon_available)
                item_bytes += items[i].png_length;
            if (item_bytes > CADB_APP_METADATA_V1_QUERY_MAX_BYTES -
                                metadata_bytes)
                return CADB_ERR_PROTOCOL;
            metadata_bytes += item_bytes;
        }
    }
    return offset == length ? CADB_OK : CADB_ERR_PROTOCOL;
}

static cadb_err_t metadata_invoke_helper(
    cadb_task_runner_t *runner, const char *helper_path,
    const metadata_query_internal_t *query, metadata_path_set_t *sets,
    size_t *indices, size_t count, uint8_t *output, size_t output_capacity,
    size_t *out_length, const cadb_cancel_t *cancel)
{
    char *command = malloc(CADB_METADATA_COMMAND_CAPACITY);
    size_t used = 0u;
    cadb_shell_v2_result_t result = {0};
    cadb_err_t err;
    if (command == NULL) return CADB_ERR_NO_MEMORY;
    if (!metadata_append(command, CADB_METADATA_COMMAND_CAPACITY, &used,
                         "CLASSPATH=%s app_process /system/bin "
                         "com.cadb.probe.BatchMain %zu %d", helper_path,
                         count, query->include_extended ? 1 : 0)) {
        free(command);
        return CADB_ERR_INVALID_ARGUMENT;
    }
    for (size_t j = 0u; j < count; ++j) {
        size_t i = indices[j];
        if (!metadata_append(command, CADB_METADATA_COMMAND_CAPACITY, &used,
                             " %s %zu", query->package_names[i],
                             sets[i].count)) {
            free(command);
            return CADB_ERR_INVALID_ARGUMENT;
        }
        for (size_t p = 0u; p < sets[i].count; ++p) {
            if (!metadata_append(command, CADB_METADATA_COMMAND_CAPACITY,
                                 &used, " %s", sets[i].values[p])) {
                free(command);
                return CADB_ERR_INVALID_ARGUMENT;
            }
        }
    }
    err = cadb_exec_shell_v2(runner->config.adb, command, output,
                             output_capacity, NULL, 0u, &result, cancel);
    free(command);
    if (err != CADB_OK) return err;
    if (result.exit_code < 0 || result.stdout_truncated ||
        result.stdout_total_bytes > output_capacity) {
        return CADB_ERR_PROTOCOL;
    }
    if (result.exit_code != 0) {
        return CADB_ERR_COMMAND_FAILED;
    }
    *out_length = result.stdout_length;
    return CADB_OK;
}

static cadb_err_t metadata_query_task(
    cadb_task_runner_t *runner, const metadata_query_internal_t *query,
    const cadb_cancel_t *cancel, cadb_task_info_t *out_task)
{
    metadata_path_set_t *sets = NULL;
    metadata_decoded_item_t *items = NULL;
    size_t *indices = NULL;
    uint8_t *helper_output = NULL;
    size_t helper_output_length = 0u;
    size_t helper_count = 0u;
    char helper_path[CADB_METADATA_HELPER_PATH_CAPACITY];
    cadb_task_stage_t stage = CADB_TASK_STAGE_READ_APP_METADATA;
    cadb_err_t err = CADB_OK;
    cadb_err_t cleanup_err = CADB_OK;
    bool helper_pushed = false;
    bool cleanup_attempted = false;
    cadb_task_kind_t task_kind = query != NULL
                                     ? query->task_kind
                                     : CADB_TASK_QUERY_APP_METADATA_V2;
    uint64_t task_id = runner != NULL ? runner->next_id++ : 0u;

    if (runner == NULL || query == NULL || out_task == NULL ||
        query->callback == NULL ||
        query->package_names == NULL || query->package_count == 0u ||
        query->package_count > CADB_APP_METADATA_V1_MAX_PACKAGES ||
        runner->config.adb == NULL || runner->config.sync == NULL ||
        !cadb_sync_uses_adb(runner->config.sync, runner->config.adb)) {
        err = CADB_ERR_INVALID_ARGUMENT;
        goto done;
    }
    for (size_t i = 0u; i < query->package_count; ++i) {
        if (!valid_package_name(query->package_names[i])) {
            err = CADB_ERR_INVALID_ARGUMENT;
            goto done;
        }
    }
    if (cadb_cancel_is_triggered(cancel)) {
        err = CADB_ERR_CANCELLED;
        goto done;
    }
    sets = calloc(query->package_count, sizeof(*sets));
    items = calloc(query->package_count, sizeof(*items));
    indices = calloc(query->package_count, sizeof(*indices));
    if (sets == NULL || items == NULL || indices == NULL) {
        err = CADB_ERR_NO_MEMORY;
        goto done;
    }
    report_task_update(runner, task_id, task_kind,
                       CADB_TASK_STAGE_READ_APP_METADATA, CADB_TASK_RUNNING,
                       CADB_OK, CADB_OK);
    err = metadata_read_paths(runner, query, sets, cancel);
    if (err != CADB_OK) goto done;
    for (size_t i = 0u; i < query->package_count; ++i) {
        if (sets[i].count > 0u && sets[i].item_result == CADB_OK)
            indices[helper_count++] = i;
        else
            items[i].item_result = sets[i].item_result;
    }
    if (helper_count > 0u) {
        int n = snprintf(helper_path, sizeof(helper_path),
                         "/data/local/tmp/cadb_meta_%llx_%llu.dex",
                         (unsigned long long)(uintptr_t)runner,
                         (unsigned long long)task_id);
        if (n <= 0 || (size_t)n >= sizeof(helper_path)) {
            err = CADB_ERR_INTERNAL;
            goto done;
        }
        stage = CADB_TASK_STAGE_DEPLOY_METADATA_HELPER;
        report_task_update(runner, task_id, task_kind,
                           stage, CADB_TASK_RUNNING, CADB_OK, CADB_OK);
        err = cadb_sync_push_bytes(runner->config.sync,
                                   cadb_app_metadata_helper_dex,
                                   CADB_APP_METADATA_HELPER_DEX_SIZE,
                                   helper_path, 0644u, cancel,
                                   &cleanup_err, &cleanup_attempted);
        if (err != CADB_OK) goto done;
        helper_pushed = true;
        helper_output = malloc(CADB_METADATA_HELPER_OUTPUT_CAPACITY);
        if (helper_output == NULL) {
            err = CADB_ERR_NO_MEMORY;
            goto cleanup;
        }
        stage = CADB_TASK_STAGE_READ_APP_METADATA;
        report_task_update(runner, task_id, task_kind,
                           stage, CADB_TASK_RUNNING, CADB_OK, CADB_OK);
        err = metadata_invoke_helper(
            runner, helper_path, query, sets, indices, helper_count,
            helper_output, CADB_METADATA_HELPER_OUTPUT_CAPACITY,
            &helper_output_length, cancel);
        if (err != CADB_OK) goto cleanup;
        {
            const char *helper_packages[CADB_APP_METADATA_V1_MAX_PACKAGES];
            metadata_decoded_item_t helper_items[CADB_APP_METADATA_V1_MAX_PACKAGES];
            memset(helper_items, 0, sizeof(helper_items));
            for (size_t j = 0u; j < helper_count; ++j)
                helper_packages[j] = query->package_names[indices[j]];
            err = metadata_decode(helper_output, helper_output_length,
                                  helper_packages, helper_count, helper_items);
            if (err != CADB_OK) goto cleanup;
            for (size_t j = 0u; j < helper_count; ++j)
                items[indices[j]] = helper_items[j];
        }
cleanup:
        stage = CADB_TASK_STAGE_CLEANUP;
        report_task_update(runner, task_id, task_kind,
                           stage, CADB_TASK_RUNNING, err, CADB_OK);
        cleanup_attempted = true;
        cleanup_err = cadb_sync_remove_remote(runner->config.sync,
                                              helper_path, NULL);
        helper_pushed = false;
        if (err == CADB_OK) {
            stage = CADB_TASK_STAGE_READ_APP_METADATA;
            report_task_update(runner, task_id,
                               task_kind, stage,
                               CADB_TASK_RUNNING, CADB_OK, cleanup_err);
        }
    }
    if (err == CADB_OK) {
        for (size_t i = 0u; i < query->package_count; ++i) {
            cadb_app_metadata_v2_t item;
            if (cadb_cancel_is_triggered(cancel)) {
                err = CADB_ERR_CANCELLED;
                break;
            }
            memset(&item, 0, sizeof(item));
            item.task_id = task_id;
            item.package_name = query->package_names[i];
            item.item_result = items[i].item_result;
            if (items[i].label_available) {
                item.display_name_utf8 = items[i].label;
                item.display_name_length = items[i].label_length;
                item.display_name_available = true;
            }
            if (items[i].icon_available) {
                item.icon_png = helper_output + items[i].png_offset;
                item.icon_png_length = items[i].png_length;
                item.icon_available = true;
            }
            if (items[i].version_name_available) {
                item.version_name_utf8 = items[i].version_name;
                item.version_name_length = items[i].version_name_length;
                item.version_name_available = true;
            }
            if (items[i].storage_volume_available) {
                item.storage_volume_uuid_utf8 = items[i].storage_volume_uuid;
                item.storage_volume_uuid_length =
                    items[i].storage_volume_uuid_length;
                item.storage_volume_available = true;
            }
            item.app_bytes = items[i].app_bytes;
            item.app_bytes_available = items[i].app_bytes_available;
            item.data_bytes = items[i].data_bytes;
            item.data_bytes_available = items[i].data_bytes_available;
            item.cache_bytes = items[i].cache_bytes;
            item.cache_bytes_available = items[i].cache_bytes_available;
            err = query->callback(query->callback_context, &item);
            if (err != CADB_OK) break;
        }
    }
done:
    if (helper_pushed) {
        cadb_err_t final_cleanup = cadb_sync_remove_remote(
            runner->config.sync, helper_path, NULL);
        cleanup_attempted = true;
        if (cleanup_err == CADB_OK) cleanup_err = final_cleanup;
        if (err == CADB_OK && final_cleanup != CADB_OK) err = final_cleanup;
    }
    if (err == CADB_OK && cleanup_attempted && cleanup_err != CADB_OK) {
        err = cleanup_err;
        stage = CADB_TASK_STAGE_CLEANUP;
    }
    free(helper_output);
    free(indices);
    free(items);
    free(sets);
    if (runner != NULL) {
        cadb_task_info_t final_task;
        finish_task_with_id(&final_task, task_kind,
                            err == CADB_OK ? CADB_TASK_STAGE_COMPLETE : stage,
                            err, task_id);
        final_task.cleanup_result = cleanup_err;
        if (out_task != NULL) *out_task = final_task;
        report_task_update(runner, task_id, task_kind,
                           final_task.stage, final_task.state, err,
                           cleanup_err);
    } else if (out_task != NULL) {
        finish_task_with_id(out_task, task_kind,
                            stage, err, task_id);
    }
    return err;
}

typedef struct metadata_v1_callback_context {
    cadb_app_metadata_v1_fn callback;
    void *callback_context;
} metadata_v1_callback_context_t;

static cadb_err_t metadata_v1_callback_bridge(
    void *context, const cadb_app_metadata_v2_t *metadata)
{
    metadata_v1_callback_context_t *bridge = context;
    cadb_app_metadata_v1_t item;
    memset(&item, 0, sizeof(item));
    item.task_id = metadata->task_id;
    item.package_name = metadata->package_name;
    item.display_name_utf8 = metadata->display_name_utf8;
    item.display_name_length = metadata->display_name_length;
    item.display_name_available = metadata->display_name_available;
    item.icon_png = metadata->icon_png;
    item.icon_png_length = metadata->icon_png_length;
    item.icon_available = metadata->icon_available;
    item.item_result = metadata->item_result;
    return bridge->callback(bridge->callback_context, &item);
}

cadb_err_t cadb_task_query_app_metadata_v1(
    cadb_task_runner_t *runner, const cadb_app_metadata_query_v1_t *query,
    const cadb_cancel_t *cancel, cadb_task_info_t *out_task)
{
    metadata_v1_callback_context_t bridge;
    metadata_query_internal_t internal_query;
    memset(&internal_query, 0, sizeof(internal_query));
    bridge.callback = query != NULL ? query->callback : NULL;
    bridge.callback_context = query != NULL ? query->callback_context : NULL;
    internal_query.package_names = query != NULL ? query->package_names : NULL;
    internal_query.package_count = query != NULL ? query->package_count : 0u;
    internal_query.callback = bridge.callback != NULL
                                  ? metadata_v1_callback_bridge : NULL;
    internal_query.callback_context = &bridge;
    internal_query.task_kind = CADB_TASK_QUERY_APP_METADATA_V1;
    internal_query.include_extended = false;
    return metadata_query_task(runner, &internal_query, cancel, out_task);
}

cadb_err_t cadb_task_query_app_metadata_v2(
    cadb_task_runner_t *runner, const cadb_app_metadata_query_v2_t *query,
    const cadb_cancel_t *cancel, cadb_task_info_t *out_task)
{
    metadata_query_internal_t internal_query;
    memset(&internal_query, 0, sizeof(internal_query));
    internal_query.package_names = query != NULL ? query->package_names : NULL;
    internal_query.package_count = query != NULL ? query->package_count : 0u;
    internal_query.callback = query != NULL ? query->callback : NULL;
    internal_query.callback_context = query != NULL ? query->callback_context : NULL;
    internal_query.task_kind = CADB_TASK_QUERY_APP_METADATA_V2;
    internal_query.include_extended = true;
    return metadata_query_task(runner, &internal_query, cancel, out_task);
}

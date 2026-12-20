/* SPDX-License-Identifier: MIT */
#ifndef CADB_TASK_H
#define CADB_TASK_H

#include "cadb/sync.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cadb_task_runner cadb_task_runner_t;
/* Called synchronously during APK transfer. Returning non-CADB_OK cancels it. */
typedef cadb_err_t (*cadb_task_progress_fn)(void *context, uint64_t task_id,
                                            const cadb_progress_t *progress);
typedef void (*cadb_task_update_fn)(void *context,
                                    const cadb_task_info_t *task);

/**
 * Task runner configuration.
 * - adb and progress_context are borrowed and must outlive runner.
 * - sync is borrowed and may be NULL for shell-only tasks; APK installation
 *   requires a non-NULL SYNC handle.
 * - Task operations execute synchronously and poll cancel during blocking steps.
 * - progress receives APK transfer updates associated with the install task ID.
 *   Callback errors abort transfer and are returned to the caller.
 * - update receives synchronous task-stage notifications for APK install and
 *   application-management tasks, including their final result, using
 *   progress_context. It is an observer and its return path cannot alter task
 *   execution.
 */
typedef struct cadb_task_config {
    cadb_t *adb;
    cadb_sync_t *sync;
    cadb_task_progress_fn progress;
    void *progress_context;
    cadb_task_update_fn update;
} cadb_task_config_t;

/**
 * APK installation request.
 * - Request strings are borrowed for the duration of the synchronous call.
 * - package_name is optional (may be NULL).
 * - After a successful push, remote_temp_path is removed best effort whether
 *   installation succeeds or fails. Cleanup errors are reported separately
 *   in cadb_task_info_t.cleanup_result; if installation succeeded but cleanup
 *   failed, the task result is the cleanup error and the stage is CLEANUP.
 * - install_output_length reports bytes copied (excluding NUL); when capacity
 *   is nonzero the output is NUL-terminated. install_output_truncated is set
 *   when remote output exceeds either the internal capture buffer or caller
 *   buffer.
 */
typedef struct cadb_install_apk_request {
    const char *local_apk_path;
    const char *remote_temp_path;
    const char *package_name;
    char *install_output;
    size_t install_output_capacity;
    size_t *install_output_length;
    bool *install_output_truncated;
} cadb_install_apk_request_t;

CADB_API cadb_err_t cadb_task_runner_create(const cadb_task_config_t *config,
                                            cadb_task_runner_t **out_runner);
CADB_API void cadb_task_runner_destroy(cadb_task_runner_t *runner);
CADB_API cadb_err_t cadb_task_install_apk(
    cadb_task_runner_t *runner, const cadb_install_apk_request_t *request,
    const cadb_cancel_t *cancel, cadb_task_info_t *out_task);
CADB_API cadb_err_t cadb_task_query_device(cadb_task_runner_t *runner,
                                           const cadb_cancel_t *cancel,
                                           cadb_device_info_t *out_device);
CADB_API cadb_err_t cadb_task_send_key(cadb_task_runner_t *runner,
                                       uint32_t key_code,
                                       const cadb_cancel_t *cancel,
                                       cadb_task_info_t *out_task);
CADB_API cadb_err_t cadb_task_send_text(cadb_task_runner_t *runner,
                                        const char *utf8_text,
                                        const cadb_cancel_t *cancel,
                                        cadb_task_info_t *out_task);
CADB_API cadb_err_t cadb_task_exec_command(cadb_task_runner_t *runner,
                                           const char *command,
                                           const cadb_cancel_t *cancel,
                                           cadb_task_info_t *out_task);

#ifdef __cplusplus
}
#endif

#endif /* CADB_TASK_H */

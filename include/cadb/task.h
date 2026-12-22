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

#define CADB_INSTALL_MULTIPLE_MAX_APKS 64u

/**
 * Split APK installation request (for example a base APK plus config splits).
 * - Arrays and strings are borrowed for the duration of the synchronous call.
 * - apk_count must be between 1 and CADB_INSTALL_MULTIPLE_MAX_APKS.
 *   local_apk_paths[i] is pushed to remote_temp_paths[i]; remote paths must
 *   be distinct, safe remote paths of at most 1190 bytes each.
 * - package_name is optional (may be NULL) and is not sent to the device.
 * - All local files are checked before any transfer starts. APKs are then
 *   pushed in order and installed together with a single
 *   "pm install-multiple -r" command.
 * - Task progress is aggregated across all APKs: completed_bytes and
 *   total_bytes cover the whole set, not a single file.
 * - Every pushed remote temp file is removed best effort whether the task
 *   succeeds, fails, or is cancelled; cleanup continues past individual
 *   failures and the first cleanup error is reported separately in
 *   cadb_task_info_t.cleanup_result. If installation succeeded but cleanup
 *   failed, the task result is the cleanup error and the stage is CLEANUP.
 * - install_output handling matches cadb_install_apk_request_t.
 */
typedef struct cadb_install_multiple_request {
    const char *const *local_apk_paths;
    const char *const *remote_temp_paths;
    size_t apk_count;
    const char *package_name;
    char *install_output;
    size_t install_output_capacity;
    size_t *install_output_length;
    bool *install_output_truncated;
} cadb_install_multiple_request_t;

CADB_API cadb_err_t cadb_task_install_multiple(
    cadb_task_runner_t *runner,
    const cadb_install_multiple_request_t *request,
    const cadb_cancel_t *cancel, cadb_task_info_t *out_task);
CADB_API cadb_err_t cadb_task_query_device(cadb_task_runner_t *runner,
                                           const cadb_cancel_t *cancel,
                                           cadb_device_info_t *out_device);

typedef struct cadb_device_metrics_v1 {
    uint32_t struct_size;
    bool cpu_available;
    uint64_t cpu_total_ticks;
    uint64_t cpu_idle_ticks;
    uint32_t cpu_core_count;
    bool mem_available;
    uint64_t mem_total_kib;
    uint64_t mem_available_kib;
    bool net_available;
    uint64_t net_rx_bytes;
    uint64_t net_tx_bytes;
    bool storage_available;
    uint64_t storage_total_kib;
    uint64_t storage_available_kib;
    bool battery_available;
    uint32_t battery_level;
    uint32_t battery_status;
    bool battery_ac_powered;
    bool battery_usb_powered;
    bool uptime_available;
    double uptime_seconds;
    bool build_id_available;
    char build_id[128];
} cadb_device_metrics_v1_t;

/**
 * Queries structured device metrics (CPU ticks, memory, network counters,
 * /data storage, battery, uptime, and build ID) in a single shell v2 roundtrip.
 * Each field group carries an independent `*_available` flag; missing or
 * unparseable sections leave `*_available` false without fabricating values.
 */
CADB_API cadb_err_t cadb_task_query_metrics_v1(
    cadb_task_runner_t *runner, const cadb_cancel_t *cancel,
    cadb_device_metrics_v1_t *out_metrics, cadb_task_info_t *out_task);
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

/* SPDX-License-Identifier: MIT */
#ifndef CADB_APPS_H
#define CADB_APPS_H

#include "cadb/task.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CADB_APP_PACKAGE_NAME_CAPACITY 256u
#define CADB_APP_LABEL_CAPACITY 256u
#define CADB_APP_VERSION_NAME_CAPACITY 128u
#define CADB_APP_QUERY_DEFAULT_LIMIT 256u
#define CADB_APP_QUERY_MAX_LIMIT 4096u
#define CADB_APP_METADATA_V1_MAX_PACKAGES 32u
#define CADB_APP_METADATA_V1_LABEL_MAX_BYTES 4096u
#define CADB_APP_METADATA_V2_VERSION_MAX_BYTES 4096u
/* Retained for source compatibility with the original metadata v1 header. */
#define CADB_APP_METADATA_V1_VERSION_MAX_BYTES \
    CADB_APP_METADATA_V2_VERSION_MAX_BYTES
#define CADB_APP_METADATA_V1_ICON_SIZE 96u
#define CADB_APP_METADATA_V1_ICON_MAX_BYTES (128u * 1024u)
#define CADB_APP_METADATA_V1_QUERY_MAX_BYTES (4u * 1024u * 1024u)

typedef enum cadb_app_system_filter {
    CADB_APP_FILTER_ALL = 0,
    CADB_APP_FILTER_SYSTEM_ONLY = 1,
    CADB_APP_FILTER_USER_ONLY = 2
} cadb_app_system_filter_t;

typedef enum cadb_app_field {
    CADB_APP_FIELD_LABEL = 1u << 0,
    CADB_APP_FIELD_VERSION_NAME = 1u << 1,
    CADB_APP_FIELD_VERSION_CODE = 1u << 2,
    CADB_APP_FIELD_SYSTEM_STATUS = 1u << 3,
    CADB_APP_FIELD_ENABLED = 1u << 4
} cadb_app_field_t;

/**
 * Installed application information. A field is trustworthy only when its
 * CADB_APP_FIELD_* bit is set in available_fields. Unavailable strings are
 * empty, version_code is zero, and booleans are false.
 */
typedef struct cadb_app_info {
    char package_name[CADB_APP_PACKAGE_NAME_CAPACITY];
    char label[CADB_APP_LABEL_CAPACITY];
    char version_name[CADB_APP_VERSION_NAME_CAPACITY];
    uint64_t version_code;
    bool is_system_app;
    bool is_enabled;
    uint32_t available_fields;
} cadb_app_info_t;

/**
 * Application query options.
 * - keyword is an optional package-name substring, not an application label.
 * - max_results == 0 selects CADB_APP_QUERY_DEFAULT_LIMIT.
 * - max_results must not exceed CADB_APP_QUERY_MAX_LIMIT.
 */
typedef struct cadb_app_query {
    const char *keyword;
    cadb_app_system_filter_t system_filter;
    size_t max_results;
} cadb_app_query_t;

/**
 * Version 1 result. `package_name` is borrowed from the request. Display-name
 * and PNG pointers point to temporary storage owned by cadb and are valid only
 * until the callback returns. Copy data that must outlive the callback. An
 * unavailable field has a false availability flag, NULL pointer, and zero
 * length. `item_result` reports a per-package metadata failure while allowing
 * later results.
 */
typedef struct cadb_app_metadata_v1 {
    uint64_t task_id;
    const char *package_name;
    const char *display_name_utf8;
    size_t display_name_length;
    bool display_name_available;
    const uint8_t *icon_png;
    size_t icon_png_length;
    bool icon_available;
    cadb_err_t item_result;
} cadb_app_metadata_v1_t;

/** Version 2 result; the v1 structure and callback remain unchanged. */
typedef struct cadb_app_metadata_v2 {
    uint64_t task_id;
    const char *package_name;
    const char *display_name_utf8;
    size_t display_name_length;
    bool display_name_available;
    const uint8_t *icon_png;
    size_t icon_png_length;
    bool icon_available;
    cadb_err_t item_result;
    const char *version_name_utf8;
    size_t version_name_length;
    bool version_name_available;
    uint64_t app_bytes;
    bool app_bytes_available;
    uint64_t data_bytes;
    bool data_bytes_available;
    uint64_t cache_bytes;
    bool cache_bytes_available;
    const char *storage_volume_uuid_utf8;
    size_t storage_volume_uuid_length;
    bool storage_volume_available;
} cadb_app_metadata_v2_t;

/** Return CADB_OK to continue; any other error stops the task. */
typedef cadb_err_t (*cadb_app_metadata_v1_fn)(
    void *context, const cadb_app_metadata_v1_t *metadata);

/** Return CADB_OK to continue; any other error stops the task. */
typedef cadb_err_t (*cadb_app_metadata_v2_fn)(
    void *context, const cadb_app_metadata_v2_t *metadata);

/** Version 1 request. Package names are borrowed for the synchronous call. */
typedef struct cadb_app_metadata_query_v1 {
    const char *const *package_names;
    size_t package_count;
    cadb_app_metadata_v1_fn callback;
    void *callback_context;
} cadb_app_metadata_query_v1_t;

/** Version 2 request. Package names are borrowed for the synchronous call. */
typedef struct cadb_app_metadata_query_v2 {
    const char *const *package_names;
    size_t package_count;
    cadb_app_metadata_v2_fn callback;
    void *callback_context;
} cadb_app_metadata_query_v2_t;

/**
 * Common request for an application mutation.
 * System applications are refused unless allow_system_apps is true. Since the
 * stock shell cannot reliably distinguish critical from non-critical system
 * packages, the default protects every package identified as a system app.
 */
typedef struct cadb_app_operation {
    const char *package_name;
    bool allow_system_apps;
} cadb_app_operation_t;

/** Caller-owned text output buffer. length excludes the trailing NUL. */
typedef struct cadb_task_text_output {
    char *data;
    size_t capacity;
    size_t length;
    bool truncated;
} cadb_task_text_output_t;

/** Shell v2 output from an application mutation. exit_code is -1 if absent. */
typedef struct cadb_task_command_output {
    cadb_task_text_output_t stdout_output;
    cadb_task_text_output_t stderr_output;
    int exit_code;
} cadb_task_command_output_t;

/**
 * Lists installed packages for the device's primary user (user 0). Package
 * labels and version names are currently unavailable through the stable shell
 * interface and their availability bits are therefore never set.
 * apps is caller-owned. The returned count is the number of records copied.
 * On error, out_count is zero and apps contents must be ignored.
 * out_truncated is true if more matches existed than could be returned or the
 * package listing exceeded cadb's bounded capture buffer. A truncated list
 * still returns CADB_OK; per-field availability remains independently marked.
 * apps may be NULL only when apps_capacity is zero. out_count is required.
 */
CADB_API cadb_err_t cadb_task_query_apps(
    cadb_task_runner_t *runner, const cadb_app_query_t *query,
    cadb_app_info_t *apps, size_t apps_capacity, size_t *out_count,
    bool *out_truncated, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task);

/**
 * Version 1 reads localized display names and 96x96 PNG icons for up to 32
 * explicit package names. It remains unchanged for ABI compatibility. This is
 * a separate, synchronous, cancellable task; it does not change
 * `cadb_task_query_apps`. The caller should run it away from latency-sensitive
 * UI work. Names use the device default locale. The
 * callback is invoked once per requested package in order. The callback's
 * string and PNG pointers are borrowed and expire when it returns. PNG is at
 * most CADB_APP_METADATA_V1_ICON_MAX_BYTES per item and the whole task returns
 * no more than CADB_APP_METADATA_V1_QUERY_MAX_BYTES of metadata. Unavailable
 * fields have false availability flags, NULL pointers and zero lengths.
 * Package filters continue to apply only to package names in
 * `cadb_task_query_apps`.
 *
 * Requires a task runner configured with ADB and SYNC handles for the same
 * `cadb_t` session. A bounded Android-side helper is pushed to
 * `/data/local/tmp` and removed before return; `out_task` is required so task
 * ID, terminal state, and cleanup status are always observable. The helper
 * uses Android framework resource APIs that are not public/stable across all
 * OEMs or releases. The underlying ADB timeout and cancellation token apply.
 */
CADB_API cadb_err_t cadb_task_query_app_metadata_v1(
    cadb_task_runner_t *runner, const cadb_app_metadata_query_v1_t *query,
    const cadb_cancel_t *cancel, cadb_task_info_t *out_task);

/**
 * Version 2 reads localized display names, version names, storage statistics
 * and 96x96 PNG icons for up to 32 explicit package names. It extends v1
 * without changing the v1 ABI. The synchronous, cancellable callback is
 * invoked once per requested package in order, including when any field is
 * unavailable. Unavailable fields have false availability flags, NULL
 * pointers, and zero lengths. A present empty version name is available with
 * length zero. `item_result` reports per-package failures while allowing
 * later results. The caller should run it away from latency-sensitive UI work.
 *
 * `version_name_utf8` is the PackageManager versionName verbatim when present.
 * Storage values are unsigned 64-bit byte counts for user 0 and the volume
 * identified by `storage_volume_uuid_utf8`; each availability flag is
 * independent, and an available zero is distinct from an unavailable value.
 * Total app usage is app_bytes + data_bytes (check overflow); cache_bytes is
 * already included in data_bytes and must not be added again.
 *
 * The callback's string and PNG pointers are borrowed and expire when it
 * returns. PNG is at most CADB_APP_METADATA_V1_ICON_MAX_BYTES per item and the
 * whole task returns no more than CADB_APP_METADATA_V1_QUERY_MAX_BYTES of
 * metadata. Package filters continue to apply only to package names in
 * `cadb_task_query_apps`.
 *
 * Requires a task runner configured with ADB and SYNC handles for the same
 * `cadb_t` session. A bounded Android-side helper is pushed to
 * `/data/local/tmp` and removed before return; `out_task` is required so task
 * ID, terminal state, and cleanup status are always observable. The helper
 * uses Android framework APIs that are not public/stable across all OEMs or
 * releases. The underlying ADB timeout and cancellation token apply.
 */
CADB_API cadb_err_t cadb_task_query_app_metadata_v2(
    cadb_task_runner_t *runner, const cadb_app_metadata_query_v2_t *query,
    const cadb_cancel_t *cancel, cadb_task_info_t *out_task);

/**
 * Uninstalls a package for user 0, preserving device-side output on command
 * failure. When allow_system_apps is false, unknown system status is treated
 * as protected and the mutation is not issued.
 */
CADB_API cadb_err_t cadb_task_uninstall_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task);

/** Enables a package for user 0. */
CADB_API cadb_err_t cadb_task_enable_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task);

/** Disables a package for user 0. */
CADB_API cadb_err_t cadb_task_disable_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task);

/** Launches a package's launcher activity for user 0. */
CADB_API cadb_err_t cadb_task_launch_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task);

/** Force-stops a package for user 0. */
CADB_API cadb_err_t cadb_task_force_stop_app(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task);

/**
 * Clears cached data for a package (`pm clear --cache-only`).
 * Returns CADB_ERR_NOT_SUPPORTED when the target device does not support
 * `--cache-only`.
 */
CADB_API cadb_err_t cadb_task_clear_app_cache(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task);

/**
 * Clears all application data for a package (`pm clear --user 0`).
 * When allow_system_apps is false, system packages are rejected with
 * CADB_ERR_PERMISSION_DENIED.
 */
CADB_API cadb_err_t cadb_task_clear_app_data(
    cadb_task_runner_t *runner, const cadb_app_operation_t *request,
    cadb_task_command_output_t *out_output, const cadb_cancel_t *cancel,
    cadb_task_info_t *out_task);

#ifdef __cplusplus
}
#endif

#endif /* CADB_APPS_H */

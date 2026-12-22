/* SPDX-License-Identifier: MIT */
#ifndef CADB_TYPES_H
#define CADB_TYPES_H

#include "cadb/export.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum cadb_err {
    CADB_OK = 0,
    CADB_ERR_INVALID_ARGUMENT = 1,
    CADB_ERR_NO_MEMORY = 2,
    CADB_ERR_IO = 3,
    CADB_ERR_TIMEOUT = 4,
    CADB_ERR_CANCELLED = 5,
    CADB_ERR_PROTOCOL = 6,
    CADB_ERR_AUTH = 7,
    CADB_ERR_NOT_SUPPORTED = 8,
    CADB_ERR_INSTALL = 9,
    CADB_ERR_INTERNAL = 10,
    CADB_ERR_COMMAND_FAILED = 11,
    CADB_ERR_BUSY = 12,
    CADB_ERR_PERMISSION_DENIED = 13
} cadb_err_t;

typedef enum cadb_device_kind {
    CADB_DEVICE_KIND_UNKNOWN = 0,
    CADB_DEVICE_KIND_ANDROID_TV = 1,
    CADB_DEVICE_KIND_CAST_TARGET = 2,
    CADB_DEVICE_KIND_GENERIC_LAN = 3
} cadb_device_kind_t;

typedef enum cadb_device_state {
    CADB_DEVICE_DISCONNECTED = 0,
    CADB_DEVICE_CONNECTING = 1,
    CADB_DEVICE_AUTHENTICATING = 2,
    CADB_DEVICE_READY = 3,
    CADB_DEVICE_BUSY = 4,
    CADB_DEVICE_ERROR = 5
} cadb_device_state_t;

typedef enum cadb_task_kind {
    CADB_TASK_INSTALL_APK = 1,
    CADB_TASK_QUERY_DEVICE = 2,
    CADB_TASK_SEND_KEY = 3,
    CADB_TASK_SEND_TEXT = 4,
    CADB_TASK_EXEC_COMMAND = 5,
    CADB_TASK_QUERY_APPS = 6,
    CADB_TASK_UNINSTALL_APP = 7,
    CADB_TASK_ENABLE_APP = 8,
    CADB_TASK_DISABLE_APP = 9,
    CADB_TASK_QUERY_APP_METADATA_V1 = 10,
    CADB_TASK_QUERY_APP_METADATA_V2 = 11,
    CADB_TASK_INSTALL_MULTIPLE = 12,
    CADB_TASK_LAUNCH_APP = 13,
    CADB_TASK_FORCE_STOP_APP = 14,
    CADB_TASK_CLEAR_APP_CACHE = 15,
    CADB_TASK_CLEAR_APP_DATA = 16,
    CADB_TASK_QUERY_METRICS_V1 = 17
} cadb_task_kind_t;

typedef enum cadb_task_state {
    CADB_TASK_IDLE = 0,
    CADB_TASK_RUNNING = 1,
    CADB_TASK_SUCCEEDED = 2,
    CADB_TASK_FAILED = 3,
    CADB_TASK_CANCELLED = 4
} cadb_task_state_t;

typedef enum cadb_task_stage {
    CADB_TASK_STAGE_NONE = 0,
    CADB_TASK_STAGE_FILE_TRANSFER = 1,
    CADB_TASK_STAGE_INSTALL_COMMAND = 2,
    CADB_TASK_STAGE_CLEANUP = 3,
    CADB_TASK_STAGE_COMPLETE = 4,
    CADB_TASK_STAGE_QUERY_APPS = 5,
    CADB_TASK_STAGE_UNINSTALL_APP = 6,
    CADB_TASK_STAGE_ENABLE_APP = 7,
    CADB_TASK_STAGE_DISABLE_APP = 8,
    CADB_TASK_STAGE_DEPLOY_METADATA_HELPER = 9,
    CADB_TASK_STAGE_READ_APP_METADATA = 10,
    CADB_TASK_STAGE_LAUNCH_APP = 11,
    CADB_TASK_STAGE_FORCE_STOP_APP = 12,
    CADB_TASK_STAGE_CLEAR_APP_CACHE = 13,
    CADB_TASK_STAGE_CLEAR_APP_DATA = 14,
    CADB_TASK_STAGE_QUERY_METRICS = 15
} cadb_task_stage_t;

typedef struct cadb_endpoint {
    char host[256];
    uint16_t port;
} cadb_endpoint_t;

typedef struct cadb_device_info {
    cadb_device_kind_t kind;
    cadb_device_state_t state;
    cadb_endpoint_t endpoint;
    char serial[128];
    char name[128];
    char model[128];
    char brand[64];
    char manufacturer[64];
    char android_version[32];
    char api_level[16];
    char architecture[64];
    char device[64];
} cadb_device_info_t;

typedef struct cadb_progress {
    uint64_t completed_bytes;
    uint64_t total_bytes;
    uint32_t percent;
} cadb_progress_t;

typedef struct cadb_task_info {
    uint64_t task_id;
    cadb_task_kind_t kind;
    cadb_task_state_t state;
    cadb_err_t result;
    cadb_task_stage_t stage;
    /* Cleanup failure is reported separately from the primary task result. */
    cadb_err_t cleanup_result;
} cadb_task_info_t;

/**
 * Opaque thread-safe cancellation token backed by C11 atomics.
 * Callers may trigger or reset it from any thread while blocking operations
 * poll it. Passing NULL to operations disables cancellation.
 */
typedef struct cadb_cancel cadb_cancel_t;

CADB_API cadb_err_t cadb_cancel_create(cadb_cancel_t **out_cancel);
CADB_API void cadb_cancel_destroy(cadb_cancel_t *cancel);
CADB_API void cadb_cancel_trigger(cadb_cancel_t *cancel);
CADB_API void cadb_cancel_reset(cadb_cancel_t *cancel);
CADB_API bool cadb_cancel_is_triggered(const cadb_cancel_t *cancel);

/**
 * Returns a static human-readable identifier for an error code.
 */
CADB_API const char *cadb_err_str(cadb_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* CADB_TYPES_H */

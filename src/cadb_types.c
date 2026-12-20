/* SPDX-License-Identifier: MIT */
#include "cadb/types.h"
#include "cadb/version.h"
#include "cadb_internal.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct cadb_cancel {
    atomic_bool triggered;
};

const char *cadb_version_string(void)
{
    return CADB_VERSION_STRING;
}

unsigned int cadb_version_number(void)
{
    return ((unsigned int)CADB_VERSION_MAJOR << 16) |
           ((unsigned int)CADB_VERSION_MINOR << 8) |
           (unsigned int)CADB_VERSION_PATCH;
}

cadb_err_t cadb_cancel_create(cadb_cancel_t **out_cancel)
{
    cadb_cancel_t *cancel;

    if (out_cancel == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    *out_cancel = NULL;

    cancel = calloc(1, sizeof(*cancel));
    if (cancel == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    atomic_init(&cancel->triggered, false);
    *out_cancel = cancel;
    return CADB_OK;
}

void cadb_cancel_destroy(cadb_cancel_t *cancel)
{
    free(cancel);
}

void cadb_cancel_trigger(cadb_cancel_t *cancel)
{
    if (cancel != NULL) {
        atomic_store_explicit(&cancel->triggered, true, memory_order_release);
    }
}

void cadb_cancel_reset(cadb_cancel_t *cancel)
{
    if (cancel != NULL) {
        atomic_store_explicit(&cancel->triggered, false, memory_order_release);
    }
}

bool cadb_cancel_is_triggered(const cadb_cancel_t *cancel)
{
    if (cancel == NULL) {
        return false;
    }
    return atomic_load_explicit(&cancel->triggered, memory_order_acquire);
}

const char *cadb_err_str(cadb_err_t err)
{
    switch (err) {
    case CADB_OK:
        return "CADB_OK";
    case CADB_ERR_INVALID_ARGUMENT:
        return "CADB_ERR_INVALID_ARGUMENT";
    case CADB_ERR_NO_MEMORY:
        return "CADB_ERR_NO_MEMORY";
    case CADB_ERR_IO:
        return "CADB_ERR_IO";
    case CADB_ERR_TIMEOUT:
        return "CADB_ERR_TIMEOUT";
    case CADB_ERR_CANCELLED:
        return "CADB_ERR_CANCELLED";
    case CADB_ERR_PROTOCOL:
        return "CADB_ERR_PROTOCOL";
    case CADB_ERR_AUTH:
        return "CADB_ERR_AUTH";
    case CADB_ERR_NOT_SUPPORTED:
        return "CADB_ERR_NOT_SUPPORTED";
    case CADB_ERR_INSTALL:
        return "CADB_ERR_INSTALL";
    case CADB_ERR_INTERNAL:
        return "CADB_ERR_INTERNAL";
    case CADB_ERR_COMMAND_FAILED:
        return "CADB_ERR_COMMAND_FAILED";
    case CADB_ERR_BUSY:
        return "CADB_ERR_BUSY";
    case CADB_ERR_PERMISSION_DENIED:
        return "CADB_ERR_PERMISSION_DENIED";
    default:
        return "CADB_ERR_UNKNOWN";
    }
}

bool cadb_is_safe_remote_path(const char *path)
{
    const char *p;
    const char *segment;

    if (path == NULL || path[0] != '/' || path[1] == '\0') {
        return false;
    }
    segment = path + 1;
    for (p = path; *p != '\0'; ++p) {
        char ch = *p;
        bool ok = (ch >= 'a' && ch <= 'z') ||
                  (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') ||
                  strchr("/_-.", ch) != NULL;
        if (!ok) {
            return false;
        }
        if (ch == '/') {
            size_t segment_len = (size_t)(p - segment);
            if (segment_len == 0u ||
                (segment_len == 1u && segment[0] == '.') ||
                (segment_len == 2u && segment[0] == '.' &&
                 segment[1] == '.')) {
                return false;
            }
            segment = p + 1;
        }
    }
    {
        size_t segment_len = (size_t)(p - segment);
        return segment_len > 0u &&
               !((segment_len == 1u && segment[0] == '.') ||
                 (segment_len == 2u && segment[0] == '.' &&
                  segment[1] == '.'));
    }
}

/* SPDX-License-Identifier: MIT */
#ifndef CADB_LANGUAGE_SAMPLE_H
#define CADB_LANGUAGE_SAMPLE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Example-only convenience facade for language binding snippets.
 * Queries ro.product.model from an unauthenticated ADB TCP endpoint.
 * Returns a cadb_err_t value as int32_t and NUL-terminates out_model on success.
 */
int32_t cadb_sample_query_model(const char *host, uint16_t port,
                                char *out_model, size_t out_capacity);

#ifdef __cplusplus
}
#endif

#endif /* CADB_LANGUAGE_SAMPLE_H */

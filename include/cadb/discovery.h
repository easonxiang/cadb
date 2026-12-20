/* SPDX-License-Identifier: MIT */
#ifndef CADB_DISCOVERY_H
#define CADB_DISCOVERY_H

#include "cadb/net.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef cadb_err_t (*cadb_device_found_fn)(void *context,
                                           const cadb_device_info_t *device);

typedef struct cadb_discovery_options {
    /* Exactly three decimal IPv4 octets (0..255), e.g. "192.168.1".
     * Leading zeroes are rejected to avoid ambiguous address parsing. */
    const char *ipv4_subnet_prefix;
    uint8_t first_host;             /* 1..254 */
    uint8_t last_host;              /* first_host..254 */
    uint16_t port;                  /* e.g. CADB_DEFAULT_PORT (5555) */
    uint32_t timeout_ms;
} cadb_discovery_options_t;

/* Probes each generated host once. A successful TCP connection only indicates
 * that the selected port is open; it does not authenticate ADB or identify the
 * device. Callback errors stop the scan and are returned to the caller. */
CADB_API cadb_err_t cadb_discover_ipv4_range(
    cadb_net_t *net, const cadb_discovery_options_t *options,
    cadb_device_found_fn callback, void *context, const cadb_cancel_t *cancel);

#ifdef __cplusplus
}
#endif

#endif /* CADB_DISCOVERY_H */

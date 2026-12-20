/* SPDX-License-Identifier: MIT */
#ifndef CADB_MOBILE_AUTH_ADAPTER_H
#define CADB_MOBILE_AUTH_ADAPTER_H

#include "cadb/adb.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Platform code supplies the key operations; this adapter only forwards the
 * cadb C callbacks. The provider and its context must outlive the ADB session.
 */
typedef struct cadb_mobile_key_ops {
    void *context;
    cadb_sign_fn sign_sha1_digest;
    cadb_public_key_fn get_adb_public_key;
} cadb_mobile_key_ops_t;

cadb_err_t cadb_mobile_auth_bind(cadb_config_t *config,
                                 cadb_mobile_key_ops_t *key_ops);

#ifdef __cplusplus
}
#endif

#endif /* CADB_MOBILE_AUTH_ADAPTER_H */

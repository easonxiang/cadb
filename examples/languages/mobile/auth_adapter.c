/* SPDX-License-Identifier: MIT */
#include "auth_adapter.h"

static cadb_err_t forward_sign(void *context, const uint8_t *challenge,
                               size_t challenge_length, uint8_t *signature,
                               size_t signature_capacity,
                               size_t *out_signature_length)
{
    cadb_mobile_key_ops_t *key_ops = context;

    return key_ops->sign_sha1_digest(
        key_ops->context, challenge, challenge_length, signature,
        signature_capacity, out_signature_length);
}

static cadb_err_t forward_public_key(void *context, uint8_t *public_key,
                                     size_t capacity,
                                     size_t *out_public_key_length)
{
    cadb_mobile_key_ops_t *key_ops = context;

    return key_ops->get_adb_public_key(key_ops->context, public_key, capacity,
                                       out_public_key_length);
}

cadb_err_t cadb_mobile_auth_bind(cadb_config_t *config,
                                 cadb_mobile_key_ops_t *key_ops)
{
    if (config == NULL || key_ops == NULL ||
        key_ops->sign_sha1_digest == NULL ||
        key_ops->get_adb_public_key == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }

    config->auth.context = key_ops;
    config->auth.sign = forward_sign;
    config->auth.get_public_key = forward_public_key;
    return CADB_OK;
}

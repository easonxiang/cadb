/* SPDX-License-Identifier: MIT */
#include "cadb/pairing.h"

#include <stdlib.h>
#include <string.h>

static const uint8_t kExporterLabel[] = "adb-label";
static const uint8_t kClientName[] = "adb pair client";
static const uint8_t kServerName[] = "adb pair server";
static const uint8_t kHkdfInfo[] = "adb pairing_auth aes-128-gcm key";

static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len-- > 0u) {
        *p++ = 0u;
    }
}

static bool cancelled(const cadb_cancel_t *cancel)
{
    return cadb_cancel_is_triggered(cancel);
}

static cadb_pairing_failure_t failure_for(cadb_err_t err)
{
    switch (err) {
    case CADB_ERR_INVALID_ARGUMENT:
        return CADB_PAIRING_FAILURE_INVALID_ARGUMENT;
    case CADB_ERR_TIMEOUT:
        return CADB_PAIRING_FAILURE_TIMEOUT;
    case CADB_ERR_CANCELLED:
        return CADB_PAIRING_FAILURE_CANCELLED;
    case CADB_ERR_PROTOCOL:
        return CADB_PAIRING_FAILURE_PROTOCOL;
    case CADB_ERR_AUTH:
        return CADB_PAIRING_FAILURE_AUTHENTICATION;
    case CADB_ERR_NOT_SUPPORTED:
        return CADB_PAIRING_FAILURE_NOT_SUPPORTED;
    default:
        return CADB_PAIRING_FAILURE_BACKEND;
    }
}

static void report_progress(const cadb_pairing_options_t *options,
                            cadb_pairing_result_t *result,
                            cadb_pairing_state_t state)
{
    result->state = state;
    if (options->progress != NULL) {
        options->progress(options->progress_context, state);
    }
}

static bool backend_valid(const cadb_pairing_backend_t *backend)
{
    return backend != NULL && backend->tls_connect != NULL &&
           backend->tls_close != NULL && backend->tls_read != NULL &&
           backend->tls_write != NULL &&
           backend->tls_export_keying_material != NULL &&
           backend->spake2_start != NULL && backend->spake2_finish != NULL &&
           backend->spake2_destroy != NULL && backend->hkdf_sha256 != NULL &&
           backend->aes128_gcm_seal != NULL &&
           backend->aes128_gcm_open != NULL;
}

static bool options_valid(const cadb_pairing_options_t *options)
{
    size_t i;
    if (options == NULL || options->endpoint.host[0] == '\0' ||
        options->endpoint.port == 0u || options->timeout_ms == 0u ||
        options->pairing_code == NULL ||
        strlen(options->pairing_code) != 6u) {
        return false;
    }
    for (i = 0u; i < 6u; ++i) {
        if (options->pairing_code[i] < '0' || options->pairing_code[i] > '9') {
            return false;
        }
    }
    if ((options->expected_fingerprint == NULL) !=
        (options->expected_fingerprint_len == 0u)) {
        return false;
    }
    return options->expected_fingerprint_len <= CADB_PAIRING_FINGERPRINT_MAX;
}

static cadb_err_t read_exact(const cadb_pairing_backend_t *backend,
                             void *session, uint8_t *buffer, size_t length,
                             const cadb_pairing_options_t *options,
                             const cadb_cancel_t *cancel)
{
    size_t offset = 0u;
    while (offset < length) {
        size_t got = 0u;
        cadb_err_t err;
        if (cancelled(cancel)) {
            return CADB_ERR_CANCELLED;
        }
        err = backend->tls_read(backend->context, session, buffer + offset,
                                length - offset, options->timeout_ms, cancel,
                                &got);
        if (err != CADB_OK) {
            return err;
        }
        if (got == 0u || got > length - offset) {
            return CADB_ERR_PROTOCOL;
        }
        offset += got;
    }
    return CADB_OK;
}

static cadb_err_t write_exact(const cadb_pairing_backend_t *backend,
                              void *session, const uint8_t *buffer,
                              size_t length,
                              const cadb_pairing_options_t *options,
                              const cadb_cancel_t *cancel)
{
    size_t offset = 0u;
    while (offset < length) {
        size_t sent = 0u;
        cadb_err_t err;
        if (cancelled(cancel)) {
            return CADB_ERR_CANCELLED;
        }
        err = backend->tls_write(backend->context, session, buffer + offset,
                                 length - offset, options->timeout_ms, cancel,
                                 &sent);
        if (err != CADB_OK) {
            return err;
        }
        if (sent == 0u || sent > length - offset) {
            return CADB_ERR_PROTOCOL;
        }
        offset += sent;
    }
    return CADB_OK;
}

static cadb_err_t write_packet(const cadb_pairing_backend_t *backend,
                               void *session,
                               cadb_pairing_message_type_t type,
                               const uint8_t *payload, uint32_t payload_len,
                               const cadb_pairing_options_t *options,
                               const cadb_cancel_t *cancel)
{
    uint8_t header[CADB_PAIRING_HEADER_SIZE];
    cadb_err_t err = cadb_pairing_encode_header(type, payload_len, header);
    if (err != CADB_OK) {
        return err;
    }
    err = write_exact(backend, session, header, sizeof(header), options,
                      cancel);
    if (err != CADB_OK) {
        return err;
    }
    return write_exact(backend, session, payload, payload_len, options,
                       cancel);
}

static cadb_err_t read_packet(const cadb_pairing_backend_t *backend,
                              void *session,
                              cadb_pairing_message_type_t expected_type,
                              uint32_t expected_len, uint8_t *payload,
                              const cadb_pairing_options_t *options,
                              const cadb_cancel_t *cancel)
{
    uint8_t header[CADB_PAIRING_HEADER_SIZE];
    cadb_pairing_message_type_t type;
    uint32_t payload_len = 0u;
    cadb_err_t err = read_exact(backend, session, header, sizeof(header),
                                options, cancel);
    if (err != CADB_OK) {
        return err;
    }
    err = cadb_pairing_decode_header(header, &type, &payload_len);
    if (err != CADB_OK || type != expected_type ||
        payload_len != expected_len) {
        return CADB_ERR_PROTOCOL;
    }
    return read_exact(backend, session, payload, payload_len, options, cancel);
}

static bool fingerprint_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0u;
    size_t i;
    for (i = 0u; i < len; ++i) {
        diff = (uint8_t)(diff | (uint8_t)(a[i] ^ b[i]));
    }
    return diff == 0u;
}

cadb_err_t cadb_pairing_encode_header(cadb_pairing_message_type_t type,
                                      uint32_t payload_len,
                                      uint8_t out[CADB_PAIRING_HEADER_SIZE])
{
    if (out == NULL ||
        (type != CADB_PAIRING_MESSAGE_SPAKE2 &&
         type != CADB_PAIRING_MESSAGE_PEER_INFO)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    out[0] = (uint8_t)CADB_PAIRING_PROTOCOL_VERSION;
    out[1] = (uint8_t)type;
    out[2] = (uint8_t)(payload_len >> 24);
    out[3] = (uint8_t)(payload_len >> 16);
    out[4] = (uint8_t)(payload_len >> 8);
    out[5] = (uint8_t)payload_len;
    return CADB_OK;
}

cadb_err_t cadb_pairing_decode_header(
    const uint8_t header[CADB_PAIRING_HEADER_SIZE],
    cadb_pairing_message_type_t *out_type, uint32_t *out_payload_len)
{
    if (header == NULL || out_type == NULL || out_payload_len == NULL ||
        header[0] != CADB_PAIRING_PROTOCOL_VERSION ||
        header[1] > CADB_PAIRING_MESSAGE_PEER_INFO) {
        return CADB_ERR_PROTOCOL;
    }
    *out_type = (cadb_pairing_message_type_t)header[1];
    *out_payload_len = ((uint32_t)header[2] << 24) |
                       ((uint32_t)header[3] << 16) |
                       ((uint32_t)header[4] << 8) | (uint32_t)header[5];
    return CADB_OK;
}

cadb_err_t cadb_pairing_encode_peer_info(
    cadb_pairing_peer_info_type_t type, const uint8_t *payload,
    size_t payload_len, uint8_t out[CADB_PAIRING_PEER_INFO_SIZE])
{
    if (out == NULL || payload == NULL ||
        payload_len > CADB_PAIRING_PEER_INFO_PAYLOAD_MAX ||
        (type != CADB_PAIRING_PEER_INFO_RSA_PUBLIC_KEY &&
         type != CADB_PAIRING_PEER_INFO_DEVICE_GUID)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    memset(out, 0, CADB_PAIRING_PEER_INFO_SIZE);
    out[0] = (uint8_t)type;
    memcpy(out + 1, payload, payload_len);
    return CADB_OK;
}

cadb_err_t cadb_pairing_decode_peer_info(
    const uint8_t peer_info[CADB_PAIRING_PEER_INFO_SIZE],
    cadb_pairing_peer_info_type_t *out_type, const uint8_t **out_payload,
    size_t *out_payload_len)
{
    size_t len = 0u;
    if (peer_info == NULL || out_type == NULL || out_payload == NULL ||
        out_payload_len == NULL ||
        peer_info[0] > CADB_PAIRING_PEER_INFO_DEVICE_GUID) {
        return CADB_ERR_PROTOCOL;
    }
    while (len < CADB_PAIRING_PEER_INFO_PAYLOAD_MAX &&
           peer_info[1u + len] != 0u) {
        ++len;
    }
    *out_type = (cadb_pairing_peer_info_type_t)peer_info[0];
    *out_payload = peer_info + 1;
    *out_payload_len = len;
    return CADB_OK;
}

cadb_err_t cadb_pairing_pair(const cadb_pairing_backend_t *backend,
                             const cadb_pairing_identity_t *identity,
                             const cadb_pairing_options_t *options,
                             const cadb_cancel_t *cancel,
                             cadb_pairing_result_t *out_result)
{
    cadb_pairing_result_t local_result;
    cadb_pairing_result_t *result =
        out_result != NULL ? out_result : &local_result;
    void *session = NULL;
    void *spake_state = NULL;
    uint8_t *peer_plain = NULL;
    uint8_t *peer_cipher = NULL;
    uint8_t *public_key = NULL;
    uint8_t exporter[CADB_PAIRING_EXPORTER_SIZE];
    uint8_t password[6u + CADB_PAIRING_EXPORTER_SIZE];
    uint8_t our_message[CADB_PAIRING_SPAKE2_MESSAGE_SIZE];
    uint8_t peer_message[CADB_PAIRING_SPAKE2_MESSAGE_SIZE];
    uint8_t secret[64];
    uint8_t aes_key[CADB_PAIRING_AES_KEY_SIZE];
    uint8_t nonce[CADB_PAIRING_GCM_NONCE_SIZE] = {0};
    size_t secret_len = 0u;
    size_t public_key_len = 0u;
    size_t cipher_len = 0u;
    size_t plain_len = 0u;
    cadb_err_t err = CADB_OK;

    memset(result, 0, sizeof(*result));
    memset(exporter, 0, sizeof(exporter));
    memset(password, 0, sizeof(password));
    memset(secret, 0, sizeof(secret));
    memset(aes_key, 0, sizeof(aes_key));

    if (!backend_valid(backend) || identity == NULL ||
        identity->get_public_key == NULL || !options_valid(options)) {
        result->state = CADB_PAIRING_STATE_FAILED;
        result->failure = CADB_PAIRING_FAILURE_INVALID_ARGUMENT;
        return CADB_ERR_INVALID_ARGUMENT;
    }
    if (cancelled(cancel)) {
        result->state = CADB_PAIRING_STATE_FAILED;
        result->failure = CADB_PAIRING_FAILURE_CANCELLED;
        return CADB_ERR_CANCELLED;
    }

    peer_plain = malloc(CADB_PAIRING_PEER_INFO_SIZE);
    peer_cipher = malloc(CADB_PAIRING_PEER_INFO_CIPHERTEXT_SIZE);
    public_key = malloc(CADB_PAIRING_PEER_INFO_PAYLOAD_MAX);
    if (peer_plain == NULL || peer_cipher == NULL || public_key == NULL) {
        err = CADB_ERR_NO_MEMORY;
        goto done;
    }

    report_progress(options, result, CADB_PAIRING_STATE_TLS_CONNECTING);
    err = backend->tls_connect(backend->context, &options->endpoint,
                               options->timeout_ms, cancel, &session);
    if (err != CADB_OK) {
        goto done;
    }
    if (session == NULL) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }

    report_progress(options, result, CADB_PAIRING_STATE_IDENTITY_CHECK);
    if (backend->tls_peer_fingerprint != NULL) {
        err = backend->tls_peer_fingerprint(
            backend->context, session, result->peer_fingerprint,
            sizeof(result->peer_fingerprint), &result->peer_fingerprint_len);
        if (err != CADB_OK) {
            goto done;
        }
        if (result->peer_fingerprint_len == 0u ||
            result->peer_fingerprint_len > CADB_PAIRING_FINGERPRINT_MAX) {
            err = CADB_ERR_PROTOCOL;
            goto done;
        }
    }
    if (options->expected_fingerprint_len > 0u) {
        if (backend->tls_peer_fingerprint == NULL) {
            err = CADB_ERR_NOT_SUPPORTED;
            goto done;
        }
        if (result->peer_fingerprint_len !=
                options->expected_fingerprint_len ||
            !fingerprint_equal(result->peer_fingerprint,
                               options->expected_fingerprint,
                               options->expected_fingerprint_len)) {
            result->failure = CADB_PAIRING_FAILURE_IDENTITY_CHANGED;
            err = CADB_ERR_AUTH;
            goto done;
        }
    }

    report_progress(options, result, CADB_PAIRING_STATE_SPAKE2_EXCHANGE);
    /* sizeof includes the trailing NUL, as required by the protocol. */
    err = backend->tls_export_keying_material(
        backend->context, session, kExporterLabel, sizeof(kExporterLabel),
        exporter, sizeof(exporter));
    if (err != CADB_OK) {
        goto done;
    }
    memcpy(password, options->pairing_code, 6u);
    memcpy(password + 6u, exporter, sizeof(exporter));
    err = backend->spake2_start(backend->context, password, sizeof(password),
                                kClientName, sizeof(kClientName), kServerName,
                                sizeof(kServerName), our_message,
                                &spake_state);
    secure_zero(password, sizeof(password));
    secure_zero(exporter, sizeof(exporter));
    if (err != CADB_OK) {
        goto done;
    }
    if (spake_state == NULL) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    err = write_packet(backend, session, CADB_PAIRING_MESSAGE_SPAKE2,
                       our_message, sizeof(our_message), options, cancel);
    if (err != CADB_OK) {
        goto done;
    }
    err = read_packet(backend, session, CADB_PAIRING_MESSAGE_SPAKE2,
                      CADB_PAIRING_SPAKE2_MESSAGE_SIZE, peer_message, options,
                      cancel);
    if (err != CADB_OK) {
        goto done;
    }
    err = backend->spake2_finish(backend->context, spake_state, peer_message,
                                 secret, sizeof(secret), &secret_len);
    if (err != CADB_OK) {
        goto done;
    }
    if (secret_len == 0u || secret_len > sizeof(secret)) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    err = backend->hkdf_sha256(backend->context, secret, secret_len, NULL, 0u,
                               kHkdfInfo, sizeof(kHkdfInfo) - 1u, aes_key,
                               sizeof(aes_key));
    secure_zero(secret, sizeof(secret));
    if (err != CADB_OK) {
        goto done;
    }

    report_progress(options, result, CADB_PAIRING_STATE_PEER_INFO_EXCHANGE);
    err = identity->get_public_key(identity->context, public_key,
                                   CADB_PAIRING_PEER_INFO_PAYLOAD_MAX,
                                   &public_key_len);
    if (err != CADB_OK) {
        goto done;
    }
    if (public_key_len == 0u ||
        public_key_len > CADB_PAIRING_PEER_INFO_PAYLOAD_MAX) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    err = cadb_pairing_encode_peer_info(
        CADB_PAIRING_PEER_INFO_RSA_PUBLIC_KEY, public_key, public_key_len,
        peer_plain);
    if (err != CADB_OK) {
        goto done;
    }
    err = backend->aes128_gcm_seal(
        backend->context, aes_key, nonce, peer_plain,
        CADB_PAIRING_PEER_INFO_SIZE, peer_cipher,
        CADB_PAIRING_PEER_INFO_CIPHERTEXT_SIZE, &cipher_len);
    if (err != CADB_OK) {
        goto done;
    }
    if (cipher_len != CADB_PAIRING_PEER_INFO_CIPHERTEXT_SIZE) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    err = write_packet(backend, session, CADB_PAIRING_MESSAGE_PEER_INFO,
                       peer_cipher, (uint32_t)cipher_len, options, cancel);
    if (err != CADB_OK) {
        goto done;
    }
    err = read_packet(backend, session, CADB_PAIRING_MESSAGE_PEER_INFO,
                      CADB_PAIRING_PEER_INFO_CIPHERTEXT_SIZE, peer_cipher,
                      options, cancel);
    if (err != CADB_OK) {
        goto done;
    }
    err = backend->aes128_gcm_open(
        backend->context, aes_key, nonce, peer_cipher,
        CADB_PAIRING_PEER_INFO_CIPHERTEXT_SIZE, peer_plain,
        CADB_PAIRING_PEER_INFO_SIZE, &plain_len);
    if (err != CADB_OK) {
        if (err == CADB_ERR_AUTH) {
            result->failure = CADB_PAIRING_FAILURE_AUTHENTICATION;
        }
        goto done;
    }
    if (plain_len != CADB_PAIRING_PEER_INFO_SIZE) {
        err = CADB_ERR_PROTOCOL;
        goto done;
    }
    {
        const uint8_t *payload = NULL;
        size_t payload_len = 0u;
        size_t i;
        err = cadb_pairing_decode_peer_info(peer_plain,
                                            &result->peer_info_type, &payload,
                                            &payload_len);
        if (err != CADB_OK ||
            result->peer_info_type != CADB_PAIRING_PEER_INFO_DEVICE_GUID ||
            payload_len == 0u || payload_len >= CADB_PAIRING_GUID_MAX) {
            err = CADB_ERR_PROTOCOL;
            goto done;
        }
        for (i = 0u; i < payload_len; ++i) {
            if (payload[i] < 0x21u || payload[i] > 0x7eu) {
                err = CADB_ERR_PROTOCOL;
                goto done;
            }
        }
        memcpy(result->peer_guid, payload, payload_len);
        result->peer_guid[payload_len] = '\0';
    }

done:
    if (spake_state != NULL) {
        backend->spake2_destroy(backend->context, spake_state);
    }
    if (session != NULL) {
        backend->tls_close(backend->context, session);
    }
    secure_zero(password, sizeof(password));
    secure_zero(exporter, sizeof(exporter));
    secure_zero(secret, sizeof(secret));
    secure_zero(aes_key, sizeof(aes_key));
    if (peer_plain != NULL) {
        secure_zero(peer_plain, CADB_PAIRING_PEER_INFO_SIZE);
    }
    if (public_key != NULL) {
        secure_zero(public_key, CADB_PAIRING_PEER_INFO_PAYLOAD_MAX);
    }
    free(peer_plain);
    free(peer_cipher);
    free(public_key);
    if (err == CADB_OK) {
        result->failure = CADB_PAIRING_FAILURE_NONE;
        report_progress(options, result, CADB_PAIRING_STATE_SUCCEEDED);
    } else {
        if (result->failure == CADB_PAIRING_FAILURE_NONE) {
            result->failure = failure_for(err);
        }
        report_progress(options, result, CADB_PAIRING_STATE_FAILED);
    }
    return err;
}

const char *cadb_pairing_service_type(cadb_pairing_service_kind_t kind)
{
    switch (kind) {
    case CADB_PAIRING_SERVICE_PAIRING:
        return CADB_PAIRING_SERVICE_TYPE_PAIRING;
    case CADB_PAIRING_SERVICE_CONNECT:
        return CADB_PAIRING_SERVICE_TYPE_CONNECT;
    default:
        return NULL;
    }
}

cadb_err_t cadb_pairing_discovery_start(
    const cadb_pairing_discovery_backend_t *backend,
    cadb_pairing_service_kind_t kind,
    cadb_pairing_service_found_fn callback, void *callback_context)
{
    const char *service_type = cadb_pairing_service_type(kind);
    if (backend == NULL || backend->browse_start == NULL ||
        callback == NULL || service_type == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    return backend->browse_start(backend->context, service_type, callback,
                                 callback_context);
}

cadb_err_t cadb_pairing_discovery_stop(
    const cadb_pairing_discovery_backend_t *backend,
    cadb_pairing_service_kind_t kind)
{
    const char *service_type = cadb_pairing_service_type(kind);
    if (backend == NULL || backend->browse_stop == NULL ||
        service_type == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    return backend->browse_stop(backend->context, service_type);
}

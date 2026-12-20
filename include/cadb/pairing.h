/* SPDX-License-Identifier: MIT */
#ifndef CADB_PAIRING_H
#define CADB_PAIRING_H

/*
 * Optional wireless-debugging pairing protocol layer.
 *
 * This header is not included by cadb/cadb.h. Link cadb::pairing and
 * include this header explicitly to use it. The cadb core remains
 * dependency-free: TLS, SPAKE2, HKDF, AES-GCM, random generation, key
 * storage, and mDNS are supplied by the host through backend callbacks.
 * Private keys never enter this module.
 */

#include "cadb/types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CADB_PAIRING_SERVICE_TYPE_PAIRING "_adb-tls-pairing._tcp"
#define CADB_PAIRING_SERVICE_TYPE_CONNECT "_adb-tls-connect._tcp"

#define CADB_PAIRING_HEADER_SIZE 6u
#define CADB_PAIRING_PROTOCOL_VERSION 1u
#define CADB_PAIRING_SPAKE2_MESSAGE_SIZE 32u
#define CADB_PAIRING_PEER_INFO_SIZE 8192u
#define CADB_PAIRING_PEER_INFO_PAYLOAD_MAX (CADB_PAIRING_PEER_INFO_SIZE - 1u)
#define CADB_PAIRING_EXPORTER_SIZE 64u
#define CADB_PAIRING_AES_KEY_SIZE 16u
#define CADB_PAIRING_GCM_NONCE_SIZE 12u
#define CADB_PAIRING_GCM_TAG_SIZE 16u
#define CADB_PAIRING_PEER_INFO_CIPHERTEXT_SIZE \
    (CADB_PAIRING_PEER_INFO_SIZE + CADB_PAIRING_GCM_TAG_SIZE)
#define CADB_PAIRING_FINGERPRINT_MAX 64u
#define CADB_PAIRING_GUID_MAX 128u

typedef enum cadb_pairing_message_type {
    CADB_PAIRING_MESSAGE_SPAKE2 = 0,
    CADB_PAIRING_MESSAGE_PEER_INFO = 1
} cadb_pairing_message_type_t;

typedef enum cadb_pairing_peer_info_type {
    CADB_PAIRING_PEER_INFO_RSA_PUBLIC_KEY = 0,
    CADB_PAIRING_PEER_INFO_DEVICE_GUID = 1
} cadb_pairing_peer_info_type_t;

typedef enum cadb_pairing_state {
    CADB_PAIRING_STATE_IDLE = 0,
    CADB_PAIRING_STATE_TLS_CONNECTING = 1,
    CADB_PAIRING_STATE_IDENTITY_CHECK = 2,
    CADB_PAIRING_STATE_SPAKE2_EXCHANGE = 3,
    CADB_PAIRING_STATE_PEER_INFO_EXCHANGE = 4,
    CADB_PAIRING_STATE_SUCCEEDED = 5,
    CADB_PAIRING_STATE_FAILED = 6
} cadb_pairing_state_t;

/* Detail that cannot be represented by the stable core cadb_err_t values. */
typedef enum cadb_pairing_failure {
    CADB_PAIRING_FAILURE_NONE = 0,
    CADB_PAIRING_FAILURE_INVALID_ARGUMENT = 1,
    CADB_PAIRING_FAILURE_BACKEND = 2,
    CADB_PAIRING_FAILURE_TIMEOUT = 3,
    CADB_PAIRING_FAILURE_CANCELLED = 4,
    CADB_PAIRING_FAILURE_PROTOCOL = 5,
    /* Wrong pairing code and other AEAD authentication failures are
     * intentionally indistinguishable on the wire. */
    CADB_PAIRING_FAILURE_AUTHENTICATION = 6,
    CADB_PAIRING_FAILURE_IDENTITY_CHANGED = 7,
    CADB_PAIRING_FAILURE_NOT_SUPPORTED = 8
} cadb_pairing_failure_t;

typedef struct cadb_pairing_result {
    cadb_pairing_state_t state;
    cadb_pairing_failure_t failure;
    cadb_pairing_peer_info_type_t peer_info_type;
    char peer_guid[CADB_PAIRING_GUID_MAX];
    uint8_t peer_fingerprint[CADB_PAIRING_FINGERPRINT_MAX];
    size_t peer_fingerprint_len;
} cadb_pairing_result_t;

typedef void (*cadb_pairing_progress_fn)(void *context,
                                         cadb_pairing_state_t state);

/*
 * Host backend. All callbacks except tls_peer_fingerprint and random_bytes
 * are required. Session and SPAKE2 state handles are opaque and owned by
 * the backend; this module calls the matching close/destroy callback once
 * for every successful connect/start.
 *
 * tls_read/tls_write may transfer fewer bytes than requested. Returning
 * CADB_OK with zero bytes read is treated as a protocol error.
 * spake2_start receives the complete password: the six ASCII pairing-code
 * bytes followed by 64 TLS exporter bytes. Role names include their
 * trailing NUL byte, matching the Android pairing protocol.
 */
typedef struct cadb_pairing_backend {
    void *context;
    cadb_err_t (*tls_connect)(void *context, const cadb_endpoint_t *endpoint,
                              uint32_t timeout_ms,
                              const cadb_cancel_t *cancel,
                              void **out_session);
    void (*tls_close)(void *context, void *session);
    cadb_err_t (*tls_read)(void *context, void *session, uint8_t *buffer,
                           size_t capacity, uint32_t timeout_ms,
                           const cadb_cancel_t *cancel, size_t *out_read);
    cadb_err_t (*tls_write)(void *context, void *session,
                            const uint8_t *buffer, size_t length,
                            uint32_t timeout_ms,
                            const cadb_cancel_t *cancel, size_t *out_written);
    cadb_err_t (*tls_export_keying_material)(void *context, void *session,
                                             const uint8_t *label,
                                             size_t label_len, uint8_t *out,
                                             size_t out_len);
    /* Optional. Required when expected_fingerprint is supplied. The
     * fingerprint is an opaque host-defined digest of the peer certificate
     * or public key; cadb-pairing only compares and reports it. */
    cadb_err_t (*tls_peer_fingerprint)(void *context, void *session,
                                       uint8_t *out, size_t capacity,
                                       size_t *out_len);
    cadb_err_t (*spake2_start)(void *context, const uint8_t *password,
                               size_t password_len, const uint8_t *my_name,
                               size_t my_name_len, const uint8_t *their_name,
                               size_t their_name_len,
                               uint8_t out_message[CADB_PAIRING_SPAKE2_MESSAGE_SIZE],
                               void **out_state);
    cadb_err_t (*spake2_finish)(void *context, void *state,
                                const uint8_t peer_message[CADB_PAIRING_SPAKE2_MESSAGE_SIZE],
                                uint8_t *out_secret, size_t capacity,
                                size_t *out_len);
    void (*spake2_destroy)(void *context, void *state);
    cadb_err_t (*hkdf_sha256)(void *context, const uint8_t *ikm,
                              size_t ikm_len, const uint8_t *salt,
                              size_t salt_len, const uint8_t *info,
                              size_t info_len, uint8_t *out, size_t out_len);
    cadb_err_t (*aes128_gcm_seal)(void *context,
                                  const uint8_t key[CADB_PAIRING_AES_KEY_SIZE],
                                  const uint8_t nonce[CADB_PAIRING_GCM_NONCE_SIZE],
                                  const uint8_t *plaintext, size_t length,
                                  uint8_t *out, size_t capacity,
                                  size_t *out_len);
    cadb_err_t (*aes128_gcm_open)(void *context,
                                  const uint8_t key[CADB_PAIRING_AES_KEY_SIZE],
                                  const uint8_t nonce[CADB_PAIRING_GCM_NONCE_SIZE],
                                  const uint8_t *ciphertext, size_t length,
                                  uint8_t *out, size_t capacity,
                                  size_t *out_len);
    /* Optional hook for adapters that share one backend object; the
     * protocol layer itself needs no randomness. SPAKE2 randomness is the
     * backend's responsibility. */
    cadb_err_t (*random_bytes)(void *context, uint8_t *out, size_t length);
} cadb_pairing_backend_t;

/* Host identity. The payload is the Android ADB public-key encoding the
 * device stores after pairing. Private keys and certificates stay in the
 * host TLS backend. */
typedef struct cadb_pairing_identity {
    void *context;
    cadb_err_t (*get_public_key)(void *context, uint8_t *out, size_t capacity,
                                 size_t *out_len);
} cadb_pairing_identity_t;

typedef struct cadb_pairing_options {
    cadb_endpoint_t endpoint;
    const char *pairing_code; /* exactly six ASCII digits */
    uint32_t timeout_ms;      /* per backend operation; 0 is invalid */
    const uint8_t *expected_fingerprint; /* optional */
    size_t expected_fingerprint_len;
    cadb_pairing_progress_fn progress; /* optional */
    void *progress_context;
} cadb_pairing_options_t;

/*
 * Runs one synchronous pairing exchange. On failure, out_result (when not
 * NULL) still receives the final state and failure detail. A fingerprint
 * mismatch returns CADB_ERR_AUTH with failure IDENTITY_CHANGED and aborts
 * before SPAKE2. AEAD authentication failure returns CADB_ERR_AUTH with
 * failure AUTHENTICATION.
 */
CADB_API cadb_err_t cadb_pairing_pair(const cadb_pairing_backend_t *backend,
                                      const cadb_pairing_identity_t *identity,
                                      const cadb_pairing_options_t *options,
                                      const cadb_cancel_t *cancel,
                                      cadb_pairing_result_t *out_result);

/* Wire codec. Header payload length is big-endian. */
CADB_API cadb_err_t cadb_pairing_encode_header(
    cadb_pairing_message_type_t type, uint32_t payload_len,
    uint8_t out[CADB_PAIRING_HEADER_SIZE]);
CADB_API cadb_err_t cadb_pairing_decode_header(
    const uint8_t header[CADB_PAIRING_HEADER_SIZE],
    cadb_pairing_message_type_t *out_type, uint32_t *out_payload_len);

/* PeerInfo is a fixed 8192-byte block: one type byte, payload, zero pad. */
CADB_API cadb_err_t cadb_pairing_encode_peer_info(
    cadb_pairing_peer_info_type_t type, const uint8_t *payload,
    size_t payload_len, uint8_t out[CADB_PAIRING_PEER_INFO_SIZE]);
CADB_API cadb_err_t cadb_pairing_decode_peer_info(
    const uint8_t peer_info[CADB_PAIRING_PEER_INFO_SIZE],
    cadb_pairing_peer_info_type_t *out_type, const uint8_t **out_payload,
    size_t *out_payload_len);

/* mDNS/DNS-SD abstraction. Platform adapters (NsdManager, Bonjour,
 * Avahi, system DNS-SD) implement browse start/stop and report records. */
typedef enum cadb_pairing_service_kind {
    CADB_PAIRING_SERVICE_PAIRING = 0,
    CADB_PAIRING_SERVICE_CONNECT = 1
} cadb_pairing_service_kind_t;

typedef struct cadb_pairing_service_record {
    cadb_pairing_service_kind_t kind;
    char name[128];
    char host[256];
    uint16_t port;
    char guid[CADB_PAIRING_GUID_MAX]; /* optional, may be empty */
} cadb_pairing_service_record_t;

typedef cadb_err_t (*cadb_pairing_service_found_fn)(
    void *context, const cadb_pairing_service_record_t *record);

typedef struct cadb_pairing_discovery_backend {
    void *context;
    cadb_err_t (*browse_start)(void *context, const char *service_type,
                               cadb_pairing_service_found_fn callback,
                               void *callback_context);
    cadb_err_t (*browse_stop)(void *context, const char *service_type);
} cadb_pairing_discovery_backend_t;

CADB_API const char *cadb_pairing_service_type(
    cadb_pairing_service_kind_t kind);
CADB_API cadb_err_t cadb_pairing_discovery_start(
    const cadb_pairing_discovery_backend_t *backend,
    cadb_pairing_service_kind_t kind,
    cadb_pairing_service_found_fn callback, void *callback_context);
CADB_API cadb_err_t cadb_pairing_discovery_stop(
    const cadb_pairing_discovery_backend_t *backend,
    cadb_pairing_service_kind_t kind);

#ifdef __cplusplus
}
#endif

#endif /* CADB_PAIRING_H */

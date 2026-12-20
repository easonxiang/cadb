/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/pairing.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct mock {
    uint8_t inbound[9000];
    size_t inbound_len;
    size_t inbound_pos;
    uint8_t outbound[9000];
    size_t outbound_len;
    unsigned close_count;
    unsigned spake_destroy_count;
    bool auth_fail;
    uint8_t fingerprint[4];
} mock_t;

static cadb_err_t mock_connect(void *context,
                               const cadb_endpoint_t *endpoint,
                               uint32_t timeout_ms,
                               const cadb_cancel_t *cancel,
                               void **out_session)
{
    mock_t *mock = context;
    assert(strcmp(endpoint->host, "192.168.1.80") == 0);
    assert(endpoint->port == 37123u);
    assert(timeout_ms == 5000u);
    (void)cancel;
    *out_session = mock;
    return CADB_OK;
}

static void mock_close(void *context, void *session)
{
    mock_t *mock = context;
    assert(session == mock);
    mock->close_count++;
}

static cadb_err_t mock_read(void *context, void *session, uint8_t *buffer,
                            size_t capacity, uint32_t timeout_ms,
                            const cadb_cancel_t *cancel, size_t *out_read)
{
    mock_t *mock = context;
    size_t available;
    size_t chunk;
    (void)session;
    (void)timeout_ms;
    (void)cancel;
    available = mock->inbound_len - mock->inbound_pos;
    if (available == 0u) {
        return CADB_ERR_IO;
    }
    chunk = available < capacity ? available : capacity;
    if (chunk > 7u) {
        chunk = 7u; /* exercise partial reads */
    }
    memcpy(buffer, mock->inbound + mock->inbound_pos, chunk);
    mock->inbound_pos += chunk;
    *out_read = chunk;
    return CADB_OK;
}

static cadb_err_t mock_write(void *context, void *session,
                             const uint8_t *buffer, size_t length,
                             uint32_t timeout_ms,
                             const cadb_cancel_t *cancel, size_t *out_written)
{
    mock_t *mock = context;
    size_t chunk = length > 11u ? 11u : length; /* partial writes */
    (void)session;
    (void)timeout_ms;
    (void)cancel;
    memcpy(mock->outbound + mock->outbound_len, buffer, chunk);
    mock->outbound_len += chunk;
    *out_written = chunk;
    return CADB_OK;
}

static cadb_err_t mock_export(void *context, void *session,
                              const uint8_t *label, size_t label_len,
                              uint8_t *out, size_t out_len)
{
    size_t i;
    (void)context;
    (void)session;
    assert(label_len == 10u);
    assert(memcmp(label, "adb-label\0", 10u) == 0);
    assert(out_len == CADB_PAIRING_EXPORTER_SIZE);
    for (i = 0u; i < out_len; ++i) {
        out[i] = (uint8_t)i;
    }
    return CADB_OK;
}

static cadb_err_t mock_fingerprint(void *context, void *session, uint8_t *out,
                                   size_t capacity, size_t *out_len)
{
    mock_t *mock = context;
    (void)session;
    assert(capacity >= sizeof(mock->fingerprint));
    memcpy(out, mock->fingerprint, sizeof(mock->fingerprint));
    *out_len = sizeof(mock->fingerprint);
    return CADB_OK;
}

static int mock_spake_state;

static cadb_err_t mock_spake_start(void *context, const uint8_t *password,
                                   size_t password_len,
                                   const uint8_t *my_name, size_t my_name_len,
                                   const uint8_t *their_name,
                                   size_t their_name_len,
                                   uint8_t out_message[CADB_PAIRING_SPAKE2_MESSAGE_SIZE],
                                   void **out_state)
{
    (void)context;
    assert(password_len == 70u);
    assert(memcmp(password, "123456", 6u) == 0);
    assert(password[6] == 0u && password[69] == 63u);
    assert(my_name_len == sizeof("adb pair client"));
    assert(memcmp(my_name, "adb pair client\0", my_name_len) == 0);
    assert(their_name_len == sizeof("adb pair server"));
    assert(memcmp(their_name, "adb pair server\0", their_name_len) == 0);
    memset(out_message, 0xA5, CADB_PAIRING_SPAKE2_MESSAGE_SIZE);
    *out_state = &mock_spake_state;
    return CADB_OK;
}

static cadb_err_t mock_spake_finish(
    void *context, void *state,
    const uint8_t peer_message[CADB_PAIRING_SPAKE2_MESSAGE_SIZE],
    uint8_t *out_secret, size_t capacity, size_t *out_len)
{
    (void)context;
    assert(state == &mock_spake_state);
    assert(peer_message[0] == 0x5Au);
    assert(capacity >= 32u);
    memset(out_secret, 0x42, 32u);
    *out_len = 32u;
    return CADB_OK;
}

static void mock_spake_destroy(void *context, void *state)
{
    mock_t *mock = context;
    assert(state == &mock_spake_state);
    mock->spake_destroy_count++;
}

static cadb_err_t mock_hkdf(void *context, const uint8_t *ikm, size_t ikm_len,
                            const uint8_t *salt, size_t salt_len,
                            const uint8_t *info, size_t info_len, uint8_t *out,
                            size_t out_len)
{
    (void)context;
    assert(ikm_len == 32u && ikm[0] == 0x42u);
    assert(salt == NULL && salt_len == 0u);
    assert(info_len == strlen("adb pairing_auth aes-128-gcm key"));
    assert(memcmp(info, "adb pairing_auth aes-128-gcm key", info_len) == 0);
    memset(out, 0x24, out_len);
    return CADB_OK;
}

/* Reversible stand-in, not cryptography: XOR plus a 16-byte tag. */
static cadb_err_t mock_seal(void *context,
                            const uint8_t key[CADB_PAIRING_AES_KEY_SIZE],
                            const uint8_t nonce[CADB_PAIRING_GCM_NONCE_SIZE],
                            const uint8_t *plaintext, size_t length,
                            uint8_t *out, size_t capacity, size_t *out_len)
{
    size_t i;
    (void)context;
    assert(key[0] == 0x24u);
    assert(nonce[0] == 0u && nonce[11] == 0u);
    assert(capacity >= length + CADB_PAIRING_GCM_TAG_SIZE);
    for (i = 0u; i < length; ++i) {
        out[i] = (uint8_t)(plaintext[i] ^ 0x5Au);
    }
    memset(out + length, 0xC3, CADB_PAIRING_GCM_TAG_SIZE);
    *out_len = length + CADB_PAIRING_GCM_TAG_SIZE;
    return CADB_OK;
}

static cadb_err_t mock_open(void *context,
                            const uint8_t key[CADB_PAIRING_AES_KEY_SIZE],
                            const uint8_t nonce[CADB_PAIRING_GCM_NONCE_SIZE],
                            const uint8_t *ciphertext, size_t length,
                            uint8_t *out, size_t capacity, size_t *out_len)
{
    mock_t *mock = context;
    size_t plain_len = length - CADB_PAIRING_GCM_TAG_SIZE;
    size_t i;
    assert(key[0] == 0x24u);
    assert(nonce[0] == 0u && nonce[11] == 0u);
    assert(capacity >= plain_len);
    if (mock->auth_fail) {
        return CADB_ERR_AUTH;
    }
    for (i = 0u; i < plain_len; ++i) {
        out[i] = (uint8_t)(ciphertext[i] ^ 0x5Au);
    }
    *out_len = plain_len;
    return CADB_OK;
}

static cadb_err_t mock_public_key(void *context, uint8_t *out, size_t capacity,
                                  size_t *out_len)
{
    static const char key[] = "QUJDRA== host@example";
    (void)context;
    assert(capacity >= sizeof(key) - 1u);
    memcpy(out, key, sizeof(key) - 1u);
    *out_len = sizeof(key) - 1u;
    return CADB_OK;
}

static void append_packet(mock_t *mock, cadb_pairing_message_type_t type,
                          const uint8_t *payload, uint32_t payload_len)
{
    assert(cadb_pairing_encode_header(
               type, payload_len, mock->inbound + mock->inbound_len) ==
           CADB_OK);
    mock->inbound_len += CADB_PAIRING_HEADER_SIZE;
    memcpy(mock->inbound + mock->inbound_len, payload, payload_len);
    mock->inbound_len += payload_len;
}

static void setup_mock(mock_t *mock)
{
    uint8_t peer_message[CADB_PAIRING_SPAKE2_MESSAGE_SIZE];
    static uint8_t peer_plain[CADB_PAIRING_PEER_INFO_SIZE];
    static uint8_t peer_cipher[CADB_PAIRING_PEER_INFO_CIPHERTEXT_SIZE];
    size_t cipher_len = 0u;
    uint8_t key[CADB_PAIRING_AES_KEY_SIZE];
    uint8_t nonce[CADB_PAIRING_GCM_NONCE_SIZE] = {0};

    memset(mock, 0, sizeof(*mock));
    mock->fingerprint[0] = 1u;
    mock->fingerprint[1] = 2u;
    mock->fingerprint[2] = 3u;
    mock->fingerprint[3] = 4u;
    memset(peer_message, 0x5A, sizeof(peer_message));
    append_packet(mock, CADB_PAIRING_MESSAGE_SPAKE2, peer_message,
                  sizeof(peer_message));
    assert(cadb_pairing_encode_peer_info(
               CADB_PAIRING_PEER_INFO_DEVICE_GUID,
               (const uint8_t *)"adb-guid-123", 12u, peer_plain) == CADB_OK);
    memset(key, 0x24, sizeof(key));
    assert(mock_seal(NULL, key, nonce, peer_plain, sizeof(peer_plain),
                     peer_cipher, sizeof(peer_cipher), &cipher_len) == CADB_OK);
    append_packet(mock, CADB_PAIRING_MESSAGE_PEER_INFO, peer_cipher,
                  (uint32_t)cipher_len);
}

static cadb_pairing_backend_t make_backend(mock_t *mock)
{
    cadb_pairing_backend_t backend = {0};
    backend.context = mock;
    backend.tls_connect = mock_connect;
    backend.tls_close = mock_close;
    backend.tls_read = mock_read;
    backend.tls_write = mock_write;
    backend.tls_export_keying_material = mock_export;
    backend.tls_peer_fingerprint = mock_fingerprint;
    backend.spake2_start = mock_spake_start;
    backend.spake2_finish = mock_spake_finish;
    backend.spake2_destroy = mock_spake_destroy;
    backend.hkdf_sha256 = mock_hkdf;
    backend.aes128_gcm_seal = mock_seal;
    backend.aes128_gcm_open = mock_open;
    return backend;
}

static cadb_pairing_options_t make_options(void)
{
    cadb_pairing_options_t options = {0};
    strcpy(options.endpoint.host, "192.168.1.80");
    options.endpoint.port = 37123u;
    options.pairing_code = "123456";
    options.timeout_ms = 5000u;
    return options;
}

static cadb_err_t on_service(void *context,
                             const cadb_pairing_service_record_t *record)
{
    unsigned *count = context;
    assert(record->kind == CADB_PAIRING_SERVICE_PAIRING);
    (*count)++;
    return CADB_OK;
}

static cadb_err_t mock_browse_start(void *context, const char *service_type,
                                    cadb_pairing_service_found_fn callback,
                                    void *callback_context)
{
    cadb_pairing_service_record_t record = {0};
    (void)context;
    assert(strcmp(service_type, "_adb-tls-pairing._tcp") == 0);
    record.kind = CADB_PAIRING_SERVICE_PAIRING;
    strcpy(record.host, "192.168.1.80");
    record.port = 37123u;
    return callback(callback_context, &record);
}

static cadb_err_t mock_browse_stop(void *context, const char *service_type)
{
    (void)context;
    assert(strcmp(service_type, "_adb-tls-pairing._tcp") == 0);
    return CADB_OK;
}

int main(void)
{
    mock_t mock;
    cadb_pairing_backend_t backend;
    cadb_pairing_identity_t identity = {NULL, mock_public_key};
    cadb_pairing_options_t options;
    cadb_pairing_result_t result;
    uint8_t header[CADB_PAIRING_HEADER_SIZE];
    cadb_pairing_message_type_t type;
    uint32_t payload_len = 0u;
    unsigned service_count = 0u;
    cadb_pairing_discovery_backend_t discovery = {NULL, mock_browse_start,
                                                  mock_browse_stop};

    /* Codec */
    assert(cadb_pairing_encode_header(CADB_PAIRING_MESSAGE_PEER_INFO, 8208u,
                                      header) == CADB_OK);
    assert(header[0] == 1u && header[1] == 1u && header[4] == 0x20u &&
           header[5] == 0x10u);
    assert(cadb_pairing_decode_header(header, &type, &payload_len) == CADB_OK);
    assert(type == CADB_PAIRING_MESSAGE_PEER_INFO && payload_len == 8208u);
    header[0] = 2u;
    assert(cadb_pairing_decode_header(header, &type, &payload_len) ==
           CADB_ERR_PROTOCOL);

    /* Happy path with partial I/O */
    setup_mock(&mock);
    backend = make_backend(&mock);
    options = make_options();
    options.expected_fingerprint = mock.fingerprint;
    options.expected_fingerprint_len = sizeof(mock.fingerprint);
    assert(cadb_pairing_pair(&backend, &identity, &options, NULL, &result) ==
           CADB_OK);
    assert(result.state == CADB_PAIRING_STATE_SUCCEEDED);
    assert(result.failure == CADB_PAIRING_FAILURE_NONE);
    assert(strcmp(result.peer_guid, "adb-guid-123") == 0);
    assert(result.peer_fingerprint_len == 4u);
    assert(mock.close_count == 1u && mock.spake_destroy_count == 1u);
    assert(mock.outbound_len == CADB_PAIRING_HEADER_SIZE + 32u +
                                    CADB_PAIRING_HEADER_SIZE +
                                    CADB_PAIRING_PEER_INFO_CIPHERTEXT_SIZE);

    /* Identity change aborts before SPAKE2 */
    setup_mock(&mock);
    backend = make_backend(&mock);
    options = make_options();
    {
        static const uint8_t wrong[4] = {9u, 9u, 9u, 9u};
        options.expected_fingerprint = wrong;
        options.expected_fingerprint_len = sizeof(wrong);
        assert(cadb_pairing_pair(&backend, &identity, &options, NULL,
                                 &result) == CADB_ERR_AUTH);
    }
    assert(result.failure == CADB_PAIRING_FAILURE_IDENTITY_CHANGED);
    assert(mock.outbound_len == 0u && mock.close_count == 1u);

    /* Wrong code surfaces as authentication failure */
    setup_mock(&mock);
    mock.auth_fail = true;
    backend = make_backend(&mock);
    options = make_options();
    assert(cadb_pairing_pair(&backend, &identity, &options, NULL, &result) ==
           CADB_ERR_AUTH);
    assert(result.failure == CADB_PAIRING_FAILURE_AUTHENTICATION);
    assert(mock.close_count == 1u && mock.spake_destroy_count == 1u);

    /* Invalid pairing code is rejected before connecting */
    setup_mock(&mock);
    backend = make_backend(&mock);
    options = make_options();
    options.pairing_code = "12345";
    assert(cadb_pairing_pair(&backend, &identity, &options, NULL, &result) ==
           CADB_ERR_INVALID_ARGUMENT);
    assert(mock.close_count == 0u);

    /* Discovery abstraction */
    assert(strcmp(cadb_pairing_service_type(CADB_PAIRING_SERVICE_CONNECT),
                  "_adb-tls-connect._tcp") == 0);
    assert(cadb_pairing_discovery_start(&discovery,
                                        CADB_PAIRING_SERVICE_PAIRING,
                                        on_service, &service_count) == CADB_OK);
    assert(service_count == 1u);
    assert(cadb_pairing_discovery_stop(&discovery,
                                       CADB_PAIRING_SERVICE_PAIRING) ==
           CADB_OK);

    puts("cadb-pairing tests passed");
    return 0;
}

/* SPDX-License-Identifier: MIT */
#ifndef CADB_ADB_H
#define CADB_ADB_H

#include "cadb/net.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CADB_HEADER_SIZE 24u
#define CADB_MAX_PAYLOAD (1024u * 1024u)
#define CADB_DEFAULT_PORT 5555u
#define CADB_PROTOCOL_MIN_VERSION 0x01000000u
#define CADB_PROTOCOL_VERSION 0x01000001u
#define CADB_STLS_VERSION 0x01000000u
/* At most one signature challenge and one public-key challenge per session. */
#define CADB_MAX_AUTH_ROUNDS 2u

typedef struct cadb_session cadb_t;
typedef struct cadb_stream cadb_stream_t;

typedef enum cadb_cmd {
    CADB_CMD_CNXN = 0x4e584e43u,
    CADB_CMD_AUTH = 0x48545541u,
    CADB_CMD_OPEN = 0x4e45504fu,
    CADB_CMD_OKAY = 0x59414b4fu,
    CADB_CMD_CLSE = 0x45534c43u,
    CADB_CMD_WRTE = 0x45545257u,
    CADB_CMD_STLS = 0x534c5453u
} cadb_cmd_t;

#define CADB_AUTH_TOKEN_SIZE 20u

typedef enum cadb_auth_type {
    CADB_AUTH_TOKEN = 1u,
    CADB_AUTH_SIGNATURE = 2u,
    CADB_AUTH_RSAPUBLICKEY = 3u
} cadb_auth_type_t;

/**
 * Shell v2 sub-packet ids (AOSP shell_service.cpp). A shell v2 stream is a
 * sequence of these records: 1-byte id, 4-byte little-endian payload length,
 * payload. The device sends stdout (1) / stderr (2) records followed by a
 * single exit record (3, one-byte exit code), then closes the
 * stream. Records may split across ADB packets at any byte boundary.
 */
#define CADB_SHELL_V2_STDIN 0u
#define CADB_SHELL_V2_STDOUT 1u
#define CADB_SHELL_V2_STDERR 2u
#define CADB_SHELL_V2_EXIT 3u

/**
 * Result of a shell v2 execution.
 * - exit_code is the remote process exit status, or -1 when the device
 *   closed the stream without sending an exit record.
 * - stdout_length / stderr_length report the bytes stored in the caller
 *   buffers (up to their capacities; excess output is drained and discarded).
 * - stdout_total_bytes / stderr_total_bytes report total bytes received,
 *   including discarded bytes. The truncated flags indicate totals larger
 *   than the corresponding stored lengths.
 */
typedef struct cadb_shell_v2_result {
    int exit_code;
    size_t stdout_length;
    size_t stderr_length;
    uint64_t stdout_total_bytes;
    uint64_t stderr_total_bytes;
    bool stdout_truncated;
    bool stderr_truncated;
} cadb_shell_v2_result_t;

/**
 * Packet header and borrowed payload view.
 * Header encoding/decoding uses the 24-byte little-endian ADB framing format.
 * Decode validates magic and payload_length bounds and leaves payload as NULL.
 */
typedef struct cadb_packet {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    const uint8_t *payload;
    uint32_t payload_length;
    uint32_t checksum;
} cadb_packet_t;

/**
 * Upper layers own key storage and RSA signing; cadb never stores private keys.
 * Note: ADB AUTH challenge is a 20-byte SHA-1 digest signed directly via
 * PKCS#1 v1.5 DigestInfo (SHA-1) without hashing the challenge a second time.
 */
typedef cadb_err_t (*cadb_sign_fn)(void *context, const uint8_t *challenge,
                                   size_t challenge_length, uint8_t *signature,
                                   size_t signature_capacity,
                                   size_t *out_signature_length);

/**
 * Provides the ADB-encoded RSA public key ("<base64> <comment>" without NUL;
 * cadb appends the trailing NUL when sending AUTH_RSAPUBLICKEY).
 */
typedef cadb_err_t (*cadb_public_key_fn)(void *context, uint8_t *public_key,
                                         size_t capacity,
                                         size_t *out_public_key_length);

typedef struct cadb_auth_provider {
    void *context;
    cadb_sign_fn sign;
    cadb_public_key_fn get_public_key;
} cadb_auth_provider_t;

/**
 * ADB session configuration.
 * - net and auth.context are borrowed and must outlive cadb_t.
 * - socket_handle remains owned by the caller; cadb_destroy does not close it.
 * - protocol_version == 0 selects CADB_PROTOCOL_VERSION.
 * - max_payload == 0 selects CADB_MAX_PAYLOAD.
 * - timeout_ms == 0 selects 10000 ms.
 * - auth_timeout_ms == 0 uses timeout_ms while awaiting AUTH/CNXN.
 * - banner == NULL uses "host::features=shell_v2,cmd".
 */
typedef struct cadb_config {
    cadb_net_t *net;
    cadb_socket_t socket_handle;
    uint32_t protocol_version;
    uint32_t max_payload;
    uint32_t timeout_ms;
    uint32_t auth_timeout_ms;
    const char *banner;
    cadb_auth_provider_t auth;
} cadb_config_t;

CADB_API cadb_err_t cadb_create(const cadb_config_t *config, cadb_t **out_adb);
CADB_API void cadb_destroy(cadb_t *adb);

CADB_API cadb_err_t cadb_encode_header(const cadb_packet_t *packet,
                                       uint8_t header[CADB_HEADER_SIZE]);
CADB_API cadb_err_t cadb_decode_header(const uint8_t header[CADB_HEADER_SIZE],
                                       cadb_packet_t *out_packet);
CADB_API cadb_err_t cadb_validate_payload(const cadb_packet_t *packet,
                                          const uint8_t *payload,
                                          size_t length);

/* A session permits one handshake attempt. After a handshake attempt fails or
 * is cancelled, discard its socket/session and create a fresh connection. */
CADB_API cadb_err_t cadb_connect(cadb_t *adb, const cadb_cancel_t *cancel);
CADB_API bool cadb_is_connected(const cadb_t *adb);
CADB_API uint32_t cadb_get_max_payload(const cadb_t *adb);
CADB_API const char *cadb_get_peer_banner(const cadb_t *adb);

/**
 * Opens a service stream. Up to 64 streams may be active at a time on
 * one session; inbound packets are demultiplexed to per-stream queues,
 * so operations on different streams may run concurrently from
 * multiple threads (for example two cadb_exec() calls, or a shell
 * stream beside a sync stream). Blocking operations pump the shared
 * transport cooperatively -- there is no background reader thread --
 * so a stream only makes progress while some operation on the session
 * is blocked waiting, which is the usual case for concurrent callers.
 *
 * Limits: at most one operation may be in flight on a single stream
 * (a concurrent second operation on the same stream returns
 * CADB_ERR_BUSY), cadb_stream_close() must not race an operation on
 * that stream, and opening a 65th stream returns CADB_ERR_BUSY.
 * Per-stream inbound queues are bounded; a peer that overruns them
 * fails the session with CADB_ERR_PROTOCOL. After a protocol error,
 * or a write that times out or is cancelled mid-acknowledgement,
 * discard the session. Close every stream before destroying its
 * session.
 */
CADB_API cadb_err_t cadb_open_stream(cadb_t *adb, const char *service,
                                     const cadb_cancel_t *cancel,
                                     cadb_stream_t **out_stream);
CADB_API cadb_err_t cadb_stream_write(cadb_stream_t *stream,
                                      const uint8_t *data, size_t length,
                                      const cadb_cancel_t *cancel);
/**
 * Reads the next bytes from a stream. A zero-capacity read is a no-op and
 * returns *out_read == 0 without consuming data. With nonzero capacity,
 * *out_read == 0 means the peer closed the stream; any further read also
 * returns 0.
 */
CADB_API cadb_err_t cadb_stream_read(cadb_stream_t *stream, uint8_t *buffer,
                                     size_t capacity, size_t *out_read,
                                     const cadb_cancel_t *cancel);
CADB_API void cadb_stream_close(cadb_stream_t *stream);

/**
 * Opens a service stream, drains all output into response (up to capacity;
 * excess bytes are drained cleanly from the stream), and closes the stream.
 * response may be NULL when capacity is 0 to discard output.
 */
CADB_API cadb_err_t cadb_exec(cadb_t *adb, const char *service,
                              uint8_t *response, size_t capacity,
                              size_t *out_length, const cadb_cancel_t *cancel);

typedef struct cadb_mirror_header {
    uint16_t width;
    uint16_t height;
} cadb_mirror_header_t;

typedef struct cadb_mirror_frame {
    uint64_t pts_us;
    uint32_t payload_size;
    bool is_config;
    bool is_keyframe;
} cadb_mirror_frame_t;

CADB_API cadb_err_t cadb_mirror_read_header(cadb_stream_t *stream,
                                            cadb_mirror_header_t *out_header,
                                            const cadb_cancel_t *cancel);

CADB_API cadb_err_t cadb_mirror_read_frame(cadb_stream_t *stream,
                                           uint8_t *payload_buffer,
                                           size_t payload_capacity,
                                           cadb_mirror_frame_t *out_frame,
                                           const cadb_cancel_t *cancel);

/**
 * Runs a command with the shell v2 protocol ("shell,v2:<command>") and
 * reports the remote exit code. stdout_buf / stderr_buf may be NULL with
 * capacity 0 to discard that stream. Returns CADB_OK when the protocol
 * exchange completed; the exit code is data, not a transport error, so
 * callers must check out_result->exit_code (0 means the command succeeded).
 * out_result may be NULL when only the transport result matters.
 */
CADB_API cadb_err_t cadb_exec_shell_v2(cadb_t *adb, const char *command,
                                       uint8_t *stdout_buf,
                                       size_t stdout_capacity,
                                       uint8_t *stderr_buf,
                                       size_t stderr_capacity,
                                       cadb_shell_v2_result_t *out_result,
                                       const cadb_cancel_t *cancel);

#ifdef __cplusplus
}
#endif

#endif /* CADB_ADB_H */

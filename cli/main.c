/* SPDX-License-Identifier: MIT */
/*
 * cadb command line tool: a single-binary ADB TCP client built on
 * libcadb. It talks directly to adbd -- no host adb server, no USB.
 *
 * RSA AUTH signing uses OpenSSL when it was available at build time
 * (CADB_CLI_HAVE_OPENSSL); without it, or without a key file, the tool
 * still connects to devices that do not require AUTH (for example many
 * Android TVs with ADB over TCP enabled).
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "cadb/cadb.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <direct.h>
#include <io.h>
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET cli_sock_t;
#define CLI_SOCK_INVALID INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
typedef int cli_sock_t;
#define CLI_SOCK_INVALID (-1)
#endif
#include <sys/stat.h>
#include <sys/types.h>

#ifdef CADB_CLI_HAVE_OPENSSL
#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#endif

#define CLI_EXIT_OK 0
#define CLI_EXIT_ERROR 1
#define CLI_EXIT_USAGE 2
#define CLI_EXIT_NOT_SUPPORTED 3

#define CLI_DEFAULT_TIMEOUT_MS 30000u
#define CLI_AUTH_TIMEOUT_MS 60000u
#define CLI_SHELL_BUFFER_SIZE (4u * 1024u * 1024u)
#define CLI_EXEC_BUFFER_SIZE (4u * 1024u * 1024u)
#define CLI_LIST_CAPACITY 1024u

typedef struct cli_options {
    char host[256];
    uint16_t port;
    uint32_t timeout_ms;
    uint32_t io_timeout_ms; /* 0 = use timeout_ms for stream I/O */
    const char *key_path;   /* explicit --key, or NULL */
    int explicit_host;      /* -s/-H/$CADB_HOST given */
    int explicit_port;      /* -s/-P/$CADB_PORT given */
    int quiet;              /* suppress connect errors (probing) */
    int register_device;    /* remember endpoint after a good handshake */
} cli_options_t;

#define CLI_MAX_DEVICES 64u

typedef struct cli_device {
    char host[256];
    uint16_t port;
} cli_device_t;

typedef struct cli_session {
    cadb_net_t *net;
    cadb_t *adb;
    cadb_socket_t socket_handle;
    cadb_cancel_t *cancel;
#ifdef CADB_CLI_HAVE_OPENSSL
    EVP_PKEY *key;
#endif
} cli_session_t;

static cadb_cancel_t *g_cancel;

static void cli_signal_handler(int signo)
{
    (void)signo;
    if (g_cancel != NULL) {
        cadb_cancel_trigger(g_cancel);
    }
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int cli_error(cadb_err_t err, const char *what)
{
    fprintf(stderr, "cadb: %s failed: %s (%d)\n", what, cadb_err_str(err),
            (int)err);
    if (err == CADB_ERR_AUTH) {
        fprintf(stderr,
                "cadb: the device requires ADB authorization; provide a "
                "2048-bit RSA key with --key or $CADB_KEY (default "
                "~/.android/adbkey) and accept the prompt on the device.\n");
    }
    return CLI_EXIT_ERROR;
}

static int parse_u32(const char *text, uint32_t min_value, uint32_t max_value,
                     uint32_t *out_value)
{
    char *end = NULL;
    unsigned long value;
    if (text == NULL || *text == '\0') {
        return 0;
    }
    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno != 0 || end == NULL || *end != '\0' || value < min_value ||
        value > max_value) {
        return 0;
    }
    *out_value = (uint32_t)value;
    return 1;
}

/* Parses host, host:port, [ipv6] or [ipv6]:port into options. */
static int parse_endpoint(const char *text, cli_options_t *options)
{
    const char *port_text = NULL;
    size_t host_length;

    if (text == NULL || *text == '\0') {
        return 0;
    }
    if (text[0] == '[') {
        const char *close_bracket = strchr(text, ']');
        if (close_bracket == NULL || close_bracket == text + 1) {
            return 0;
        }
        host_length = (size_t)(close_bracket - text - 1);
        if (close_bracket[1] == ':') {
            port_text = close_bracket + 2;
        } else if (close_bracket[1] != '\0') {
            return 0;
        }
        if (host_length >= sizeof(options->host)) {
            return 0;
        }
        memcpy(options->host, text + 1, host_length);
        options->host[host_length] = '\0';
    } else {
        const char *colon = strrchr(text, ':');
        /* A single colon separates the port; several colons mean a bare
         * IPv6 address without a port. */
        if (colon != NULL && strchr(text, ':') == colon) {
            host_length = (size_t)(colon - text);
            port_text = colon + 1;
        } else {
            host_length = strlen(text);
        }
        if (host_length == 0u || host_length >= sizeof(options->host)) {
            return 0;
        }
        memcpy(options->host, text, host_length);
        options->host[host_length] = '\0';
    }
    if (port_text != NULL) {
        uint32_t port = 0u;
        if (!parse_u32(port_text, 1u, 65535u, &port)) {
            return 0;
        }
        options->port = (uint16_t)port;
    }
    return 1;
}

static char *join_args(int argc, char **argv, int first)
{
    size_t length = 0u;
    int i;
    char *joined;
    size_t offset = 0u;

    for (i = first; i < argc; ++i) {
        length += strlen(argv[i]) + 1u;
    }
    joined = (char *)malloc(length + 1u);
    if (joined == NULL) {
        return NULL;
    }
    for (i = first; i < argc; ++i) {
        size_t part = strlen(argv[i]);
        if (i > first) {
            joined[offset++] = ' ';
        }
        memcpy(joined + offset, argv[i], part);
        offset += part;
    }
    joined[offset] = '\0';
    return joined;
}

/* ------------------------------------------------------------------ */
/* Known-device state (~/.cadb/devices, $CADB_STATE overrides)         */
/* ------------------------------------------------------------------ */

static int cli_state_path(char *out, size_t capacity)
{
    const char *state = getenv("CADB_STATE");
    const char *home;
    int written;

    if (state != NULL && *state != '\0') {
        written = snprintf(out, capacity, "%s", state);
        return written >= 0 && (size_t)written < capacity;
    }
    home = getenv("HOME");
#if defined(_WIN32)
    if (home == NULL || *home == '\0') {
        home = getenv("USERPROFILE");
    }
    written = home == NULL
                  ? -1
                  : snprintf(out, capacity, "%s\\.cadb\\devices", home);
#else
    written = home == NULL
                  ? -1
                  : snprintf(out, capacity, "%s/.cadb/devices", home);
#endif
    return written >= 0 && (size_t)written < capacity;
}

static size_t cli_load_devices(cli_device_t *devices, size_t capacity)
{
    char path[1024];
    char line[512];
    FILE *fp;
    size_t count = 0u;

    if (!cli_state_path(path, sizeof(path))) {
        return 0u;
    }
    fp = fopen(path, "r");
    if (fp == NULL) {
        return 0u;
    }
    while (count < capacity && fgets(line, sizeof(line), fp) != NULL) {
        char host[256];
        unsigned int port = 0u;
        size_t i;
        int duplicate = 0;

        if (sscanf(line, "%255s %u", host, &port) != 2 || port == 0u ||
            port > 65535u) {
            continue;
        }
        for (i = 0u; i < count; ++i) {
            if (strcmp(devices[i].host, host) == 0 &&
                devices[i].port == (uint16_t)port) {
                duplicate = 1;
                break;
            }
        }
        if (!duplicate) {
            memcpy(devices[count].host, host, strlen(host) + 1u);
            devices[count].port = (uint16_t)port;
            count++;
        }
    }
    fclose(fp);
    return count;
}

static void cli_mkdir_parent(const char *path)
{
    char dir[1024];
    size_t length = strlen(path);
    size_t i;

    if (length >= sizeof(dir)) {
        return;
    }
    memcpy(dir, path, length + 1u);
    for (i = 1u; i < length; ++i) {
        if (dir[i] == '/' || dir[i] == '\\') {
            dir[i] = '\0';
#if defined(_WIN32)
            (void)_mkdir(dir);
#else
            (void)mkdir(dir, 0700);
#endif
            dir[i] = path[i];
        }
    }
}

static int cli_save_devices(const cli_device_t *devices, size_t count)
{
    char path[1024];
    FILE *fp;
    size_t i;

    if (!cli_state_path(path, sizeof(path))) {
        return 0;
    }
    cli_mkdir_parent(path);
    fp = fopen(path, "w");
    if (fp == NULL) {
        return 0;
    }
    for (i = 0u; i < count; ++i) {
        fprintf(fp, "%s %u\n", devices[i].host,
                (unsigned int)devices[i].port);
    }
    return fclose(fp) == 0;
}

/* Remembers a device as the most recent default candidate: the
 * state file is ordered most-recent-first. Save failures are
 * reported, never silent, so `connect` cannot appear to succeed
 * while leaving no default device behind. */
static void cli_remember_device(const char *host, uint16_t port)
{
    cli_device_t devices[CLI_MAX_DEVICES];
    cli_device_t reordered[CLI_MAX_DEVICES];
    size_t count = cli_load_devices(devices, CLI_MAX_DEVICES);
    size_t kept = 1u;
    size_t i;
    char path[1024];

    memcpy(reordered[0].host, host, strlen(host) + 1u);
    reordered[0].port = port;
    for (i = 0u; i < count && kept < CLI_MAX_DEVICES; ++i) {
        if (strcmp(devices[i].host, host) == 0 && devices[i].port == port) {
            continue;
        }
        reordered[kept++] = devices[i];
    }
    if (!cli_save_devices(reordered, kept)) {
        if (cli_state_path(path, sizeof(path))) {
            fprintf(stderr,
                    "cadb: warning: cannot save the known-device list "
                    "to %s; this device will not become the default.\n",
                    path);
        } else {
            fprintf(stderr,
                    "cadb: warning: cannot determine the known-device "
                    "state path (set HOME or CADB_STATE); this device "
                    "will not become the default.\n");
        }
    }
}

static void cli_format_endpoint(const char *host, uint16_t port, char *out,
                                size_t capacity)
{
    if (strchr(host, ':') != NULL) {
        (void)snprintf(out, capacity, "[%s]:%u", host, (unsigned int)port);
    } else {
        (void)snprintf(out, capacity, "%s:%u", host, (unsigned int)port);
    }
}

static cadb_err_t cli_progress(void *context, const cadb_progress_t *progress)
{
    (void)context;
    fprintf(stderr, "\r%llu / %llu bytes (%u%%)",
            (unsigned long long)progress->completed_bytes,
            (unsigned long long)progress->total_bytes,
            (unsigned int)progress->percent);
    if (progress->completed_bytes == progress->total_bytes) {
        fputc('\n', stderr);
    }
    fflush(stderr);
    return CADB_OK;
}

/* ------------------------------------------------------------------ */
/* Optional OpenSSL RSA AUTH (same scheme as examples/adb_cli.c)       */
/* ------------------------------------------------------------------ */

#ifdef CADB_CLI_HAVE_OPENSSL

static void store_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static cadb_err_t cli_sign(void *context, const uint8_t *challenge,
                           size_t challenge_length, uint8_t *signature,
                           size_t capacity, size_t *out_length)
{
    EVP_PKEY *key = (EVP_PKEY *)context;
    EVP_PKEY_CTX *signer;
    size_t sig_len = capacity;
    cadb_err_t result = CADB_ERR_AUTH;

    if (key == NULL || challenge == NULL || signature == NULL ||
        out_length == NULL ||
        capacity < (size_t)EVP_PKEY_get_size(key)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    signer = EVP_PKEY_CTX_new(key, NULL);
    if (signer == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    /* The ADB challenge is already a 20-byte SHA-1 digest; sign the
     * DigestInfo directly without hashing it again. */
    if (EVP_PKEY_sign_init(signer) == 1 &&
        EVP_PKEY_CTX_set_rsa_padding(signer, RSA_PKCS1_PADDING) == 1 &&
        EVP_PKEY_CTX_set_signature_md(signer, EVP_sha1()) == 1 &&
        EVP_PKEY_sign(signer, signature, &sig_len, challenge,
                      challenge_length) == 1) {
        *out_length = sig_len;
        result = CADB_OK;
    }
    EVP_PKEY_CTX_free(signer);
    return result;
}

static cadb_err_t cli_public_key(void *context, uint8_t *out, size_t capacity,
                                 size_t *out_length)
{
    EVP_PKEY *key = (EVP_PKEY *)context;
    BIGNUM *modulus = NULL;
    BIGNUM *exponent = NULL;
    BIGNUM *rr = NULL;
    BIGNUM *radix = NULL;
    BN_CTX *bn_ctx = NULL;
    uint8_t encoded[524];
    uint8_t base64[705];
    static const char comment[] = " user@cadb";
    int b64_len;
    uint32_t i;
    uint32_t n0inv = 1u;
    uint32_t low;
    cadb_err_t result = CADB_ERR_AUTH;

    if (key == NULL || out == NULL || out_length == NULL || capacity < 700u ||
        EVP_PKEY_get_bits(key) != 2048 ||
        EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &modulus) != 1 ||
        EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &exponent) != 1) {
        goto cleanup;
    }
    if (modulus == NULL || exponent == NULL || BN_num_bytes(modulus) != 256 ||
        BN_num_bits(exponent) > 32) {
        goto cleanup;
    }
    memset(encoded, 0, sizeof(encoded));
    store_le32(encoded, 64u);
    low = (uint32_t)BN_get_word(modulus);
    for (i = 0u; i < 5u; ++i) {
        n0inv *= 2u - low * n0inv;
    }
    store_le32(encoded + 4, 0u - n0inv);
    if (BN_bn2lebinpad(modulus, encoded + 8, 256) != 256) {
        goto cleanup;
    }
    rr = BN_new();
    radix = BN_new();
    bn_ctx = BN_CTX_new();
    if (rr == NULL || radix == NULL || bn_ctx == NULL || !BN_one(radix) ||
        !BN_lshift(radix, radix, 4096) || !BN_mod(rr, radix, modulus, bn_ctx) ||
        BN_bn2lebinpad(rr, encoded + 264, 256) != 256 ||
        BN_bn2lebinpad(exponent, encoded + 520, 4) != 4) {
        goto cleanup;
    }
    b64_len = EVP_EncodeBlock(base64, encoded, (int)sizeof(encoded));
    if (b64_len != 700 ||
        (size_t)b64_len + sizeof(comment) - 1u > capacity) {
        goto cleanup;
    }
    memcpy(out, base64, (size_t)b64_len);
    memcpy(out + b64_len, comment, sizeof(comment) - 1u);
    *out_length = (size_t)b64_len + sizeof(comment) - 1u;
    result = CADB_OK;

cleanup:
    BN_free(modulus);
    BN_free(exponent);
    BN_free(rr);
    BN_free(radix);
    BN_CTX_free(bn_ctx);
    return result;
}

/* Loads the AUTH key. An explicit --key/$CADB_KEY must load; the
 * default ~/.android/adbkey is used only when it exists. */
static int cli_load_key(const cli_options_t *options, EVP_PKEY **out_key)
{
    const char *key_path = options->key_path;
    int explicit_path = key_path != NULL;
    char default_key[1024];
    FILE *fp;
    EVP_PKEY *pkey;

    *out_key = NULL;
    if (key_path == NULL) {
        key_path = getenv("CADB_KEY");
        explicit_path = key_path != NULL && *key_path != '\0';
    }
    if (!explicit_path) {
        const char *home = getenv("HOME");
        if (home == NULL ||
            snprintf(default_key, sizeof(default_key), "%s/.android/adbkey",
                     home) >= (int)sizeof(default_key)) {
            return 1; /* no key: connect without AUTH */
        }
        key_path = default_key;
    }
    fp = fopen(key_path, "r");
    if (fp == NULL) {
        if (explicit_path) {
            fprintf(stderr, "cadb: cannot open ADB private key: %s\n",
                    key_path);
            return 0;
        }
        return 1;
    }
    pkey = PEM_read_PrivateKey(fp, NULL, PEM_def_callback, NULL);
    fclose(fp);
    if (pkey == NULL || EVP_PKEY_base_id(pkey) != EVP_PKEY_RSA ||
        EVP_PKEY_get_bits(pkey) != 2048) {
        fprintf(stderr,
                "cadb: ADB private key must be a readable 2048-bit RSA "
                "PEM key: %s\n",
                key_path);
        EVP_PKEY_free(pkey);
        return explicit_path ? 0 : 1;
    }
    *out_key = pkey;
    return 1;
}

#endif /* CADB_CLI_HAVE_OPENSSL */

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

static void cli_session_close(cli_session_t *session)
{
    cadb_destroy(session->adb);
    session->adb = NULL;
    if (session->net != NULL &&
        session->socket_handle != CADB_INVALID_SOCKET) {
        cadb_net_close(session->net, session->socket_handle);
        session->socket_handle = CADB_INVALID_SOCKET;
    }
    cadb_net_destroy(session->net);
    session->net = NULL;
#ifdef CADB_CLI_HAVE_OPENSSL
    EVP_PKEY_free(session->key);
    session->key = NULL;
#endif
    if (g_cancel == session->cancel) {
        g_cancel = NULL;
    }
    cadb_cancel_destroy(session->cancel);
    session->cancel = NULL;
}

static int cli_session_open(const cli_options_t *options,
                            cli_session_t *session)
{
    cadb_net_config_t net_config = {0};
    cadb_endpoint_t endpoint = {0};
    cadb_config_t config = {0};
    cadb_err_t err;

    memset(session, 0, sizeof(*session));
    session->socket_handle = CADB_INVALID_SOCKET;

    err = cadb_cancel_create(&session->cancel);
    if (err != CADB_OK) {
        return options->quiet ? CLI_EXIT_ERROR
                              : cli_error(err, "create cancellation token");
    }
    g_cancel = session->cancel;
    (void)signal(SIGINT, cli_signal_handler);
#if defined(SIGPIPE)
    (void)signal(SIGPIPE, SIG_IGN);
#endif

#ifdef CADB_CLI_HAVE_OPENSSL
    if (!cli_load_key(options, &session->key)) {
        cli_session_close(session);
        return CLI_EXIT_ERROR;
    }
#else
    if (options->key_path != NULL) {
        fprintf(stderr,
                "cadb: this build has no OpenSSL; --key is unavailable "
                "and AUTH-requiring devices cannot be used.\n");
        cli_session_close(session);
        return CLI_EXIT_ERROR;
    }
#endif

    net_config.default_timeout_ms = options->timeout_ms;
    err = cadb_net_create(&net_config, &session->net);
    if (err != CADB_OK) {
        cli_session_close(session);
        return options->quiet ? CLI_EXIT_ERROR
                              : cli_error(err, "create transport");
    }
    memcpy(endpoint.host, options->host, strlen(options->host) + 1u);
    endpoint.port = options->port;
    err = cadb_net_connect(session->net, &endpoint, options->timeout_ms,
                           session->cancel, &session->socket_handle);
    if (err != CADB_OK) {
        if (!options->quiet) {
            fprintf(stderr, "cadb: cannot connect to %s:%u\n", options->host,
                    (unsigned int)options->port);
        }
        cli_session_close(session);
        return options->quiet ? CLI_EXIT_ERROR : cli_error(err, "connect");
    }
    config.net = session->net;
    config.socket_handle = session->socket_handle;
    config.timeout_ms = options->io_timeout_ms != 0u
                            ? options->io_timeout_ms
                            : options->timeout_ms;
    config.auth_timeout_ms = CLI_AUTH_TIMEOUT_MS;
#ifdef CADB_CLI_HAVE_OPENSSL
    if (session->key != NULL) {
        config.auth.context = session->key;
        config.auth.sign = cli_sign;
        config.auth.get_public_key = cli_public_key;
    }
#endif
    err = cadb_create(&config, &session->adb);
    if (err == CADB_OK) {
        err = cadb_connect(session->adb, session->cancel);
    }
    if (err != CADB_OK) {
        cli_session_close(session);
        return options->quiet ? CLI_EXIT_ERROR
                              : cli_error(err, "ADB handshake");
    }
    if (options->register_device) {
        cli_remember_device(options->host, options->port);
    }
    return CLI_EXIT_OK;
}

static int cli_make_sync(cli_session_t *session, cadb_sync_t **out_sync)
{
    cadb_sync_config_t config = {0};
    cadb_err_t err;
    config.adb = session->adb;
    config.progress = cli_progress;
    err = cadb_sync_create(&config, out_sync);
    if (err != CADB_OK) {
        return cli_error(err, "create SYNC client");
    }
    return CLI_EXIT_OK;
}

static int cli_make_runner(cli_session_t *session, cadb_sync_t *sync,
                           cadb_task_runner_t **out_runner)
{
    cadb_task_config_t config = {0};
    cadb_err_t err;
    config.adb = session->adb;
    config.sync = sync;
    err = cadb_task_runner_create(&config, out_runner);
    if (err != CADB_OK) {
        return cli_error(err, "create task runner");
    }
    return CLI_EXIT_OK;
}

/* Probes one endpoint with a short, quiet handshake. Returns 1 when
 * the device answered; copies its banner when banner_out is given. */
static int cli_probe_device(const cli_options_t *options,
                            const cli_device_t *device, char *banner_out,
                            size_t banner_capacity)
{
    cli_options_t probe = *options;
    cli_session_t session;
    int result;

    memcpy(probe.host, device->host, strlen(device->host) + 1u);
    probe.port = device->port;
    if (probe.timeout_ms > 2000u) {
        probe.timeout_ms = 2000u;
    }
    probe.io_timeout_ms = 0u;
    probe.quiet = 1;
    probe.register_device = 0;
    result = cli_session_open(&probe, &session);
    if (result != CLI_EXIT_OK) {
        return 0;
    }
    if (banner_out != NULL && banner_capacity > 0u) {
        (void)snprintf(banner_out, banner_capacity, "%s",
                       cadb_get_peer_banner(session.adb));
    }
    cli_session_close(&session);
    return 1;
}

/* adb-style default device selection: an explicit -s/-H/$CADB_HOST
 * wins; otherwise the single known device is used, the most
 * recently connected one when it is online, or the single online
 * one when several are known. */
static int cli_resolve_device(cli_options_t *options)
{
    cli_device_t devices[CLI_MAX_DEVICES];
    size_t count;
    size_t i;
    size_t online_count = 0u;
    cli_device_t online;

    if (options->explicit_host) {
        return CLI_EXIT_OK;
    }
    count = cli_load_devices(devices, CLI_MAX_DEVICES);
    if (count == 0u) {
        char path[1024];
        if (cli_state_path(path, sizeof(path))) {
            fprintf(stderr,
                    "cadb: no device known (state: %s); run "
                    "`cadb connect <host[:port]>` first, or pass "
                    "-s <host[:port]>.\n",
                    path);
        } else {
            fprintf(stderr,
                    "cadb: no device known; run "
                    "`cadb connect <host[:port]>` first, or pass "
                    "-s <host[:port]>.\n");
        }
        return CLI_EXIT_ERROR;
    }
    if (count == 1u) {
        memcpy(options->host, devices[0].host,
               strlen(devices[0].host) + 1u);
        if (!options->explicit_port) {
            options->port = devices[0].port;
        }
        return CLI_EXIT_OK;
    }
    /* The most recently connected device wins when it is online,
     * even if other known devices are online too. */
    if (cli_probe_device(options, &devices[0], NULL, 0u)) {
        memcpy(options->host, devices[0].host,
               strlen(devices[0].host) + 1u);
        if (!options->explicit_port) {
            options->port = devices[0].port;
        }
        return CLI_EXIT_OK;
    }
    memset(&online, 0, sizeof(online));
    {
        cli_device_t online_devices[CLI_MAX_DEVICES];
        size_t online_index;

        for (i = 1u; i < count; ++i) {
            if (cli_probe_device(options, &devices[i], NULL, 0u)) {
                online_devices[online_count++] = devices[i];
            }
        }
        if (online_count == 1u) {
            online = online_devices[0];
        } else if (online_count > 1u) {
            fprintf(stderr,
                    "cadb: %u devices online; select one with -s "
                    "<host[:port]>:\n",
                    (unsigned int)online_count);
            for (online_index = 0u; online_index < online_count;
                 ++online_index) {
                char endpoint[320];
                cli_format_endpoint(online_devices[online_index].host,
                                    online_devices[online_index].port,
                                    endpoint, sizeof(endpoint));
                fprintf(stderr, "  %s\n", endpoint);
            }
            return CLI_EXIT_ERROR;
        }
    }
    if (online_count == 1u) {
        memcpy(options->host, online.host, strlen(online.host) + 1u);
        if (!options->explicit_port) {
            options->port = online.port;
        }
        return CLI_EXIT_OK;
    }
    if (online_count == 0u) {
        fprintf(stderr,
                "cadb: none of the %u known devices is online; run "
                "`cadb devices` or `cadb connect <host[:port]>`.\n",
                (unsigned int)count);
        return CLI_EXIT_ERROR;
    }
    return CLI_EXIT_ERROR;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static void print_usage(FILE *out)
{
    fprintf(out,
            "cadb %s\n"
            "A lightweight ADB client in C11 \u2014 connect, shell, "
            "transfer, install\n"
            "Homepage: https://cadb.weenas.com\n"
            "\n"
            "Usage: cadb [global options] <command> [arguments]\n"
            "\n"
            "Global options (before the command):\n"
            "  -H, --host <host>     device host ($CADB_HOST; default: the\n"
            "                        most recently connected device)\n"
            "  -P, --port <port>     device port (default %u, $CADB_PORT)\n"
            "  -s <host[:port]>      device endpoint, adb-style; only needed\n"
            "                        to override the default device\n"
            "      --timeout <ms>    per-operation timeout (default %u)\n"
            "      --key <path>      RSA AUTH key (default $CADB_KEY or\n"
            "                        ~/.android/adbkey when present)\n"
            "\n"
            "Commands:\n"
            "  connect [host[:port]]     verify the handshake and remember\n"
            "                            the device as a default candidate\n"
            "  disconnect [host[:port]]  forget one known device, or all\n"
            "  pair [host[:port]] [code] wireless pairing (not yet "
            "supported)\n"
            "  devices [--subnet <a.b.c>] list known devices and their\n"
            "                            status; --subnet scans and remembers\n"
            "  shell [command...]        run a shell v2 command, or an\n"
            "                            interactive PTY shell without one\n"
            "  exec <service>            run a raw ADB service, print output\n"
            "  push <local> <remote> [--mode <octal>] [--tar|--sync]\n"
            "                        [--resume]  file or directory tree\n"
            "  pull <remote> <local> [--tar|--sync] [--resume]\n"
            "  stat <remote>             show remote file metadata\n"
            "  list <remote-dir>         list a remote directory (alias: ls)\n"
            "  install <apk> [split...]  install one APK or a split set\n"
            "  forward [--once] <local-port> <device-port>\n"
            "                            forward localhost connections to the\n"
            "                            device until interrupted (Ctrl-C)\n"
            "  version                   print the cadb version\n"
            "  help                      show this help\n"
            "\n"
            "Exit codes: 0 success, 1 operation error, 2 usage error,\n"
            "3 not supported. `shell` exits with the remote exit code.\n",
            cadb_version_string(), (unsigned int)CADB_DEFAULT_PORT,
            (unsigned int)CLI_DEFAULT_TIMEOUT_MS);
}

static int cmd_connect(const cli_options_t *options, int argc, char **argv,
                       int first)
{
    cli_options_t target = *options;
    cli_session_t session;
    int result;

    if (argc - first > 1) {
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
    if (argc - first == 1) {
        if (!parse_endpoint(argv[first], &target)) {
            fprintf(stderr, "cadb: invalid endpoint: %s\n", argv[first]);
            return CLI_EXIT_USAGE;
        }
        target.explicit_host = 1;
    } else {
        result = cli_resolve_device(&target);
        if (result != CLI_EXIT_OK) {
            return result;
        }
    }
    target.register_device = 1;
    result = cli_session_open(&target, &session);
    if (result != CLI_EXIT_OK) {
        return result;
    }
    printf("connected to %s:%u\n", target.host, (unsigned int)target.port);
    printf("banner: %s\n", cadb_get_peer_banner(session.adb));
    printf("max_payload: %u\n", (unsigned int)cadb_get_max_payload(session.adb));
    cli_session_close(&session);
    return CLI_EXIT_OK;
}


static int cmd_disconnect(const cli_options_t *options, int argc, char **argv,
                          int first)
{
    cli_device_t devices[CLI_MAX_DEVICES];
    size_t count;
    size_t kept = 0u;
    size_t i;

    (void)options;
    if (argc - first > 1) {
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
    count = cli_load_devices(devices, CLI_MAX_DEVICES);
    if (argc - first == 0) {
        if (!cli_save_devices(devices, 0u)) {
            fprintf(stderr, "cadb: cannot update the known-device list\n");
            return CLI_EXIT_ERROR;
        }
        printf("disconnected all devices\n");
        return CLI_EXIT_OK;
    }
    {
        cli_options_t target;
        int has_port;
        char endpoint[320];

        memset(&target, 0, sizeof(target));
        target.port = (uint16_t)CADB_DEFAULT_PORT;
        if (!parse_endpoint(argv[first], &target)) {
            fprintf(stderr, "cadb: invalid endpoint: %s\n", argv[first]);
            return CLI_EXIT_USAGE;
        }
        has_port = strchr(argv[first], ':') != NULL &&
                   strchr(argv[first], ':') ==
                       strrchr(argv[first], ':');
        if (argv[first][0] == '[') {
            const char *close_bracket = strchr(argv[first], ']');
            has_port = close_bracket != NULL && close_bracket[1] == ':';
        }
        for (i = 0u; i < count; ++i) {
            int match = strcmp(devices[i].host, target.host) == 0 &&
                        (!has_port || devices[i].port == target.port);
            if (!match) {
                devices[kept++] = devices[i];
            }
        }
        if (kept == count) {
            fprintf(stderr, "cadb: no such known device: %s\n", argv[first]);
            return CLI_EXIT_ERROR;
        }
        if (!cli_save_devices(devices, kept)) {
            fprintf(stderr, "cadb: cannot update the known-device list\n");
            return CLI_EXIT_ERROR;
        }
        cli_format_endpoint(target.host,
                            has_port ? target.port
                                     : (uint16_t)CADB_DEFAULT_PORT,
                            endpoint, sizeof(endpoint));
        printf("disconnected %s\n", has_port ? endpoint : target.host);
        return CLI_EXIT_OK;
    }
}

static int cmd_pair(const cli_options_t *options, int argc, char **argv,
                    int first)
{
    (void)options;
    (void)argc;
    (void)argv;
    (void)first;
    fprintf(stderr,
            "cadb: wireless pairing is not yet supported by the CLI.\n"
            "The cadb-pairing protocol layer exists in libcadb, but the "
            "SPAKE2/TLS backend and identity storage are host-provided and "
            "not bundled in this binary yet. Pair with another tool, then "
            "use `cadb connect <host>:<port>`.\n");
    return CLI_EXIT_NOT_SUPPORTED;
}

typedef struct cli_scan {
    cli_device_t found[CLI_MAX_DEVICES];
    size_t count;
} cli_scan_t;

static cadb_err_t device_found(void *context, const cadb_device_info_t *device)
{
    cli_scan_t *scan = (cli_scan_t *)context;
    char endpoint[320];

    cli_format_endpoint(device->endpoint.host, device->endpoint.port,
                        endpoint, sizeof(endpoint));
    printf("%s\tdevice\n", endpoint);
    fflush(stdout);
    if (scan->count < CLI_MAX_DEVICES) {
        memcpy(scan->found[scan->count].host, device->endpoint.host,
               strlen(device->endpoint.host) + 1u);
        scan->found[scan->count].port = device->endpoint.port;
        scan->count++;
    }
    return CADB_OK;
}

static int cmd_devices(const cli_options_t *options, int argc, char **argv,
                       int first)
{
    const char *subnet = NULL;
    int i;

    for (i = first; i < argc; ++i) {
        if (strcmp(argv[i], "--subnet") == 0 && i + 1 < argc) {
            subnet = argv[++i];
        } else {
            print_usage(stderr);
            return CLI_EXIT_USAGE;
        }
    }
    printf("List of devices attached\n");
    if (subnet == NULL) {
        cli_device_t devices[CLI_MAX_DEVICES];
        size_t count = cli_load_devices(devices, CLI_MAX_DEVICES);
        size_t index;

        if (options->explicit_host) {
            int known = 0;
            for (index = 0u; index < count; ++index) {
                if (strcmp(devices[index].host, options->host) == 0 &&
                    devices[index].port == options->port) {
                    known = 1;
                    break;
                }
            }
            if (!known && count < CLI_MAX_DEVICES) {
                memcpy(devices[count].host, options->host,
                       strlen(options->host) + 1u);
                devices[count].port = options->port;
                count++;
            }
        }
        if (count == 0u) {
            char path[1024];
            if (cli_state_path(path, sizeof(path))) {
                fprintf(stderr,
                        "cadb: no known devices (state: %s); run "
                        "`cadb connect <host[:port]>` first.\n",
                        path);
            } else {
                fprintf(stderr,
                        "cadb: no known devices; run "
                        "`cadb connect <host[:port]>` first.\n");
            }
        }
        for (index = 0u; index < count; ++index) {
            char endpoint[320];
            char banner[512];
            int online;

            banner[0] = '\0';
            online = cli_probe_device(options, &devices[index], banner,
                                      sizeof(banner));
            cli_format_endpoint(devices[index].host, devices[index].port,
                                endpoint, sizeof(endpoint));
            if (online) {
                printf("%s\tdevice\t%s\n", endpoint, banner);
            } else {
                printf("%s\toffline\n", endpoint);
            }
        }
        fflush(stdout);
        return CLI_EXIT_OK;
    }
    {
        cadb_net_config_t net_config = {0};
        cadb_net_t *net = NULL;
        cadb_discovery_options_t discovery = {0};
        cadb_cancel_t *cancel = NULL;
        cli_scan_t scan;
        cadb_err_t err;

        memset(&scan, 0, sizeof(scan));
        net_config.default_timeout_ms = 300u;
        err = cadb_net_create(&net_config, &net);
        if (err == CADB_OK) {
            err = cadb_cancel_create(&cancel);
        }
        if (err != CADB_OK) {
            cadb_net_destroy(net);
            return cli_error(err, "create transport");
        }
        g_cancel = cancel;
        (void)signal(SIGINT, cli_signal_handler);
        discovery.ipv4_subnet_prefix = subnet;
        discovery.first_host = 1u;
        discovery.last_host = 254u;
        discovery.port = options->port;
        discovery.timeout_ms = 300u;
        err = cadb_discover_ipv4_range(net, &discovery, device_found, &scan,
                                       cancel);
        g_cancel = NULL;
        cadb_cancel_destroy(cancel);
        cadb_net_destroy(net);
        if (err != CADB_OK) {
            return cli_error(err, "discovery scan");
        }
        for (i = 0; (size_t)i < scan.count; ++i) {
            cli_remember_device(scan.found[i].host, scan.found[i].port);
        }
        fprintf(stderr, "%u device(s) with port %u open on %s.0/24\n",
                (unsigned int)scan.count, (unsigned int)options->port,
                subnet);
        return CLI_EXIT_OK;
    }
}

static int run_shell_command(cli_session_t *session, const char *command)
{
    uint8_t *stdout_buf = (uint8_t *)malloc(CLI_SHELL_BUFFER_SIZE);
    uint8_t *stderr_buf = (uint8_t *)malloc(CLI_SHELL_BUFFER_SIZE);
    cadb_shell_v2_result_t result = {0};
    cadb_err_t err;
    int exit_code;

    if (stdout_buf == NULL || stderr_buf == NULL) {
        free(stdout_buf);
        free(stderr_buf);
        return cli_error(CADB_ERR_NO_MEMORY, "allocate shell buffers");
    }
    err = cadb_exec_shell_v2(session->adb, command, stdout_buf,
                             CLI_SHELL_BUFFER_SIZE, stderr_buf,
                             CLI_SHELL_BUFFER_SIZE, &result, session->cancel);
    if (err != CADB_OK) {
        free(stdout_buf);
        free(stderr_buf);
        return cli_error(err, "shell");
    }
    if (result.stdout_length > 0u) {
        fwrite(stdout_buf, 1u, result.stdout_length, stdout);
        fflush(stdout);
    }
    if (result.stderr_length > 0u) {
        fwrite(stderr_buf, 1u, result.stderr_length, stderr);
        fflush(stderr);
    }
    if (result.stdout_truncated || result.stderr_truncated) {
        fprintf(stderr, "cadb: shell output truncated at %u bytes\n",
                (unsigned int)CLI_SHELL_BUFFER_SIZE);
    }
    free(stdout_buf);
    free(stderr_buf);
    exit_code = result.exit_code;
    if (exit_code < 0) {
        fprintf(stderr, "cadb: device closed the shell without an exit "
                        "code\n");
        return CLI_EXIT_ERROR;
    }
    return exit_code > 255 ? 255 : exit_code;
}

/* ---------------- interactive PTY shell ---------------- */

static volatile int g_pty_winch;

#if !defined(_WIN32)
static void cli_winch_handler(int signo)
{
    (void)signo;
    g_pty_winch = 1;
}
#endif

static void cli_sleep_ms(unsigned int ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec pause_time;
    pause_time.tv_sec = (time_t)(ms / 1000u);
    pause_time.tv_nsec = (long)(ms % 1000u) * 1000000L;
    (void)nanosleep(&pause_time, NULL);
#endif
}

typedef struct cli_pty {
    cli_session_t *session;
    cadb_stream_t *stream;
    volatile int stop;
} cli_pty_t;

/* One shell v2 record. The stream permits a single in-flight
 * operation, so writes retry while a read holds the stream; the PTY
 * session uses a short I/O timeout so reads yield regularly. */
static cadb_err_t cli_pty_write_record(cli_pty_t *pty, uint8_t id,
                                       const uint8_t *payload, size_t length)
{
    uint8_t *record = (uint8_t *)malloc(5u + length);
    cadb_err_t err;

    if (record == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
    record[0] = id;
    record[1] = (uint8_t)length;
    record[2] = (uint8_t)(length >> 8);
    record[3] = (uint8_t)(length >> 16);
    record[4] = (uint8_t)(length >> 24);
    if (length > 0u) {
        memcpy(record + 5u, payload, length);
    }
    do {
        err = cadb_stream_write(pty->stream, record, 5u + length,
                                pty->session->cancel);
        if (err == CADB_ERR_BUSY && !pty->stop) {
            cli_sleep_ms(2u);
        }
    } while (err == CADB_ERR_BUSY && !pty->stop);
    free(record);
    return err;
}

static void cli_pty_send_window_size(cli_pty_t *pty)
{
    unsigned int rows = 24u;
    unsigned int cols = 80u;
    char text[64];
    int written;

#if defined(_WIN32)
    {
        CONSOLE_SCREEN_BUFFER_INFO info;
        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        if (out != INVALID_HANDLE_VALUE &&
            GetConsoleScreenBufferInfo(out, &info)) {
            cols = (unsigned int)(info.srWindow.Right - info.srWindow.Left + 1);
            rows = (unsigned int)(info.srWindow.Bottom - info.srWindow.Top + 1);
        }
    }
#else
    {
        struct winsize size;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 &&
            size.ws_row > 0u && size.ws_col > 0u) {
            rows = (unsigned int)size.ws_row;
            cols = (unsigned int)size.ws_col;
        }
    }
#endif
    written = snprintf(text, sizeof(text), "%ux%u,0x0", rows, cols);
    if (written > 0) {
        (void)cli_pty_write_record(pty, 5u, (const uint8_t *)text,
                                   (size_t)written);
    }
}

static void cli_pty_stdin_loop(cli_pty_t *pty)
{
    uint8_t buffer[4096];

    while (!pty->stop) {
        long got;
#if defined(_WIN32)
        DWORD read_count = 0u;
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), buffer,
                      (DWORD)sizeof(buffer), &read_count, NULL)) {
            break;
        }
        got = (long)read_count;
#else
        ssize_t read_count = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (read_count < 0 && errno == EINTR && !pty->stop) {
            continue;
        }
        got = (long)read_count;
#endif
        if (got <= 0) {
            break;
        }
        if (cli_pty_write_record(pty, CADB_SHELL_V2_STDIN, buffer,
                                 (size_t)got) != CADB_OK) {
            return;
        }
    }
    if (!pty->stop) {
        (void)cli_pty_write_record(pty, 4u, NULL, 0u); /* close stdin */
    }
}

#if defined(_WIN32)
static DWORD WINAPI cli_pty_stdin_thread(LPVOID arg)
{
    cli_pty_stdin_loop((cli_pty_t *)arg);
    return 0u;
}
#else
static void *cli_pty_stdin_thread(void *arg)
{
    cli_pty_stdin_loop((cli_pty_t *)arg);
    return NULL;
}
#endif

static void cli_write_stdout(const uint8_t *data, size_t length)
{
    while (length > 0u) {
#if defined(_WIN32)
        DWORD written = 0u;
        if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), data,
                       (DWORD)length, &written, NULL) || written == 0u) {
            return;
        }
        data += written;
        length -= (size_t)written;
#else
        ssize_t written = write(STDOUT_FILENO, data, length);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return;
        }
        data += (size_t)written;
        length -= (size_t)written;
#endif
    }
}

static int cli_stdin_is_tty(void)
{
#if defined(_WIN32)
    return _isatty(_fileno(stdin)) && _isatty(_fileno(stdout));
#else
    return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
#endif
}

static int run_pty_shell(const cli_options_t *options)
{
    cli_options_t target = *options;
    cli_session_t session;
    cli_pty_t pty;
    char service[320];
    const char *term = getenv("TERM");
    char term_clean[64];
    size_t i;
    cadb_err_t err;
    int result;
    int exit_code = -1;
    uint8_t header[5];
    size_t header_length = 0u;
    uint32_t payload_left = 0u;
    uint8_t record_id = 0u;
    uint8_t *buffer;
#if defined(_WIN32)
    HANDLE stdin_handle = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE stdout_handle = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD saved_in_mode = 0u;
    DWORD saved_out_mode = 0u;
    int raw_active = 0;
#else
    struct termios saved_termios;
    int raw_active = 0;
#endif

    /* Short stream I/O timeout: reads and stdin writes share one
     * stream claim, so each side must yield to the other. */
    target.io_timeout_ms = 250u;
    result = cli_session_open(&target, &session);
    if (result != CLI_EXIT_OK) {
        return result;
    }
    if (term == NULL || *term == '\0') {
        term = "xterm-256color";
    }
    for (i = 0u; i + 1u < sizeof(term_clean) && term[i] != '\0'; ++i) {
        char c = term[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        term_clean[i] = ok ? c : '-';
    }
    term_clean[i] = '\0';
    (void)snprintf(service, sizeof(service), "shell,v2,pty,TERM=%s:",
                   term_clean);
    memset(&pty, 0, sizeof(pty));
    pty.session = &session;
    err = cadb_open_stream(session.adb, service, session.cancel,
                           &pty.stream);
    if (err != CADB_OK) {
        cli_session_close(&session);
        return cli_error(err, "open PTY shell");
    }
    buffer = (uint8_t *)malloc(65536u);
    if (buffer == NULL) {
        cadb_stream_close(pty.stream);
        cli_session_close(&session);
        return cli_error(CADB_ERR_NO_MEMORY, "allocate PTY buffer");
    }

    if (cli_stdin_is_tty()) {
#if defined(_WIN32)
        if (GetConsoleMode(stdin_handle, &saved_in_mode) &&
            GetConsoleMode(stdout_handle, &saved_out_mode)) {
            (void)SetConsoleMode(
                stdin_handle,
                saved_in_mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT |
                                  ENABLE_PROCESSED_INPUT));
            (void)SetConsoleMode(stdout_handle,
                                 saved_out_mode |
                                     ENABLE_VIRTUAL_TERMINAL_PROCESSING);
            raw_active = 1;
        }
#else
        if (tcgetattr(STDIN_FILENO, &saved_termios) == 0) {
            struct termios raw = saved_termios;
            raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
            raw.c_oflag &= ~(tcflag_t)OPOST;
            raw.c_cflag |= (tcflag_t)CS8;
            raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
            raw.c_cc[VMIN] = 1;
            raw.c_cc[VTIME] = 0;
            if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
                raw_active = 1;
            }
        }
        (void)signal(SIGWINCH, cli_winch_handler);
#endif
    }

    cli_pty_send_window_size(&pty);
#if defined(_WIN32)
    {
        HANDLE thread = CreateThread(NULL, 0u, cli_pty_stdin_thread, &pty,
                                     0u, NULL);
        if (thread != NULL) {
            CloseHandle(thread);
        }
    }
#else
    {
        pthread_t thread;
        if (pthread_create(&thread, NULL, cli_pty_stdin_thread, &pty) == 0) {
            (void)pthread_detach(thread);
        }
    }
#endif

    result = CLI_EXIT_OK;
    for (;;) {
        size_t got = 0u;
        size_t offset = 0u;

        if (g_pty_winch) {
            g_pty_winch = 0;
            cli_pty_send_window_size(&pty);
        }
        err = cadb_stream_read(pty.stream, buffer, 65536u, &got,
                               session.cancel);
        if (err == CADB_ERR_TIMEOUT || err == CADB_ERR_BUSY) {
            if (cadb_cancel_is_triggered(session.cancel)) {
                result = CLI_EXIT_ERROR;
                break;
            }
            /* Yield the stream claim so the stdin writer can run;
             * re-claiming immediately would starve it. */
            cli_sleep_ms(10u);
            continue;
        }
        if (err != CADB_OK) {
            result = cli_error(err, "PTY shell");
            break;
        }
        if (got == 0u) {
            break; /* peer closed */
        }
        while (offset < got) {
            if (header_length < sizeof(header)) {
                size_t take = sizeof(header) - header_length;
                if (take > got - offset) {
                    take = got - offset;
                }
                memcpy(header + header_length, buffer + offset, take);
                header_length += take;
                offset += take;
                if (header_length == sizeof(header)) {
                    record_id = header[0];
                    payload_left = (uint32_t)header[1] |
                                   ((uint32_t)header[2] << 8) |
                                   ((uint32_t)header[3] << 16) |
                                   ((uint32_t)header[4] << 24);
                    if (payload_left == 0u) {
                        header_length = 0u;
                    }
                }
                continue;
            }
            {
                size_t take = got - offset;
                if (take > (size_t)payload_left) {
                    take = (size_t)payload_left;
                }
                if (record_id == CADB_SHELL_V2_STDOUT ||
                    record_id == CADB_SHELL_V2_STDERR) {
                    cli_write_stdout(buffer + offset, take);
                } else if (record_id == CADB_SHELL_V2_EXIT && take > 0u) {
                    exit_code = (int)buffer[offset];
                }
                offset += take;
                payload_left -= (uint32_t)take;
                if (payload_left == 0u) {
                    header_length = 0u;
                }
            }
        }
        if (exit_code >= 0) {
            break;
        }
    }

    pty.stop = 1;
    if (raw_active) {
#if defined(_WIN32)
        (void)SetConsoleMode(stdin_handle, saved_in_mode);
        (void)SetConsoleMode(stdout_handle, saved_out_mode);
#else
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
        (void)signal(SIGWINCH, SIG_DFL);
#endif
    }
    free(buffer);
    /* The detached stdin thread may still be blocked reading the
     * terminal; the process exits right after this returns, so the
     * stream/session are deliberately left for the OS to close
     * rather than freed under that thread. */
    if (result != CLI_EXIT_OK) {
        return result;
    }
    return exit_code >= 0 ? (exit_code > 255 ? 255 : exit_code)
                          : CLI_EXIT_OK;
}

static int cmd_shell(const cli_options_t *options, int argc, char **argv,
                     int first)
{
    cli_session_t session;
    int result;

    if (argc <= first &&
        (cli_stdin_is_tty() || getenv("CADB_FORCE_PTY") != NULL)) {
        return run_pty_shell(options);
    }
    result = cli_session_open(options, &session);
    if (result != CLI_EXIT_OK) {
        return result;
    }
    if (argc > first) {
        char *command = join_args(argc, argv, first);
        if (command == NULL) {
            cli_session_close(&session);
            return cli_error(CADB_ERR_NO_MEMORY, "join shell command");
        }
        result = run_shell_command(&session, command);
        free(command);
    } else {
        /* Non-TTY stdin: one shell v2 command per line. */
        char line[4096];
        result = CLI_EXIT_OK;
        for (;;) {
            size_t length;
            fprintf(stderr, "cadb> ");
            fflush(stderr);
            if (fgets(line, sizeof(line), stdin) == NULL) {
                fputc('\n', stderr);
                break;
            }
            length = strlen(line);
            while (length > 0u &&
                   (line[length - 1u] == '\n' || line[length - 1u] == '\r')) {
                line[--length] = '\0';
            }
            if (length == 0u) {
                continue;
            }
            if (strcmp(line, "exit") == 0 || strcmp(line, "quit") == 0) {
                break;
            }
            result = run_shell_command(&session, line);
            if (cadb_cancel_is_triggered(session.cancel)) {
                break;
            }
        }
    }
    cli_session_close(&session);
    return result;
}

static int cmd_exec(const cli_options_t *options, int argc, char **argv,
                    int first)
{
    cli_session_t session;
    char *service;
    uint8_t *buffer;
    size_t length = 0u;
    cadb_err_t err;
    int result;

    if (argc <= first) {
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
    service = join_args(argc, argv, first);
    buffer = (uint8_t *)malloc(CLI_EXEC_BUFFER_SIZE);
    if (service == NULL || buffer == NULL) {
        free(service);
        free(buffer);
        return cli_error(CADB_ERR_NO_MEMORY, "allocate exec buffer");
    }
    result = cli_session_open(options, &session);
    if (result != CLI_EXIT_OK) {
        free(service);
        free(buffer);
        return result;
    }
    err = cadb_exec(session.adb, service, buffer, CLI_EXEC_BUFFER_SIZE,
                    &length, session.cancel);
    if (err == CADB_OK && length > 0u) {
        fwrite(buffer, 1u, length, stdout);
        fflush(stdout);
    }
    cli_session_close(&session);
    free(service);
    free(buffer);
    if (err != CADB_OK) {
        return cli_error(err, "exec");
    }
    return CLI_EXIT_OK;
}

static int cmd_push_pull(const cli_options_t *options, int argc, char **argv,
                         int first, int is_push)
{
    cli_session_t session;
    cadb_transfer_options_t transfer_options;
    cadb_transfer_result_t transfer_result;
    uint32_t mode = 0644u;
    cadb_err_t err;
    int result;
    int i;
    int method_seen = 0;

    memset(&transfer_options, 0, sizeof(transfer_options));
    if (argc - first < 2) {
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
    for (i = first + 2; i < argc; ++i) {
        if (strcmp(argv[i], "--tar") == 0 || strcmp(argv[i], "--sync") == 0) {
            if (method_seen) {
                print_usage(stderr);
                return CLI_EXIT_USAGE;
            }
            method_seen = 1;
            transfer_options.method = strcmp(argv[i], "--tar") == 0
                                          ? CADB_TRANSFER_TAR
                                          : CADB_TRANSFER_SYNC;
        } else if (strcmp(argv[i], "--resume") == 0) {
            transfer_options.flags |= CADB_TRANSFER_FLAG_RESUME;
        } else if (is_push && strcmp(argv[i], "--mode") == 0 &&
                   i + 1 < argc) {
            char *end = NULL;
            unsigned long value;
            errno = 0;
            value = strtoul(argv[++i], &end, 8);
            if (errno != 0 || end == NULL || *end != '\0' || value > 07777ul) {
                fprintf(stderr, "cadb: invalid octal mode: %s\n", argv[i]);
                return CLI_EXIT_USAGE;
            }
            mode = (uint32_t)value;
        } else {
            print_usage(stderr);
            return CLI_EXIT_USAGE;
        }
    }
    transfer_options.mode = mode;
    result = cli_session_open(options, &session);
    if (result != CLI_EXIT_OK) {
        return result;
    }
    if (is_push) {
        err = cadb_transfer_push(session.adb, argv[first], argv[first + 1],
                                 &transfer_options, session.cancel,
                                 &transfer_result);
    } else {
        err = cadb_transfer_pull(session.adb, argv[first], argv[first + 1],
                                 &transfer_options, session.cancel,
                                 &transfer_result);
    }
    if (err != CADB_OK) {
        result = cli_error(err, is_push ? "push" : "pull");
    } else {
        const char *method = transfer_result.method_used ==
                                     CADB_TRANSFER_USED_TAR
                                 ? "tar"
                                 : transfer_result.method_used ==
                                           CADB_TRANSFER_USED_RESUME
                                       ? "resume"
                                       : "sync";

        printf("%s %s -> %s (%s%s, %llu bytes, %u files",
               is_push ? "pushed" : "pulled", argv[first], argv[first + 1],
               method, transfer_result.fell_back ? ", fell back" : "",
               (unsigned long long)transfer_result.bytes_transferred,
               transfer_result.files_transferred);
        if (transfer_result.resumed_bytes > 0u) {
            printf(", %llu resumed",
                   (unsigned long long)transfer_result.resumed_bytes);
        }
        printf(")\n");
    }
    cli_session_close(&session);
    return result;
}

static int cmd_stat(const cli_options_t *options, int argc, char **argv,
                    int first)
{
    cli_session_t session;
    cadb_sync_t *sync = NULL;
    cadb_sync_stat_t stat = {0};
    cadb_err_t err;
    int result;

    if (argc - first != 1) {
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
    result = cli_session_open(options, &session);
    if (result != CLI_EXIT_OK) {
        return result;
    }
    result = cli_make_sync(&session, &sync);
    if (result == CLI_EXIT_OK) {
        err = cadb_sync_stat(sync, argv[first], &stat, session.cancel);
        if (err != CADB_OK) {
            result = cli_error(err, "stat");
        } else if (!stat.exists) {
            printf("%s: not found\n", argv[first]);
            result = CLI_EXIT_ERROR;
        } else {
            printf("path: %s\nmode: 0%o\nsize: %llu\nmtime: %u\n",
                   argv[first], (unsigned int)stat.mode,
                   (unsigned long long)stat.size, (unsigned int)stat.mtime);
        }
    }
    cadb_sync_destroy(sync);
    cli_session_close(&session);
    return result;
}

static int cmd_list(const cli_options_t *options, int argc, char **argv,
                    int first)
{
    cli_session_t session;
    cadb_sync_t *sync = NULL;
    cadb_sync_entry_t *entries;
    size_t count = 0u;
    size_t i;
    bool truncated = false;
    cadb_err_t err;
    int result;

    if (argc - first != 1) {
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
    entries = (cadb_sync_entry_t *)calloc(CLI_LIST_CAPACITY, sizeof(*entries));
    if (entries == NULL) {
        return cli_error(CADB_ERR_NO_MEMORY, "allocate list entries");
    }
    result = cli_session_open(options, &session);
    if (result != CLI_EXIT_OK) {
        free(entries);
        return result;
    }
    result = cli_make_sync(&session, &sync);
    if (result == CLI_EXIT_OK) {
        err = cadb_sync_list(sync, argv[first], entries, CLI_LIST_CAPACITY,
                             &count, &truncated, session.cancel);
        if (err != CADB_OK) {
            result = cli_error(err, "list");
        } else {
            for (i = 0u; i < count; ++i) {
                printf("0%o\t%llu\t%u\t%s%s\n",
                       (unsigned int)entries[i].mode,
                       (unsigned long long)entries[i].size,
                       (unsigned int)entries[i].mtime, entries[i].name,
                       entries[i].name_truncated ? " (truncated)" : "");
            }
            if (truncated) {
                fprintf(stderr, "cadb: listing truncated at %u entries\n",
                        (unsigned int)CLI_LIST_CAPACITY);
            }
        }
    }
    cadb_sync_destroy(sync);
    cli_session_close(&session);
    free(entries);
    return result;
}

static int cmd_install(const cli_options_t *options, int argc, char **argv,
                       int first)
{
    cli_session_t session;
    cadb_sync_t *sync = NULL;
    cadb_task_runner_t *runner = NULL;
    cadb_task_info_t task = {0};
    char pm_output[4096];
    cadb_err_t err = CADB_OK;
    int result;
    int count = argc - first;
    int i;

    if (count < 1 || count > (int)CADB_INSTALL_MULTIPLE_MAX_APKS) {
        fprintf(stderr, "cadb: install takes 1..%u APK paths\n",
                (unsigned int)CADB_INSTALL_MULTIPLE_MAX_APKS);
        return CLI_EXIT_USAGE;
    }
    result = cli_session_open(options, &session);
    if (result != CLI_EXIT_OK) {
        return result;
    }
    result = cli_make_sync(&session, &sync);
    if (result == CLI_EXIT_OK) {
        result = cli_make_runner(&session, sync, &runner);
    }
    if (result == CLI_EXIT_OK) {
        pm_output[0] = '\0';
        if (count == 1) {
            cadb_install_apk_request_t request = {0};
            request.local_apk_path = argv[first];
            request.remote_temp_path = "/data/local/tmp/cadb-cli-install.apk";
            request.install_output = pm_output;
            request.install_output_capacity = sizeof(pm_output);
            err = cadb_task_install_apk(runner, &request, session.cancel,
                                        &task);
        } else {
            const char **local_paths =
                (const char **)calloc((size_t)count, sizeof(char *));
            const char **remote_paths =
                (const char **)calloc((size_t)count, sizeof(char *));
            char (*remote_storage)[64] =
                (char (*)[64])calloc((size_t)count, sizeof(*remote_storage));
            cadb_install_multiple_request_t request = {0};
            if (local_paths == NULL || remote_paths == NULL ||
                remote_storage == NULL) {
                err = CADB_ERR_NO_MEMORY;
            } else {
                for (i = 0; i < count; ++i) {
                    local_paths[i] = argv[first + i];
                    (void)snprintf(remote_storage[i],
                                   sizeof(remote_storage[i]),
                                   "/data/local/tmp/cadb-cli-install-%d.apk",
                                   i);
                    remote_paths[i] = remote_storage[i];
                }
                request.local_apk_paths = local_paths;
                request.remote_temp_paths = remote_paths;
                request.apk_count = (size_t)count;
                request.install_output = pm_output;
                request.install_output_capacity = sizeof(pm_output);
                err = cadb_task_install_multiple(runner, &request,
                                                 session.cancel, &task);
            }
            free(local_paths);
            free(remote_paths);
            free(remote_storage);
        }
        if (pm_output[0] != '\0') {
            fputs(pm_output, stdout);
            fflush(stdout);
        }
        if (err != CADB_OK) {
            result = cli_error(err, "install");
        } else {
            printf("installed %d APK(s)\n", count);
        }
    }
    cadb_task_runner_destroy(runner);
    cadb_sync_destroy(sync);
    cli_session_close(&session);
    return result;
}

/* ---------------- forward (host listener) ---------------- */

static void cli_sock_close(cli_sock_t sock)
{
    if (sock == CLI_SOCK_INVALID) {
        return;
    }
#if defined(_WIN32)
    closesocket(sock);
#else
    close(sock);
#endif
}

static cli_sock_t cli_listen_localhost(uint16_t port)
{
    cli_sock_t listener;
    struct sockaddr_in addr;
    int one = 1;

#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return CLI_SOCK_INVALID;
    }
#endif
    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == CLI_SOCK_INVALID) {
        return CLI_SOCK_INVALID;
    }
    (void)setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
#if defined(_WIN32)
                     (const char *)&one,
#else
                     &one,
#endif
                     sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001u); /* 127.0.0.1 only */
    addr.sin_port = htons(port);
    if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listener, 8) != 0) {
        cli_sock_close(listener);
        return CLI_SOCK_INVALID;
    }
    return listener;
}

static int cmd_forward(const cli_options_t *options, int argc, char **argv,
                       int first)
{
    uint32_t local_port = 0u;
    uint32_t device_port = 0u;
    int once = 0;
    cli_session_t session;
    cli_sock_t listener;
    int result;

    if (argc - first >= 1 && strcmp(argv[first], "--once") == 0) {
        once = 1;
        first++;
    }
    if (argc - first != 2 ||
        !parse_u32(argv[first], 1u, 65535u, &local_port) ||
        !parse_u32(argv[first + 1], 1u, 65535u, &device_port)) {
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
    result = cli_session_open(options, &session);
    if (result != CLI_EXIT_OK) {
        return result;
    }
    listener = cli_listen_localhost((uint16_t)local_port);
    if (listener == CLI_SOCK_INVALID) {
        fprintf(stderr, "cadb: cannot listen on 127.0.0.1:%u\n",
                (unsigned int)local_port);
        cli_session_close(&session);
        return CLI_EXIT_ERROR;
    }
    printf("forwarding 127.0.0.1:%u -> %s:%u device tcp:%u "
           "(Ctrl-C to stop)\n",
           (unsigned int)local_port, options->host,
           (unsigned int)options->port, (unsigned int)device_port);
    fflush(stdout);

    result = CLI_EXIT_OK;
    while (!cadb_cancel_is_triggered(session.cancel)) {
        fd_set read_set;
        struct timeval wait_time;
        int ready;
        cli_sock_t client;
        cadb_tcp_forward_config_t config = {0};
        cadb_tcp_forward_result_t forward_result = {0};
        cadb_err_t err;

        FD_ZERO(&read_set);
        FD_SET(listener, &read_set);
        wait_time.tv_sec = 0;
        wait_time.tv_usec = 200000;
        ready = select(
#if defined(_WIN32)
            0,
#else
            listener + 1,
#endif
            &read_set, NULL, NULL, &wait_time);
        if (ready < 0) {
            if (cadb_cancel_is_triggered(session.cancel)) {
                break;
            }
            continue;
        }
        if (ready == 0) {
            continue;
        }
        client = accept(listener, NULL, NULL);
        if (client == CLI_SOCK_INVALID) {
            continue;
        }
        config.adb = session.adb;
        config.device_port = (uint16_t)device_port;
        err = cadb_tcp_forward(&config, session.net,
                               (cadb_socket_t)(intptr_t)client,
                               session.cancel, &forward_result);
        cli_sock_close(client);
        fprintf(stderr,
                "cadb: forwarded connection closed "
                "(%llu bytes to device, %llu bytes to local)\n",
                (unsigned long long)forward_result.bytes_to_device,
                (unsigned long long)forward_result.bytes_to_local);
        if (err == CADB_ERR_CANCELLED) {
            break;
        }
        if (err != CADB_OK) {
            result = cli_error(err, "forward");
            break;
        }
        if (once) {
            break;
        }
    }
    cli_sock_close(listener);
    cli_session_close(&session);
    return result;
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    cli_options_t options;
    const char *env_host;
    const char *env_port;
    int i = 1;

    memset(&options, 0, sizeof(options));
    (void)snprintf(options.host, sizeof(options.host), "127.0.0.1");
    options.port = (uint16_t)CADB_DEFAULT_PORT;
    options.timeout_ms = CLI_DEFAULT_TIMEOUT_MS;
    env_host = getenv("CADB_HOST");
    if (env_host != NULL && *env_host != '\0' &&
        strlen(env_host) < sizeof(options.host)) {
        memcpy(options.host, env_host, strlen(env_host) + 1u);
        options.explicit_host = 1;
    }
    env_port = getenv("CADB_PORT");
    if (env_port != NULL && *env_port != '\0') {
        uint32_t port = 0u;
        if (parse_u32(env_port, 1u, 65535u, &port)) {
            options.port = (uint16_t)port;
            options.explicit_port = 1;
        }
    }

    while (i < argc) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0 ||
            strcmp(arg, "help") == 0) {
            print_usage(stdout);
            return CLI_EXIT_OK;
        }
        if (strcmp(arg, "--version") == 0 || strcmp(arg, "version") == 0) {
            printf("cadb %s\n", cadb_version_string());
            return CLI_EXIT_OK;
        }
        if ((strcmp(arg, "--host") == 0 || strcmp(arg, "-H") == 0) &&
            i + 1 < argc) {
            if (strlen(argv[i + 1]) >= sizeof(options.host)) {
                fprintf(stderr, "cadb: host too long\n");
                return CLI_EXIT_USAGE;
            }
            memcpy(options.host, argv[i + 1], strlen(argv[i + 1]) + 1u);
            options.explicit_host = 1;
            i += 2;
        } else if ((strcmp(arg, "--port") == 0 || strcmp(arg, "-P") == 0) &&
                   i + 1 < argc) {
            uint32_t port = 0u;
            if (!parse_u32(argv[i + 1], 1u, 65535u, &port)) {
                fprintf(stderr, "cadb: invalid port: %s\n", argv[i + 1]);
                return CLI_EXIT_USAGE;
            }
            options.port = (uint16_t)port;
            options.explicit_port = 1;
            i += 2;
        } else if (strcmp(arg, "-s") == 0 && i + 1 < argc) {
            if (!parse_endpoint(argv[i + 1], &options)) {
                fprintf(stderr, "cadb: invalid endpoint: %s\n", argv[i + 1]);
                return CLI_EXIT_USAGE;
            }
            options.explicit_host = 1;
            options.explicit_port = 1;
            i += 2;
        } else if (strcmp(arg, "--timeout") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[i + 1], 100u, 3600000u, &options.timeout_ms)) {
                fprintf(stderr, "cadb: invalid timeout: %s\n", argv[i + 1]);
                return CLI_EXIT_USAGE;
            }
            i += 2;
        } else if (strcmp(arg, "--key") == 0 && i + 1 < argc) {
            options.key_path = argv[i + 1];
            i += 2;
        } else if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "cadb: unknown global option: %s\n", arg);
            print_usage(stderr);
            return CLI_EXIT_USAGE;
        } else {
            break;
        }
    }

    if (i >= argc) {
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
    {
        const char *command = argv[i];
        int first = i + 1;
        int needs_device =
            strcmp(command, "shell") == 0 || strcmp(command, "exec") == 0 ||
            strcmp(command, "push") == 0 || strcmp(command, "pull") == 0 ||
            strcmp(command, "stat") == 0 || strcmp(command, "list") == 0 ||
            strcmp(command, "ls") == 0 || strcmp(command, "install") == 0 ||
            strcmp(command, "forward") == 0;

        if (needs_device) {
            int resolved = cli_resolve_device(&options);
            if (resolved != CLI_EXIT_OK) {
                return resolved;
            }
            options.register_device = 1;
        }
        if (strcmp(command, "connect") == 0) {
            return cmd_connect(&options, argc, argv, first);
        }
        if (strcmp(command, "disconnect") == 0) {
            return cmd_disconnect(&options, argc, argv, first);
        }
        if (strcmp(command, "pair") == 0) {
            return cmd_pair(&options, argc, argv, first);
        }
        if (strcmp(command, "devices") == 0) {
            return cmd_devices(&options, argc, argv, first);
        }
        if (strcmp(command, "shell") == 0) {
            return cmd_shell(&options, argc, argv, first);
        }
        if (strcmp(command, "exec") == 0) {
            return cmd_exec(&options, argc, argv, first);
        }
        if (strcmp(command, "push") == 0) {
            return cmd_push_pull(&options, argc, argv, first, 1);
        }
        if (strcmp(command, "pull") == 0) {
            return cmd_push_pull(&options, argc, argv, first, 0);
        }
        if (strcmp(command, "stat") == 0) {
            return cmd_stat(&options, argc, argv, first);
        }
        if (strcmp(command, "list") == 0 || strcmp(command, "ls") == 0) {
            return cmd_list(&options, argc, argv, first);
        }
        if (strcmp(command, "install") == 0) {
            return cmd_install(&options, argc, argv, first);
        }
        if (strcmp(command, "forward") == 0) {
            return cmd_forward(&options, argc, argv, first);
        }
        fprintf(stderr, "cadb: unknown command: %s\n", command);
        print_usage(stderr);
        return CLI_EXIT_USAGE;
    }
}

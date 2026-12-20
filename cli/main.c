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

#include "cadb/cadb.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET cli_sock_t;
#define CLI_SOCK_INVALID INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int cli_sock_t;
#define CLI_SOCK_INVALID (-1)
#endif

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
    const char *key_path; /* explicit --key, or NULL */
} cli_options_t;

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
        return cli_error(err, "create cancellation token");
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
        return cli_error(err, "create transport");
    }
    memcpy(endpoint.host, options->host, strlen(options->host) + 1u);
    endpoint.port = options->port;
    err = cadb_net_connect(session->net, &endpoint, options->timeout_ms,
                           session->cancel, &session->socket_handle);
    if (err != CADB_OK) {
        fprintf(stderr, "cadb: cannot connect to %s:%u\n", options->host,
                (unsigned int)options->port);
        cli_session_close(session);
        return cli_error(err, "connect");
    }
    config.net = session->net;
    config.socket_handle = session->socket_handle;
    config.timeout_ms = options->timeout_ms;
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
        return cli_error(err, "ADB handshake");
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

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static void print_usage(FILE *out)
{
    fprintf(out,
            "cadb %s -- ADB over TCP, without the host adb server\n"
            "\n"
            "Usage: cadb [global options] <command> [arguments]\n"
            "\n"
            "Global options (before the command):\n"
            "  -H, --host <host>     device host (default 127.0.0.1, "
            "$CADB_HOST)\n"
            "  -P, --port <port>     device port (default %u, $CADB_PORT)\n"
            "  -s <host[:port]>      device endpoint, adb-style\n"
            "      --timeout <ms>    per-operation timeout (default %u)\n"
            "      --key <path>      RSA AUTH key (default $CADB_KEY or\n"
            "                        ~/.android/adbkey when present)\n"
            "\n"
            "Commands:\n"
            "  connect [host[:port]]     verify the ADB handshake\n"
            "  pair [host[:port]] [code] wireless pairing (not yet "
            "supported)\n"
            "  devices [--subnet <a.b.c>] list reachable devices\n"
            "  shell [command...]        run a shell v2 command, or an\n"
            "                            interactive line shell without one\n"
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
    if (argc - first == 1 && !parse_endpoint(argv[first], &target)) {
        fprintf(stderr, "cadb: invalid endpoint: %s\n", argv[first]);
        return CLI_EXIT_USAGE;
    }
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

static cadb_err_t device_found(void *context, const cadb_device_info_t *device)
{
    unsigned *count = (unsigned *)context;
    printf("%s:%u\tdevice\n", device->endpoint.host,
           (unsigned int)device->endpoint.port);
    fflush(stdout);
    (*count)++;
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
    if (subnet == NULL) {
        /* No scan range: report the configured endpoint only. */
        cli_session_t session;
        int result = cli_session_open(options, &session);
        if (result != CLI_EXIT_OK) {
            printf("%s:%u\toffline\n", options->host,
                   (unsigned int)options->port);
            return result;
        }
        printf("%s:%u\tdevice\t%s\n", options->host,
               (unsigned int)options->port,
               cadb_get_peer_banner(session.adb));
        cli_session_close(&session);
        return CLI_EXIT_OK;
    }
    {
        cadb_net_config_t net_config = {0};
        cadb_net_t *net = NULL;
        cadb_discovery_options_t discovery = {0};
        cadb_cancel_t *cancel = NULL;
        unsigned count = 0u;
        cadb_err_t err;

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
        err = cadb_discover_ipv4_range(net, &discovery,
                                       device_found,
                                       &count, cancel);
        g_cancel = NULL;
        cadb_cancel_destroy(cancel);
        cadb_net_destroy(net);
        if (err != CADB_OK) {
            return cli_error(err, "discovery scan");
        }
        fprintf(stderr, "%u device(s) with port %u open on %s.0/24\n", count,
                (unsigned int)options->port, subnet);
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

static int cmd_shell(const cli_options_t *options, int argc, char **argv,
                     int first)
{
    cli_session_t session;
    int result = cli_session_open(options, &session);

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
        /* Interactive line shell: one shell v2 command per line. This is
         * not a PTY; use `shell <command>` for scripting. */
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
    }
    env_port = getenv("CADB_PORT");
    if (env_port != NULL && *env_port != '\0') {
        uint32_t port = 0u;
        if (parse_u32(env_port, 1u, 65535u, &port)) {
            options.port = (uint16_t)port;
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
            i += 2;
        } else if ((strcmp(arg, "--port") == 0 || strcmp(arg, "-P") == 0) &&
                   i + 1 < argc) {
            uint32_t port = 0u;
            if (!parse_u32(argv[i + 1], 1u, 65535u, &port)) {
                fprintf(stderr, "cadb: invalid port: %s\n", argv[i + 1]);
                return CLI_EXIT_USAGE;
            }
            options.port = (uint16_t)port;
            i += 2;
        } else if (strcmp(arg, "-s") == 0 && i + 1 < argc) {
            if (!parse_endpoint(argv[i + 1], &options)) {
                fprintf(stderr, "cadb: invalid endpoint: %s\n", argv[i + 1]);
                return CLI_EXIT_USAGE;
            }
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
        if (strcmp(command, "connect") == 0) {
            return cmd_connect(&options, argc, argv, first);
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

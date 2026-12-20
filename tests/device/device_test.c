/* SPDX-License-Identifier: MIT */
/*
 * cadb-device-test: real-device test suite for libcadb.
 *
 * Connects to a real Android TV / device running adbd over TCP and
 * exercises the public API end to end: connect, shell v2, exec,
 * SYNC push/pull/stat/list/remove, APK install, TCP forwarding,
 * concurrent streams, tar transfer, resumable transfer, and the
 * pairing protocol layer (codec + optional live-port probe).
 *
 * This suite is intentionally NOT part of CTest/CI: it needs real
 * hardware. Build it explicitly and run it before a release:
 *
 *   cmake -S . -B build -DCADB_BUILD_DEVICE_TESTS=ON \
 *         -DCADB_BUILD_PAIRING=ON
 *   cmake --build build --target cadb-device-test
 *   ./build/tests/device/cadb-device-test 192.168.1.50
 *
 * See docs/device-testing.md for the release checklist.
 *
 * RSA AUTH signing uses OpenSSL when available at build time
 * (CADB_DEVICE_HAVE_OPENSSL), same approach as the cadb CLI:
 * --key / $CADB_KEY / ~/.android/adbkey. Without a key the suite
 * still works against devices that do not require AUTH.
 *
 * Exit codes: 0 = all run cases passed (skips allowed),
 *             1 = at least one case failed, 2 = usage/connect error.
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1 /* mkdtemp declaration under strict POSIX */
#endif
#endif

#include "cadb/cadb.h"
#ifdef CADB_DEVICE_HAVE_PAIRING
#include "cadb/pairing.h"
#endif

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <direct.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#define dt_mkdir(path) _mkdir(path)
#define dt_unlink(path) remove(path)
#define dt_rmdir(path) _rmdir(path)
#else
#include <dirent.h>
#include <pthread.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#define dt_mkdir(path) mkdir(path, 0755)
#define dt_unlink(path) unlink(path)
#define dt_rmdir(path) rmdir(path)
#endif

/*
 * Minimal thread abstraction. C11 <threads.h> is not available with
 * Apple clang on macOS, so use pthread on POSIX and Win32 threads on
 * Windows instead.
 */
typedef int (*dt_thread_fn_t)(void *arg);
typedef struct dt_thread_start {
    dt_thread_fn_t fn;
    void *arg;
} dt_thread_start_t;

#if defined(_WIN32)
typedef HANDLE dt_thread_t;

static DWORD WINAPI dt_thread_trampoline(LPVOID param)
{
    dt_thread_start_t *start = (dt_thread_start_t *)param;
    dt_thread_fn_t fn = start->fn;
    void *arg = start->arg;
    free(start);
    (void)fn(arg);
    return 0;
}

static int dt_thread_create(dt_thread_t *thread, dt_thread_fn_t fn, void *arg)
{
    dt_thread_start_t *start =
        (dt_thread_start_t *)malloc(sizeof(*start));
    if (start == NULL) {
        return -1;
    }
    start->fn = fn;
    start->arg = arg;
    *thread = CreateThread(NULL, 0, dt_thread_trampoline, start, 0, NULL);
    if (*thread == NULL) {
        free(start);
        return -1;
    }
    return 0;
}

static void dt_thread_join(dt_thread_t thread)
{
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
}
#else
typedef pthread_t dt_thread_t;

static void *dt_thread_trampoline(void *param)
{
    dt_thread_start_t *start = (dt_thread_start_t *)param;
    dt_thread_fn_t fn = start->fn;
    void *arg = start->arg;
    free(start);
    (void)fn(arg);
    return NULL;
}

static int dt_thread_create(dt_thread_t *thread, dt_thread_fn_t fn, void *arg)
{
    dt_thread_start_t *start =
        (dt_thread_start_t *)malloc(sizeof(*start));
    if (start == NULL) {
        return -1;
    }
    start->fn = fn;
    start->arg = arg;
    if (pthread_create(thread, NULL, dt_thread_trampoline, start) != 0) {
        free(start);
        return -1;
    }
    return 0;
}

static void dt_thread_join(dt_thread_t thread)
{
    pthread_join(thread, NULL);
}
#endif

#ifdef CADB_DEVICE_HAVE_OPENSSL
#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#endif

#define DT_REMOTE_DIR "/data/local/tmp/cadb-device-test"
#define DT_AUTH_TIMEOUT_MS 60000u
#define DT_BIG_FILE_SIZE (600u * 1024u)
#define DT_PART_SIZE (200u * 1024u)

typedef struct dt_options {
    char host[256];
    uint16_t port;
    uint32_t timeout_ms;
    const char *key_path;
    const char *apk_path;
    const char *package_name;
    const char *pairing_code;
    uint16_t pairing_port;
    const char *only; /* comma-separated case names, or NULL */
    int keep;         /* keep remote/local artifacts */
} dt_options_t;

typedef struct dt_session {
    cadb_net_t *net;
    cadb_t *adb;
    cadb_socket_t handle;
    cadb_cancel_t *cancel;
#ifdef CADB_DEVICE_HAVE_OPENSSL
    EVP_PKEY *key;
#endif
} dt_session_t;

typedef struct dt_ctx {
    dt_options_t opts;
    dt_session_t session;
    cadb_sync_t *sync;
    cadb_task_runner_t *runner;
    char local_dir[512];
    int passed;
    int failed;
    int skipped;
    char detail[512]; /* per-case detail line set by the case */
} dt_ctx_t;

typedef enum dt_result { DT_PASS, DT_FAIL, DT_SKIP } dt_result_t;
typedef dt_result_t (*dt_case_fn)(dt_ctx_t *ctx);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void dt_detail(dt_ctx_t *ctx, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ctx->detail, sizeof(ctx->detail), fmt, ap);
    va_end(ap);
}

static int dt_join(char *out, size_t capacity, const char *dir,
                   const char *name)
{
    size_t dir_len = strlen(dir);
    size_t name_len = strlen(name);
    if (dir_len + 1 + name_len + 1 > capacity) {
        return 0;
    }
    memcpy(out, dir, dir_len);
    out[dir_len] = '/';
    memcpy(out + dir_len + 1, name, name_len + 1);
    return 1;
}

/* Deterministic pseudo-random content so byte compares are meaningful. */
static int dt_write_pattern_file(const char *path, size_t size,
                                 uint32_t seed)
{
    FILE *fp = fopen(path, "wb");
    uint8_t buf[8192];
    size_t done = 0;
    uint32_t state = seed != 0 ? seed : 1u;
    if (fp == NULL) {
        return 0;
    }
    while (done < size) {
        size_t chunk = size - done;
        size_t i;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        for (i = 0; i < chunk; ++i) {
            state = state * 1664525u + 1013904223u;
            buf[i] = (uint8_t)(state >> 24);
        }
        if (fwrite(buf, 1, chunk, fp) != chunk) {
            fclose(fp);
            return 0;
        }
        done += chunk;
    }
    return fclose(fp) == 0;
}

static int dt_write_slice(const char *src, const char *dst, size_t bytes)
{
    FILE *in = fopen(src, "rb");
    FILE *out;
    uint8_t buf[8192];
    size_t done = 0;
    if (in == NULL) {
        return 0;
    }
    out = fopen(dst, "wb");
    if (out == NULL) {
        fclose(in);
        return 0;
    }
    while (done < bytes) {
        size_t chunk = bytes - done;
        size_t got;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        got = fread(buf, 1, chunk, in);
        if (got == 0 || fwrite(buf, 1, got, out) != got) {
            fclose(in);
            fclose(out);
            return 0;
        }
        done += got;
    }
    fclose(in);
    return fclose(out) == 0;
}

static int dt_files_equal(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb");
    FILE *fb = fopen(b, "rb");
    uint8_t ba[8192];
    uint8_t bb[8192];
    int equal = 1;
    if (fa == NULL || fb == NULL) {
        if (fa != NULL) fclose(fa);
        if (fb != NULL) fclose(fb);
        return 0;
    }
    for (;;) {
        size_t na = fread(ba, 1, sizeof(ba), fa);
        size_t nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb || (na > 0 && memcmp(ba, bb, na) != 0)) {
            equal = 0;
            break;
        }
        if (na == 0) {
            break;
        }
    }
    fclose(fa);
    fclose(fb);
    return equal;
}

#if !defined(_WIN32)
static void dt_remove_tree(const char *path)
{
    DIR *dir = opendir(path);
    struct dirent *entry;
    if (dir == NULL) {
        dt_unlink(path);
        return;
    }
    while ((entry = readdir(dir)) != NULL) {
        char child[1024];
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (dt_join(child, sizeof(child), path, entry->d_name)) {
            struct stat st;
            if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
                dt_remove_tree(child);
            } else {
                dt_unlink(child);
            }
        }
    }
    closedir(dir);
    dt_rmdir(path);
}
#else
static void dt_remove_tree(const char *path)
{
    /* Best effort on Windows: remove the directory itself; files the
     * suite created are removed by name in cleanup where practical. */
    dt_rmdir(path);
}
#endif

static cadb_err_t dt_shell(dt_ctx_t *ctx, const char *command, char *out,
                           size_t capacity, int *exit_code)
{
    cadb_shell_v2_result_t result;
    cadb_err_t err = cadb_exec_shell_v2(
        ctx->session.adb, command, (uint8_t *)out,
        capacity > 0 ? capacity - 1 : 0, NULL, 0, &result,
        ctx->session.cancel);
    if (capacity > 0) {
        out[result.stdout_length] = '\0';
    }
    if (exit_code != NULL) {
        *exit_code = result.exit_code;
    }
    return err;
}

/* ------------------------------------------------------------------ */
/* AUTH key (OpenSSL, mirrors cli/main.c)                              */
/* ------------------------------------------------------------------ */

#ifdef CADB_DEVICE_HAVE_OPENSSL
static void dt_store_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static cadb_err_t dt_sign(void *context, const uint8_t *challenge,
                          size_t challenge_length, uint8_t *signature,
                          size_t capacity, size_t *out_length)
{
    EVP_PKEY *key = (EVP_PKEY *)context;
    EVP_PKEY_CTX *signer;
    size_t sig_len = capacity;
    cadb_err_t result = CADB_ERR_AUTH;
    if (key == NULL || challenge == NULL || signature == NULL ||
        out_length == NULL || capacity < (size_t)EVP_PKEY_get_size(key)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    signer = EVP_PKEY_CTX_new(key, NULL);
    if (signer == NULL) {
        return CADB_ERR_NO_MEMORY;
    }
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

static cadb_err_t dt_public_key(void *context, uint8_t *out, size_t capacity,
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
    static const char comment[] = " user@cadb-device-test";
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
    dt_store_le32(encoded, 64u);
    low = (uint32_t)BN_get_word(modulus);
    for (i = 0u; i < 5u; ++i) {
        n0inv *= 2u - low * n0inv;
    }
    dt_store_le32(encoded + 4, 0u - n0inv);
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

static int dt_load_key(const dt_options_t *opts, EVP_PKEY **out_key)
{
    const char *key_path = opts->key_path;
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
            snprintf(default_key, sizeof(default_key),
                     "%s/.android/adbkey", home) >= (int)sizeof(default_key)) {
            return 1;
        }
        key_path = default_key;
    }
    fp = fopen(key_path, "r");
    if (fp == NULL) {
        if (explicit_path) {
            fprintf(stderr, "cadb-device-test: cannot open key: %s\n",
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
                "cadb-device-test: key must be a 2048-bit RSA PEM: %s\n",
                key_path);
        EVP_PKEY_free(pkey);
        return explicit_path ? 0 : 1;
    }
    *out_key = pkey;
    return 1;
}
#endif /* CADB_DEVICE_HAVE_OPENSSL */

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

static void dt_session_close(dt_session_t *session)
{
    cadb_destroy(session->adb);
    session->adb = NULL;
    if (session->net != NULL && session->handle != CADB_INVALID_SOCKET) {
        cadb_net_close(session->net, session->handle);
        session->handle = CADB_INVALID_SOCKET;
    }
    cadb_net_destroy(session->net);
    session->net = NULL;
#ifdef CADB_DEVICE_HAVE_OPENSSL
    EVP_PKEY_free(session->key);
    session->key = NULL;
#endif
    cadb_cancel_destroy(session->cancel);
    session->cancel = NULL;
}

static cadb_err_t dt_session_open(const dt_options_t *opts,
                                  dt_session_t *session)
{
    cadb_net_config_t net_config = {0};
    cadb_endpoint_t endpoint = {0};
    cadb_config_t config = {0};
    cadb_err_t err;

    memset(session, 0, sizeof(*session));
    session->handle = CADB_INVALID_SOCKET;
    err = cadb_cancel_create(&session->cancel);
    if (err != CADB_OK) {
        return err;
    }
#ifdef CADB_DEVICE_HAVE_OPENSSL
    if (!dt_load_key(opts, &session->key)) {
        dt_session_close(session);
        return CADB_ERR_AUTH;
    }
#endif
    net_config.default_timeout_ms = opts->timeout_ms;
    err = cadb_net_create(&net_config, &session->net);
    if (err != CADB_OK) {
        dt_session_close(session);
        return err;
    }
    memcpy(endpoint.host, opts->host, strlen(opts->host) + 1u);
    endpoint.port = opts->port;
    err = cadb_net_connect(session->net, &endpoint, opts->timeout_ms,
                           session->cancel, &session->handle);
    if (err != CADB_OK) {
        dt_session_close(session);
        return err;
    }
    config.net = session->net;
    config.socket_handle = session->handle;
    config.timeout_ms = opts->timeout_ms;
    config.auth_timeout_ms = DT_AUTH_TIMEOUT_MS;
#ifdef CADB_DEVICE_HAVE_OPENSSL
    if (session->key != NULL) {
        config.auth.context = session->key;
        config.auth.sign = dt_sign;
        config.auth.get_public_key = dt_public_key;
    }
#endif
    err = cadb_create(&config, &session->adb);
    if (err == CADB_OK) {
        err = cadb_connect(session->adb, session->cancel);
    }
    if (err != CADB_OK) {
        dt_session_close(session);
    }
    return err;
}

/* ------------------------------------------------------------------ */
/* Cases                                                               */
/* ------------------------------------------------------------------ */

static dt_result_t case_connect(dt_ctx_t *ctx)
{
    cadb_device_info_t info;
    cadb_err_t err;
    if (!cadb_is_connected(ctx->session.adb)) {
        dt_detail(ctx, "session not connected");
        return DT_FAIL;
    }
    err = cadb_task_query_device(ctx->runner, ctx->session.cancel, &info);
    if (err != CADB_OK) {
        dt_detail(ctx, "query_device: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    dt_detail(ctx, "banner=%s max_payload=%u model=%s android=%s api=%s",
              cadb_get_peer_banner(ctx->session.adb),
              (unsigned)cadb_get_max_payload(ctx->session.adb), info.model,
              info.android_version, info.api_level);
    return DT_PASS;
}

static dt_result_t case_shell(dt_ctx_t *ctx)
{
    char out[256];
    char err_out[256];
    cadb_shell_v2_result_t result;
    cadb_err_t err = cadb_exec_shell_v2(
        ctx->session.adb, "echo cadb-device-ok; echo to-stderr >&2; exit 3",
        (uint8_t *)out, sizeof(out) - 1, (uint8_t *)err_out,
        sizeof(err_out) - 1, &result, ctx->session.cancel);
    if (err != CADB_OK) {
        dt_detail(ctx, "shell v2: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    out[result.stdout_length] = '\0';
    err_out[result.stderr_length] = '\0';
    if (strstr(out, "cadb-device-ok") == NULL ||
        strstr(err_out, "to-stderr") == NULL || result.exit_code != 3) {
        dt_detail(ctx, "stdout='%s' stderr='%s' exit=%d", out, err_out,
                  result.exit_code);
        return DT_FAIL;
    }
    dt_detail(ctx, "stdout/stderr separated, exit code 3 propagated");
    return DT_PASS;
}

static dt_result_t case_exec(dt_ctx_t *ctx)
{
    uint8_t buf[256];
    size_t length = 0;
    cadb_err_t err = cadb_exec(ctx->session.adb, "shell:echo cadb-exec-ok",
                               buf, sizeof(buf) - 1, &length,
                               ctx->session.cancel);
    if (err != CADB_OK) {
        dt_detail(ctx, "exec: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    buf[length] = '\0';
    if (strstr((const char *)buf, "cadb-exec-ok") == NULL) {
        dt_detail(ctx, "unexpected output '%s'", (const char *)buf);
        return DT_FAIL;
    }
    dt_detail(ctx, "shell: service returned %u bytes", (unsigned)length);
    return DT_PASS;
}

static dt_result_t case_sync(dt_ctx_t *ctx)
{
    char local[640], back[640], remote[640];
    cadb_sync_stat_t stat;
    cadb_sync_entry_t entries[64];
    size_t count = 0;
    size_t i;
    int found = 0;
    cadb_err_t err;

    dt_join(local, sizeof(local), ctx->local_dir, "sync.bin");
    dt_join(back, sizeof(back), ctx->local_dir, "sync-back.bin");
    snprintf(remote, sizeof(remote), "%s/sync.bin", DT_REMOTE_DIR);
    if (!dt_write_pattern_file(local, DT_BIG_FILE_SIZE, 42u)) {
        dt_detail(ctx, "cannot create local file");
        return DT_FAIL;
    }
    err = cadb_sync_push_file(ctx->sync, local, remote, 0644u,
                              ctx->session.cancel);
    if (err != CADB_OK) {
        dt_detail(ctx, "push: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    err = cadb_sync_stat(ctx->sync, remote, &stat, ctx->session.cancel);
    if (err != CADB_OK || !stat.exists || stat.size != DT_BIG_FILE_SIZE) {
        dt_detail(ctx, "stat: %s exists=%d size=%llu", cadb_err_str(err),
                  (int)stat.exists, (unsigned long long)stat.size);
        return DT_FAIL;
    }
    err = cadb_sync_list(ctx->sync, DT_REMOTE_DIR, entries, 64, &count, NULL,
                         ctx->session.cancel);
    if (err != CADB_OK) {
        dt_detail(ctx, "list: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    for (i = 0; i < count; ++i) {
        if (strcmp(entries[i].name, "sync.bin") == 0) {
            found = 1;
        }
    }
    if (!found) {
        dt_detail(ctx, "list: sync.bin not in %u entries", (unsigned)count);
        return DT_FAIL;
    }
    err = cadb_sync_pull_file(ctx->sync, remote, back, ctx->session.cancel);
    if (err != CADB_OK || !dt_files_equal(local, back)) {
        dt_detail(ctx, "pull/compare: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    err = cadb_sync_remove_remote(ctx->sync, remote, ctx->session.cancel);
    if (err != CADB_OK) {
        dt_detail(ctx, "remove: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    err = cadb_sync_stat(ctx->sync, remote, &stat, ctx->session.cancel);
    if (err != CADB_OK || stat.exists) {
        dt_detail(ctx, "stat after remove still exists");
        return DT_FAIL;
    }
    dt_detail(ctx, "push/stat/list/pull/remove round trip, %u bytes identical",
              (unsigned)DT_BIG_FILE_SIZE);
    return DT_PASS;
}

static dt_result_t case_install(dt_ctx_t *ctx)
{
    cadb_install_apk_request_t request = {0};
    cadb_task_info_t task;
    char output[1024];
    size_t output_length = 0;
    cadb_err_t err;
    if (ctx->opts.apk_path == NULL) {
        dt_detail(ctx, "no --apk given");
        return DT_SKIP;
    }
    request.local_apk_path = ctx->opts.apk_path;
    request.remote_temp_path = DT_REMOTE_DIR "/install.apk";
    request.package_name = ctx->opts.package_name;
    request.install_output = output;
    request.install_output_capacity = sizeof(output);
    request.install_output_length = &output_length;
    err = cadb_task_install_apk(ctx->runner, &request, ctx->session.cancel,
                                &task);
    if (err != CADB_OK) {
        dt_detail(ctx, "install: %s output=%s", cadb_err_str(err), output);
        return DT_FAIL;
    }
    if (ctx->opts.package_name != NULL) {
        char command[512];
        char out[512];
        int exit_code = -1;
        snprintf(command, sizeof(command), "pm path %s",
                 ctx->opts.package_name);
        if (dt_shell(ctx, command, out, sizeof(out), &exit_code) != CADB_OK ||
            strstr(out, "package:") == NULL) {
            dt_detail(ctx, "installed but pm path empty: %s", out);
            return DT_FAIL;
        }
        snprintf(command, sizeof(command), "pm uninstall %s",
                 ctx->opts.package_name);
        (void)dt_shell(ctx, command, out, sizeof(out), &exit_code);
        dt_detail(ctx, "installed, verified via pm path, uninstalled");
    } else {
        dt_detail(ctx, "installed (no --package: not verified/uninstalled)");
    }
    return DT_PASS;
}

typedef struct dt_concurrent_arg {
    dt_ctx_t *ctx;
    int index;
    int ok;
} dt_concurrent_arg_t;

static int dt_concurrent_worker(void *arg)
{
    dt_concurrent_arg_t *worker = (dt_concurrent_arg_t *)arg;
    char command[128];
    char token[32];
    char out[128];
    cadb_shell_v2_result_t result;
    cadb_err_t err;
    snprintf(token, sizeof(token), "token-%d", worker->index);
    snprintf(command, sizeof(command), "echo %s; sleep 1; echo %s", token,
             token);
    err = cadb_exec_shell_v2(worker->ctx->session.adb, command,
                             (uint8_t *)out, sizeof(out) - 1, NULL, 0,
                             &result, worker->ctx->session.cancel);
    out[result.stdout_length] = '\0';
    worker->ok = err == CADB_OK && result.exit_code == 0 &&
                 strstr(out, token) != NULL;
    return 0;
}

static dt_result_t case_concurrent(dt_ctx_t *ctx)
{
    enum { WORKERS = 4 };
    dt_thread_t threads[WORKERS];
    dt_concurrent_arg_t args[WORKERS];
    int i;
    int ok = 0;
    for (i = 0; i < WORKERS; ++i) {
        args[i].ctx = ctx;
        args[i].index = i;
        args[i].ok = 0;
        if (dt_thread_create(&threads[i], dt_concurrent_worker,
                             &args[i]) != 0) {
            int j;
            dt_detail(ctx, "thread create failed");
            for (j = 0; j < i; ++j) {
                dt_thread_join(threads[j]);
            }
            return DT_FAIL;
        }
    }
    for (i = 0; i < WORKERS; ++i) {
        dt_thread_join(threads[i]);
        ok += args[i].ok;
    }
    if (ok != WORKERS) {
        dt_detail(ctx, "only %d/%d concurrent shell streams ok", ok, WORKERS);
        return DT_FAIL;
    }
    dt_detail(ctx, "%d concurrent shell v2 streams on one session", WORKERS);
    return DT_PASS;
}

static dt_result_t case_tar(dt_ctx_t *ctx)
{
    char tree[640], sub[640], a[640], b[640], empty[640];
    char back[640], back_a[640], back_b[640];
    char remote[640];
    char probe[128];
    int exit_code = -1;
    cadb_transfer_options_t options = {0};
    cadb_transfer_result_t result;
    cadb_err_t err;

    dt_join(tree, sizeof(tree), ctx->local_dir, "tar-tree");
    dt_join(sub, sizeof(sub), tree, "sub");
    dt_join(a, sizeof(a), tree, "a.txt");
    dt_join(b, sizeof(b), sub, "b.bin");
    dt_join(empty, sizeof(empty), tree, "empty");
    dt_join(back, sizeof(back), ctx->local_dir, "tar-back");
    dt_join(back_a, sizeof(back_a), back, "a.txt");
    dt_join(back_b, sizeof(back_b), back, "sub/b.bin");
    snprintf(remote, sizeof(remote), "%s/tar-tree", DT_REMOTE_DIR);
    dt_mkdir(tree);
    dt_mkdir(sub);
    if (!dt_write_pattern_file(a, 1234, 7u) ||
        !dt_write_pattern_file(b, 200u * 1024u, 8u) ||
        !dt_write_pattern_file(empty, 0, 9u)) {
        dt_detail(ctx, "cannot create local tree");
        return DT_FAIL;
    }
    (void)dt_shell(ctx, "command -v tar", probe, sizeof(probe), &exit_code);
    options.method = CADB_TRANSFER_AUTO;
    err = cadb_transfer_push(ctx->session.adb, tree, remote, &options,
                             ctx->session.cancel, &result);
    if (err != CADB_OK) {
        dt_detail(ctx, "transfer push: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    {
        cadb_transfer_result_t pull_result;
        err = cadb_transfer_pull(ctx->session.adb, remote, back, &options,
                                 ctx->session.cancel, &pull_result);
        if (err != CADB_OK || !dt_files_equal(a, back_a) ||
            !dt_files_equal(b, back_b)) {
            dt_detail(ctx, "transfer pull/compare: %s", cadb_err_str(err));
            return DT_FAIL;
        }
    }
    dt_detail(ctx, "tree round trip identical; device tar %s, method=%d "
                   "fell_back=%d files=%u",
              exit_code == 0 ? "present" : "absent",
              (int)result.method_used, (int)result.fell_back,
              (unsigned)result.files_transferred);
    return DT_PASS;
}

static dt_result_t case_resume(dt_ctx_t *ctx)
{
    char local[640], part[640], back[640], back_part[768];
    char remote[640], remote_part[768];
    cadb_transfer_options_t options = {0};
    cadb_transfer_result_t result;
    cadb_err_t err;

    dt_join(local, sizeof(local), ctx->local_dir, "resume.bin");
    dt_join(part, sizeof(part), ctx->local_dir, "resume-part.bin");
    dt_join(back, sizeof(back), ctx->local_dir, "resume-back.bin");
    snprintf(back_part, sizeof(back_part), "%s.cadb-part", back);
    snprintf(remote, sizeof(remote), "%s/resume.bin", DT_REMOTE_DIR);
    snprintf(remote_part, sizeof(remote_part), "%s.cadb-part", remote);
    if (!dt_write_pattern_file(local, DT_BIG_FILE_SIZE, 99u) ||
        !dt_write_slice(local, part, DT_PART_SIZE)) {
        dt_detail(ctx, "cannot create local files");
        return DT_FAIL;
    }
    /* Seed a partial staging file on the device, then resume. */
    err = cadb_sync_push_file(ctx->sync, part, remote_part, 0644u,
                              ctx->session.cancel);
    if (err != CADB_OK) {
        dt_detail(ctx, "seed staging: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    options.method = CADB_TRANSFER_AUTO;
    options.flags = CADB_TRANSFER_FLAG_RESUME;
    err = cadb_transfer_push(ctx->session.adb, local, remote, &options,
                             ctx->session.cancel, &result);
    if (err != CADB_OK) {
        dt_detail(ctx, "resume push: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    if (result.resumed_bytes == 0) {
        dt_detail(ctx, "resume push did not resume (fell_back=%d)",
                  (int)result.fell_back);
        return DT_FAIL;
    }
    /* Seed a partial local staging file, then resume the pull. */
    if (!dt_write_slice(local, back_part, DT_PART_SIZE)) {
        dt_detail(ctx, "cannot seed local staging");
        return DT_FAIL;
    }
    err = cadb_transfer_pull(ctx->session.adb, remote, back, &options,
                             ctx->session.cancel, &result);
    if (err != CADB_OK || !dt_files_equal(local, back)) {
        dt_detail(ctx, "resume pull/compare: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    if (result.resumed_bytes == 0) {
        dt_detail(ctx, "resume pull did not resume (fell_back=%d)",
                  (int)result.fell_back);
        return DT_FAIL;
    }
    dt_detail(ctx, "push+pull resumed from %u-byte staging, content identical",
              (unsigned)DT_PART_SIZE);
    return DT_PASS;
}

static dt_result_t case_pairing(dt_ctx_t *ctx)
{
#ifdef CADB_DEVICE_HAVE_PAIRING
    uint8_t header[CADB_PAIRING_HEADER_SIZE];
    cadb_pairing_message_type_t type;
    uint32_t length = 0;
    if (cadb_pairing_encode_header(CADB_PAIRING_MESSAGE_SPAKE2, 32, header) !=
            CADB_OK ||
        cadb_pairing_decode_header(header, &type, &length) != CADB_OK ||
        type != CADB_PAIRING_MESSAGE_SPAKE2 || length != 32 ||
        strcmp(cadb_pairing_service_type(CADB_PAIRING_SERVICE_PAIRING),
               "_adb-tls-pairing._tcp") != 0) {
        dt_detail(ctx, "pairing codec round trip failed");
        return DT_FAIL;
    }
    if (ctx->opts.pairing_code == NULL || ctx->opts.pairing_port == 0) {
        dt_detail(ctx, "codec ok; live pairing skipped (needs "
                       "--pairing-code/--pairing-port from the TV "
                       "wireless-debugging screen, plus a host "
                       "TLS/SPAKE2 backend which cadb does not bundle)");
        return DT_SKIP;
    }
    {
        /* Probe that the pairing endpoint accepts TCP. Completing the
         * SPAKE2 exchange needs a host backend; see docs/pairing.md. */
        cadb_endpoint_t endpoint = {0};
        cadb_socket_t handle = CADB_INVALID_SOCKET;
        cadb_err_t err;
        memcpy(endpoint.host, ctx->opts.host, strlen(ctx->opts.host) + 1u);
        endpoint.port = ctx->opts.pairing_port;
        err = cadb_net_connect(ctx->session.net, &endpoint,
                               ctx->opts.timeout_ms, ctx->session.cancel,
                               &handle);
        if (err != CADB_OK) {
            dt_detail(ctx, "pairing port %u unreachable: %s",
                      (unsigned)ctx->opts.pairing_port, cadb_err_str(err));
            return DT_FAIL;
        }
        cadb_net_close(ctx->session.net, handle);
        dt_detail(ctx, "codec ok; pairing port %u accepts TCP; full SPAKE2 "
                       "exchange needs a host backend (docs/pairing.md)",
                  (unsigned)ctx->opts.pairing_port);
        return DT_SKIP;
    }
#else
    (void)ctx;
    dt_detail(ctx, "built without CADB_BUILD_PAIRING");
    return DT_SKIP;
#endif
}

#if !defined(_WIN32)
typedef struct dt_forward_arg {
    dt_session_t *session;
    uint16_t device_port;
    int local_fd;
    cadb_err_t err;
    cadb_tcp_forward_result_t result;
} dt_forward_arg_t;

static int dt_forward_worker(void *arg)
{
    dt_forward_arg_t *forward = (dt_forward_arg_t *)arg;
    cadb_tcp_forward_config_t config = {0};
    config.adb = forward->session->adb;
    config.device_port = forward->device_port;
    forward->err = cadb_tcp_forward(
        &config, forward->session->net, (cadb_socket_t)forward->local_fd,
        forward->session->cancel, &forward->result);
    return 0;
}
#endif

static dt_result_t case_forward(dt_ctx_t *ctx)
{
#if defined(_WIN32)
    (void)ctx;
    dt_detail(ctx, "socketpair-based forward probe is POSIX-only");
    return DT_SKIP;
#else
    /* Forward a local socketpair to the device adbd port and speak one
     * raw CNXN packet through the bridge: a CNXN reply (or an AUTH
     * challenge from a device that requires RSA auth, e.g. Sony
     * BRAVIA) proves bytes flowed in both directions through
     * cadb_tcp_forward. A fresh
     * session is used because cancelling a forward leaves the session
     * state unspecified. */
    dt_session_t session;
    dt_forward_arg_t forward;
    dt_thread_t thread;
    int pair[2];
    uint8_t header[CADB_HEADER_SIZE];
    uint8_t reply[CADB_HEADER_SIZE];
    static const char banner[] = "host::cadb-device-test";
    cadb_packet_t packet = {0};
    cadb_packet_t decoded;
    size_t i;
    size_t got = 0;
    cadb_err_t err = dt_session_open(&ctx->opts, &session);

    if (err != CADB_OK) {
        dt_detail(ctx, "second session: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        dt_session_close(&session);
        dt_detail(ctx, "socketpair failed");
        return DT_FAIL;
    }
    memset(&forward, 0, sizeof(forward));
    forward.session = &session;
    forward.device_port = ctx->opts.port;
    forward.local_fd = pair[1];
    forward.err = CADB_ERR_INTERNAL;
    if (dt_thread_create(&thread, dt_forward_worker, &forward) != 0) {
        close(pair[0]);
        close(pair[1]);
        dt_session_close(&session);
        dt_detail(ctx, "thread create failed");
        return DT_FAIL;
    }
    packet.command = CADB_CMD_CNXN;
    packet.arg0 = CADB_PROTOCOL_VERSION;
    packet.arg1 = CADB_MAX_PAYLOAD;
    packet.payload = (const uint8_t *)banner;
    packet.payload_length = (uint32_t)sizeof(banner);
    for (i = 0; i < sizeof(banner); ++i) {
        packet.checksum += (uint8_t)banner[i];
    }
    err = cadb_encode_header(&packet, header);
    if (err == CADB_OK &&
        (write(pair[0], header, sizeof(header)) != (ssize_t)sizeof(header) ||
         write(pair[0], banner, sizeof(banner)) != (ssize_t)sizeof(banner))) {
        err = CADB_ERR_IO;
    }
    while (err == CADB_OK && got < sizeof(reply)) {
        struct pollfd pfd;
        ssize_t n;
        pfd.fd = pair[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 10000) <= 0) {
            err = CADB_ERR_TIMEOUT;
            break;
        }
        n = read(pair[0], reply + got, sizeof(reply) - got);
        if (n <= 0) {
            err = CADB_ERR_IO;
            break;
        }
        got += (size_t)n;
    }
    close(pair[0]);
    cadb_cancel_trigger(session.cancel);
    dt_thread_join(thread);
    close(pair[1]);
    dt_session_close(&session);
    if (err != CADB_OK) {
        dt_detail(ctx, "forwarded CNXN exchange: %s", cadb_err_str(err));
        return DT_FAIL;
    }
    if (cadb_decode_header(reply, &decoded) != CADB_OK ||
        (decoded.command != CADB_CMD_CNXN &&
         decoded.command != CADB_CMD_AUTH)) {
        dt_detail(ctx, "reply is not CNXN/AUTH (command=0x%08x)",
                  (unsigned)decoded.command);
        return DT_FAIL;
    }
    dt_detail(ctx, "%s round trip through tcp forward to device port %u "
                   "(to_device=%llu to_local=%llu)",
              decoded.command == CADB_CMD_AUTH ? "AUTH" : "CNXN",
              (unsigned)ctx->opts.port,
              (unsigned long long)forward.result.bytes_to_device,
              (unsigned long long)forward.result.bytes_to_local);
    return DT_PASS;
#endif
}

/* ------------------------------------------------------------------ */
/* Runner                                                              */
/* ------------------------------------------------------------------ */

static int dt_case_selected(const dt_ctx_t *ctx, const char *name)
{
    const char *cursor;
    size_t name_length;
    if (ctx->opts.only == NULL) {
        return 1;
    }
    name_length = strlen(name);
    cursor = ctx->opts.only;
    while (*cursor != '\0') {
        const char *comma = strchr(cursor, ',');
        size_t length = comma != NULL ? (size_t)(comma - cursor)
                                      : strlen(cursor);
        if (length == name_length && memcmp(cursor, name, length) == 0) {
            return 1;
        }
        if (comma == NULL) {
            break;
        }
        cursor = comma + 1;
    }
    return 0;
}

static void dt_run_case(dt_ctx_t *ctx, const char *name, dt_case_fn fn)
{
    dt_result_t result;
    struct timespec start;
    struct timespec end;
    long elapsed_ms;
    if (!dt_case_selected(ctx, name)) {
        return;
    }
    ctx->detail[0] = '\0';
    timespec_get(&start, TIME_UTC);
    result = fn(ctx);
    timespec_get(&end, TIME_UTC);
    elapsed_ms = (long)(end.tv_sec - start.tv_sec) * 1000L +
                 (end.tv_nsec - start.tv_nsec) / 1000000L;
    printf("[%s] %-12s %6ld ms  %s\n",
           result == DT_PASS ? "PASS" : result == DT_SKIP ? "SKIP" : "FAIL",
           name, elapsed_ms, ctx->detail);
    fflush(stdout);
    if (result == DT_PASS) {
        ctx->passed++;
    } else if (result == DT_SKIP) {
        ctx->skipped++;
    } else {
        ctx->failed++;
    }
}

static void dt_usage(const char *program)
{
    printf(
        "Usage: %s <device-ip> [options]\n"
        "\n"
        "Real-device test suite for libcadb (CI only compiles it).\n"
        "Enable ADB over TCP / wireless debugging on the TV first.\n"
        "\n"
        "Options:\n"
        "  --port <n>           adbd TCP port (default 5555)\n"
        "  --timeout <ms>       per-operation timeout (default 30000)\n"
        "  --key <path>         ADB RSA private key (default "
        "$CADB_KEY or ~/.android/adbkey)\n"
        "  --apk <path>         APK for the install case (else skipped)\n"
        "  --package <name>     package to verify/uninstall after install\n"
        "  --pairing-code <n>   6-digit wireless-debugging pairing code\n"
        "  --pairing-port <n>   pairing port shown on the TV\n"
        "  --only <a,b,...>     run only these cases: connect,shell,exec,\n"
        "                       sync,install,concurrent,tar,resume,\n"
        "                       pairing,forward\n"
        "  --keep               keep remote/local test artifacts\n"
        "  --help               show this help\n",
        program);
}

static int dt_parse_u32(const char *text, uint32_t max, uint32_t *out)
{
    char *end = NULL;
    unsigned long value;
    if (text == NULL || *text == '\0') {
        return 0;
    }
    value = strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value > max) {
        return 0;
    }
    *out = (uint32_t)value;
    return 1;
}

int main(int argc, char **argv)
{
    dt_ctx_t ctx;
    cadb_sync_config_t sync_config = {0};
    cadb_task_config_t task_config = {0};
    cadb_err_t err;
    char command[256];
    char out[256];
    int i;

    memset(&ctx, 0, sizeof(ctx));
    ctx.opts.port = (uint16_t)CADB_DEFAULT_PORT;
    ctx.opts.timeout_ms = 30000u;
    ctx.session.handle = CADB_INVALID_SOCKET;

    for (i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        uint32_t value;
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            dt_usage(argv[0]);
            return 0;
        } else if (strcmp(arg, "--keep") == 0) {
            ctx.opts.keep = 1;
        } else if (strcmp(arg, "--port") == 0 && i + 1 < argc &&
                   dt_parse_u32(argv[++i], 65535u, &value) && value > 0) {
            ctx.opts.port = (uint16_t)value;
        } else if (strcmp(arg, "--timeout") == 0 && i + 1 < argc &&
                   dt_parse_u32(argv[++i], 600000u, &value) && value > 0) {
            ctx.opts.timeout_ms = value;
        } else if (strcmp(arg, "--pairing-port") == 0 && i + 1 < argc &&
                   dt_parse_u32(argv[++i], 65535u, &value) && value > 0) {
            ctx.opts.pairing_port = (uint16_t)value;
        } else if (strcmp(arg, "--key") == 0 && i + 1 < argc) {
            ctx.opts.key_path = argv[++i];
        } else if (strcmp(arg, "--apk") == 0 && i + 1 < argc) {
            ctx.opts.apk_path = argv[++i];
        } else if (strcmp(arg, "--package") == 0 && i + 1 < argc) {
            ctx.opts.package_name = argv[++i];
        } else if (strcmp(arg, "--pairing-code") == 0 && i + 1 < argc) {
            ctx.opts.pairing_code = argv[++i];
        } else if (strcmp(arg, "--only") == 0 && i + 1 < argc) {
            ctx.opts.only = argv[++i];
        } else if (arg[0] != '-' && ctx.opts.host[0] == '\0' &&
                   strlen(arg) < sizeof(ctx.opts.host)) {
            memcpy(ctx.opts.host, arg, strlen(arg) + 1u);
        } else {
            dt_usage(argv[0]);
            return 2;
        }
    }
    if (ctx.opts.host[0] == '\0') {
        dt_usage(argv[0]);
        return 2;
    }

#if defined(SIGPIPE)
    (void)signal(SIGPIPE, SIG_IGN);
#endif
    printf("cadb-device-test %s -> %s:%u\n", cadb_version_string(),
           ctx.opts.host, (unsigned)ctx.opts.port);

    err = dt_session_open(&ctx.opts, &ctx.session);
    if (err != CADB_OK) {
        fprintf(stderr, "connect failed: %s (%d)\n", cadb_err_str(err),
                (int)err);
        if (err == CADB_ERR_AUTH) {
            fprintf(stderr,
                    "The device requires ADB authorization: accept the "
                    "prompt on the TV, or provide --key.\n");
        }
        return 2;
    }
    sync_config.adb = ctx.session.adb;
    err = cadb_sync_create(&sync_config, &ctx.sync);
    if (err == CADB_OK) {
        task_config.adb = ctx.session.adb;
        task_config.sync = ctx.sync;
        err = cadb_task_runner_create(&task_config, &ctx.runner);
    }
    if (err != CADB_OK) {
        fprintf(stderr, "setup failed: %s\n", cadb_err_str(err));
        cadb_sync_destroy(ctx.sync);
        dt_session_close(&ctx.session);
        return 2;
    }

    /* Local scratch directory. */
#if defined(_WIN32)
    snprintf(ctx.local_dir, sizeof(ctx.local_dir), "cadb-device-test-tmp");
    dt_mkdir(ctx.local_dir);
#else
    {
        char tmpl[] = "/tmp/cadb-device-test-XXXXXX";
        char *made = mkdtemp(tmpl);
        if (made == NULL) {
            fprintf(stderr, "cannot create local temp directory\n");
            cadb_task_runner_destroy(ctx.runner);
            cadb_sync_destroy(ctx.sync);
            dt_session_close(&ctx.session);
            return 2;
        }
        snprintf(ctx.local_dir, sizeof(ctx.local_dir), "%s", made);
    }
#endif

    /* Clean remote scratch area from any previous run. */
    snprintf(command, sizeof(command), "rm -rf %s; mkdir -p %s",
             DT_REMOTE_DIR, DT_REMOTE_DIR);
    (void)dt_shell(&ctx, command, out, sizeof(out), NULL);

    dt_run_case(&ctx, "connect", case_connect);
    dt_run_case(&ctx, "shell", case_shell);
    dt_run_case(&ctx, "exec", case_exec);
    dt_run_case(&ctx, "sync", case_sync);
    dt_run_case(&ctx, "install", case_install);
    dt_run_case(&ctx, "concurrent", case_concurrent);
    dt_run_case(&ctx, "tar", case_tar);
    dt_run_case(&ctx, "resume", case_resume);
    dt_run_case(&ctx, "pairing", case_pairing);
    dt_run_case(&ctx, "forward", case_forward);

    if (!ctx.opts.keep) {
        snprintf(command, sizeof(command), "rm -rf %s", DT_REMOTE_DIR);
        (void)dt_shell(&ctx, command, out, sizeof(out), NULL);
        dt_remove_tree(ctx.local_dir);
    } else {
        printf("artifacts kept: remote %s, local %s\n", DT_REMOTE_DIR,
               ctx.local_dir);
    }

    printf("RESULT pass=%d fail=%d skip=%d\n", ctx.passed, ctx.failed,
           ctx.skipped);
    cadb_task_runner_destroy(ctx.runner);
    cadb_sync_destroy(ctx.sync);
    dt_session_close(&ctx.session);
    return ctx.failed > 0 ? 1 : 0;
}

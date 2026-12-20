/* SPDX-License-Identifier: MIT */
/*
 * Full-featured ADB TCP client example using cadb + OpenSSL::Crypto.
 * Reads $CADB_KEY or ~/.android/adbkey (2048-bit RSA PEM) for ADB AUTH and
 * supports shell commands, SYNC file push, APK install, and device info query.
 */
#include "cadb/cadb.h"

#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct cli_auth_ctx {
    EVP_PKEY *key;
} cli_auth_ctx_t;

static void store_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static cadb_err_t sign_challenge(void *context, const uint8_t *challenge,
                                 size_t challenge_length, uint8_t *signature,
                                 size_t capacity, size_t *out_length)
{
    cli_auth_ctx_t *auth = context;
    EVP_PKEY_CTX *signer;
    size_t sig_len = capacity;
    cadb_err_t result = CADB_ERR_AUTH;

    if (auth == NULL || auth->key == NULL || challenge == NULL ||
        signature == NULL || out_length == NULL ||
        challenge_length > UINT32_MAX ||
        capacity < (size_t)EVP_PKEY_get_size(auth->key)) {
        return CADB_ERR_INVALID_ARGUMENT;
    }

    signer = EVP_PKEY_CTX_new(auth->key, NULL);
    if (signer == NULL) {
        return CADB_ERR_NO_MEMORY;
    }

    /* ADB challenge is already a 20-byte SHA-1 digest; sign DigestInfo directly. */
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

static cadb_err_t get_public_key(void *context, uint8_t *out, size_t capacity,
                                 size_t *out_length)
{
    cli_auth_ctx_t *auth = context;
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
    uint32_t n0inv = 1;
    uint32_t low;
    cadb_err_t result = CADB_ERR_AUTH;

    if (auth == NULL || auth->key == NULL || out == NULL || out_length == NULL ||
        capacity < 700 || EVP_PKEY_get_bits(auth->key) != 2048 ||
        EVP_PKEY_get_bn_param(auth->key, OSSL_PKEY_PARAM_RSA_N, &modulus) != 1 ||
        EVP_PKEY_get_bn_param(auth->key, OSSL_PKEY_PARAM_RSA_E, &exponent) != 1) {
        goto cleanup;
    }

    if (modulus == NULL || exponent == NULL || BN_num_bytes(modulus) != 256 ||
        BN_num_bits(exponent) > 32) {
        goto cleanup;
    }

    memset(encoded, 0, sizeof(encoded));
    store_le32(encoded, 64u);
    low = (uint32_t)BN_get_word(modulus);
    for (i = 0; i < 5u; ++i) {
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
        !BN_lshift(radix, radix, 4096) ||
        !BN_mod(rr, radix, modulus, bn_ctx) ||
        BN_bn2lebinpad(rr, encoded + 264, 256) != 256 ||
        BN_bn2lebinpad(exponent, encoded + 520, 4) != 4) {
        goto cleanup;
    }

    b64_len = EVP_EncodeBlock(base64, encoded, sizeof(encoded));
    if (b64_len != 700 || (size_t)b64_len + sizeof(comment) > capacity) {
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

static cadb_err_t print_push_progress(void *context,
                                      const cadb_progress_t *progress)
{
    (void)context;
    fprintf(stderr, "\rTransferring: %llu / %llu bytes (%u%%)",
            (unsigned long long)progress->completed_bytes,
            (unsigned long long)progress->total_bytes,
            (unsigned int)progress->percent);
    if (progress->completed_bytes == progress->total_bytes) {
        fputc('\n', stderr);
    }
    return CADB_OK;
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s --key-check\n"
            "  %s <host> <port> info\n"
            "  %s <host> <port> shell <command>\n"
            "  %s <host> <port> push <local_file> <remote_path>\n"
            "  %s <host> <port> install <local_apk>\n"
            "  %s <host> <port> apps [all|system|user] [package-substring]\n"
            "  %s <host> <port> <uninstall|enable|disable> <package> [--allow-system]\n"
            "Reads $CADB_KEY or ~/.android/adbkey for ADB AUTH.\n",
            prog, prog, prog, prog, prog, prog, prog);
}

static EVP_PKEY *load_adb_key(void)
{
    const char *key_path = getenv("CADB_KEY");
    char default_key[1024];
    FILE *fp = NULL;
    EVP_PKEY *pkey = NULL;

    if (key_path == NULL || *key_path == '\0') {
        const char *home = getenv("HOME");
        if (home == NULL ||
            snprintf(default_key, sizeof(default_key), "%s/.android/adbkey",
                     home) >= (int)sizeof(default_key)) {
            fprintf(stderr, "HOME is unavailable; set CADB_KEY.\n");
            return NULL;
        }
        key_path = default_key;
    }

    fp = fopen(key_path, "r");
    if (fp == NULL) {
        fprintf(stderr, "Cannot open ADB private key: %s\n", key_path);
        return NULL;
    }

    pkey = PEM_read_PrivateKey(fp, NULL, PEM_def_callback, NULL);
    fclose(fp);
    if (pkey == NULL || EVP_PKEY_base_id(pkey) != EVP_PKEY_RSA ||
        EVP_PKEY_get_bits(pkey) != 2048) {
        fprintf(stderr,
                "ADB private key must be a readable 2048-bit RSA PEM key "
                "(encrypted keys prompt for a passphrase).\n");
        EVP_PKEY_free(pkey);
        return NULL;
    }
    return pkey;
}

int main(int argc, char **argv)
{
    bool key_check = (argc == 2 && strcmp(argv[1], "--key-check") == 0);
    const char *host = NULL;
    const char *mode = NULL;
    char *end = NULL;
    unsigned long port = 0;

    EVP_PKEY *private_key = NULL;
    cli_auth_ctx_t auth = {0};
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;
    cadb_sync_t *sync = NULL;
    cadb_task_runner_t *runner = NULL;
    cadb_socket_t sock = CADB_INVALID_SOCKET;
    cadb_err_t err = CADB_OK;
    int exit_code = 1;

    if (!key_check) {
        if (argc < 4) {
            print_usage(argv[0]);
            return 2;
        }
        host = argv[1];
        mode = argv[3];
        errno = 0;
        port = strtoul(argv[2], &end, 10);
        if (errno != 0 || end == NULL || *end != '\0' || port == 0 ||
            port > 65535 || strlen(host) >= 256) {
            print_usage(argv[0]);
            return 2;
        }
    }

    private_key = load_adb_key();
    if (private_key == NULL) {
        return 1;
    }
    auth.key = private_key;

    if (key_check) {
        uint8_t pk[1024];
        uint8_t digest[EVP_MAX_MD_SIZE];
        unsigned int digest_len = 0;
        size_t pk_len = 0;
        const char *space;
        size_t i;

        if (get_public_key(&auth, pk, sizeof(pk) - 1, &pk_len) != CADB_OK) {
            goto cleanup;
        }
        pk[pk_len] = '\0';
        space = strchr((const char *)pk, ' ');
        if (space == NULL ||
            EVP_Digest(pk, (size_t)(space - (const char *)pk), digest,
                       &digest_len, EVP_sha256(), NULL) != 1) {
            goto cleanup;
        }
        fputs("ADB public key SHA-256: ", stdout);
        for (i = 0; i < digest_len; ++i) {
            printf("%02x", digest[i]);
        }
        putchar('\n');
        exit_code = 0;
        goto cleanup;
    }

    {
        cadb_net_config_t net_cfg = {0};
        cadb_endpoint_t ep = {0};
        cadb_config_t adb_cfg = {0};

        net_cfg.default_timeout_ms = 8000;
        err = cadb_net_create(&net_cfg, &net);
        if (err != CADB_OK) {
            goto report_error;
        }

        memcpy(ep.host, host, strlen(host) + 1);
        ep.port = (uint16_t)port;
        err = cadb_net_connect(net, &ep, 8000, NULL, &sock);
        if (err != CADB_OK) {
            goto report_error;
        }

        adb_cfg.net = net;
        adb_cfg.socket_handle = sock;
        adb_cfg.timeout_ms = 8000;
        adb_cfg.auth_timeout_ms = 60000;
        adb_cfg.auth.context = &auth;
        adb_cfg.auth.sign = sign_challenge;
        adb_cfg.auth.get_public_key = get_public_key;

        err = cadb_create(&adb_cfg, &adb);
        if (err != CADB_OK) {
            goto report_error;
        }

        fprintf(stderr, "Connecting to %s:%lu...\n", host, port);
        err = cadb_connect(adb, NULL);
        if (err != CADB_OK) {
            goto report_error;
        }
        fprintf(stderr, "Connected (max_payload=%u, banner=%s)\n",
                (unsigned int)cadb_get_max_payload(adb),
                cadb_get_peer_banner(adb));
    }

    if (strcmp(mode, "shell") == 0 && argc == 5) {
        uint8_t response[65536];
        uint8_t err_response[4096];
        size_t len = 0;
        size_t err_len = 0;
        cadb_shell_v2_result_t result = {0};

        err = cadb_exec_shell_v2(adb, argv[4], response,
                                 sizeof(response) - 1, err_response,
                                 sizeof(err_response) - 1, &result, NULL);
        if (err != CADB_OK) {
            goto report_error;
        }
        len = result.stdout_length;
        err_len = result.stderr_length;
        response[len] = '\0';
        if (len > 0) {
            fwrite(response, 1, len, stdout);
        }
        if (err_len > 0) {
            err_response[err_len] = '\0';
            fwrite(err_response, 1, err_len, stderr);
        }
        fprintf(stderr, "exit code: %d\n", result.exit_code);
        exit_code = result.exit_code < 0 ? 1 : result.exit_code;
    } else if (strcmp(mode, "push") == 0 && argc == 5 + 1) {
        cadb_sync_config_t sync_cfg = {0};
        sync_cfg.adb = adb;
        sync_cfg.progress = print_push_progress;
        err = cadb_sync_create(&sync_cfg, &sync);
        if (err != CADB_OK) {
            goto report_error;
        }
        err = cadb_sync_push_file(sync, argv[4], argv[5], 0644u, NULL);
        if (err != CADB_OK) {
            goto report_error;
        }
        printf("Pushed %s -> %s\n", argv[4], argv[5]);
        exit_code = 0;
    } else if (strcmp(mode, "info") == 0 && argc == 4) {
        cadb_sync_config_t sync_cfg = {0};
        cadb_task_config_t task_cfg = {0};
        cadb_device_info_t info = {0};

        sync_cfg.adb = adb;
        err = cadb_sync_create(&sync_cfg, &sync);
        if (err != CADB_OK) {
            goto report_error;
        }
        task_cfg.adb = adb;
        task_cfg.sync = sync;
        err = cadb_task_runner_create(&task_cfg, &runner);
        if (err != CADB_OK) {
            goto report_error;
        }
        err = cadb_task_query_device(runner, NULL, &info);
        if (err != CADB_OK) {
            goto report_error;
        }
        printf("Name: %s\nModel: %s\nBrand: %s\nManufacturer: %s\n"
               "Android: %s (API %s)\nABI: %s\nSerial: %s\nDevice: %s\n",
               info.name, info.model, info.brand, info.manufacturer,
               info.android_version, info.api_level, info.architecture,
               info.serial, info.device);
        exit_code = 0;
    } else if (strcmp(mode, "install") == 0 && argc == 5) {
        cadb_sync_config_t sync_cfg = {0};
        cadb_task_config_t task_cfg = {0};
        cadb_install_apk_request_t req = {0};
        cadb_task_info_t task_info = {0};
        char pm_out[2048];

        sync_cfg.adb = adb;
        sync_cfg.progress = print_push_progress;
        err = cadb_sync_create(&sync_cfg, &sync);
        if (err != CADB_OK) {
            goto report_error;
        }
        task_cfg.adb = adb;
        task_cfg.sync = sync;
        err = cadb_task_runner_create(&task_cfg, &runner);
        if (err != CADB_OK) {
            goto report_error;
        }

        req.local_apk_path = argv[4];
        req.remote_temp_path = "/data/local/tmp/cadb-install.apk";
        req.install_output = pm_out;
        req.install_output_capacity = sizeof(pm_out);

        err = cadb_task_install_apk(runner, &req, NULL, &task_info);
        if (pm_out[0] != '\0') {
            fputs(pm_out, stdout);
        }
        if (err != CADB_OK) {
            goto report_error;
        }
        exit_code = 0;
    } else if (strcmp(mode, "apps") == 0 && argc >= 4 && argc <= 6) {
        cadb_task_config_t task_cfg = {0};
        cadb_app_query_t query = {0};
        cadb_app_info_t apps[CADB_APP_QUERY_DEFAULT_LIMIT];
        cadb_task_info_t task_info = {0};
        size_t count = 0u;
        bool truncated = false;
        int keyword_index = 4;

        task_cfg.adb = adb;
        err = cadb_task_runner_create(&task_cfg, &runner);
        if (err != CADB_OK) goto report_error;
        query.system_filter = CADB_APP_FILTER_ALL;
        if (argc >= 5) {
            if (strcmp(argv[4], "system") == 0) {
                query.system_filter = CADB_APP_FILTER_SYSTEM_ONLY;
                keyword_index = 5;
            } else if (strcmp(argv[4], "user") == 0) {
                query.system_filter = CADB_APP_FILTER_USER_ONLY;
                keyword_index = 5;
            } else if (strcmp(argv[4], "all") == 0) {
                keyword_index = 5;
            } else {
                keyword_index = 4;
            }
        }
        if (argc == 6 && keyword_index == 4) {
            print_usage(argv[0]);
            exit_code = 2;
            goto cleanup;
        }
        if (argc > keyword_index) query.keyword = argv[keyword_index];
        err = cadb_task_query_apps(runner, &query, apps,
                                   sizeof(apps) / sizeof(apps[0]), &count,
                                   &truncated, NULL, &task_info);
        if (err != CADB_OK) goto report_error;
        for (size_t i = 0; i < count; ++i) {
            printf("%s  %s  versionCode=", apps[i].package_name,
                   (apps[i].available_fields & CADB_APP_FIELD_SYSTEM_STATUS)
                       ? (apps[i].is_system_app ? "system" : "user")
                       : "unknown");
            if ((apps[i].available_fields & CADB_APP_FIELD_VERSION_CODE) != 0u) {
                printf("%llu", (unsigned long long)apps[i].version_code);
            } else {
                printf("unavailable");
            }
            printf("  %s\n", apps[i].is_enabled ? "enabled" : "disabled");
        }
        if (truncated) fprintf(stderr, "Application list truncated.\n");
        exit_code = 0;
    } else if ((strcmp(mode, "uninstall") == 0 || strcmp(mode, "enable") == 0 ||
                strcmp(mode, "disable") == 0) && (argc == 5 || argc == 6)) {
        cadb_task_config_t task_cfg = {0};
        cadb_app_operation_t request = {0};
        cadb_task_command_output_t output = {0};
        cadb_task_info_t task_info = {0};
        char stdout_text[4096], stderr_text[4096];

        if (argc == 6 && strcmp(argv[5], "--allow-system") != 0) {
            print_usage(argv[0]);
            exit_code = 2;
            goto cleanup;
        }
        task_cfg.adb = adb;
        err = cadb_task_runner_create(&task_cfg, &runner);
        if (err != CADB_OK) goto report_error;
        request.package_name = argv[4];
        request.allow_system_apps = argc == 6;
        output.stdout_output.data = stdout_text;
        output.stdout_output.capacity = sizeof(stdout_text);
        output.stderr_output.data = stderr_text;
        output.stderr_output.capacity = sizeof(stderr_text);
        if (strcmp(mode, "uninstall") == 0) {
            err = cadb_task_uninstall_app(runner, &request, &output, NULL,
                                          &task_info);
        } else if (strcmp(mode, "enable") == 0) {
            err = cadb_task_enable_app(runner, &request, &output, NULL,
                                       &task_info);
        } else {
            err = cadb_task_disable_app(runner, &request, &output, NULL,
                                        &task_info);
        }
        if (output.stdout_output.length > 0u)
            fwrite(stdout_text, 1u, output.stdout_output.length, stdout);
        if (output.stderr_output.length > 0u)
            fwrite(stderr_text, 1u, output.stderr_output.length, stderr);
        if (err != CADB_OK) goto report_error;
        exit_code = 0;
    } else {
        print_usage(argv[0]);
        exit_code = 2;
    }
    goto cleanup;

report_error:
    fprintf(stderr, "ADB operation failed: %s (%d)\n", cadb_err_str(err),
            (int)err);

cleanup:
    cadb_task_runner_destroy(runner);
    cadb_sync_destroy(sync);
    cadb_destroy(adb);
    if (sock != CADB_INVALID_SOCKET) {
        cadb_net_close(net, sock);
    }
    cadb_net_destroy(net);
    EVP_PKEY_free(private_key);
    return exit_code;
}

/* SPDX-License-Identifier: MIT */
/*
 * JNI bridge for the cadb Kotlin/Android binding. This file only marshals
 * values between the JVM and the public cadb C API; all protocol behavior
 * stays in the C core. Every native entry point returns a cadb_err_t code
 * (as the first element of an Object array, or directly) and never throws
 * for cadb-level failures; the Kotlin layer maps codes to CadbException.
 * Callbacks (auth, progress) run synchronously on the calling thread, so
 * the JNIEnv of the blocking call is valid inside them.
 */
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cadb/cadb.h"

typedef struct cadb_jni_client {
    cadb_net_t *net;
    cadb_socket_t socket_handle;
    cadb_t *session;
    jobject auth_provider; /* global ref, may be NULL */
} cadb_jni_client_t;

typedef struct cadb_jni_auth_ctx {
    JNIEnv *env;
    jobject provider;
    jmethodID sign_method;
    jmethodID public_key_method;
} cadb_jni_auth_ctx_t;

typedef struct cadb_jni_progress_ctx {
    JNIEnv *env;
    jobject handler;
    jmethodID method;
} cadb_jni_progress_ctx_t;

static jobjectArray make_result(JNIEnv *env, jsize count) {
    jclass object_class = (*env)->FindClass(env, "java/lang/Object");
    if (object_class == NULL) return NULL;
    return (*env)->NewObjectArray(env, count, object_class, NULL);
}

static void set_int(JNIEnv *env, jobjectArray array, jsize index, jint value) {
    jclass integer_class = (*env)->FindClass(env, "java/lang/Integer");
    jmethodID ctor = (*env)->GetMethodID(env, integer_class, "<init>", "(I)V");
    jobject boxed = (*env)->NewObject(env, integer_class, ctor, value);
    (*env)->SetObjectArrayElement(env, array, index, boxed);
    (*env)->DeleteLocalRef(env, boxed);
}

static void set_long(JNIEnv *env, jobjectArray array, jsize index, jlong value) {
    jclass long_class = (*env)->FindClass(env, "java/lang/Long");
    jmethodID ctor = (*env)->GetMethodID(env, long_class, "<init>", "(J)V");
    jobject boxed = (*env)->NewObject(env, long_class, ctor, value);
    (*env)->SetObjectArrayElement(env, array, index, boxed);
    (*env)->DeleteLocalRef(env, boxed);
}

static void set_bool(JNIEnv *env, jobjectArray array, jsize index, jboolean value) {
    jclass bool_class = (*env)->FindClass(env, "java/lang/Boolean");
    jmethodID ctor = (*env)->GetMethodID(env, bool_class, "<init>", "(Z)V");
    jobject boxed = (*env)->NewObject(env, bool_class, ctor, value);
    (*env)->SetObjectArrayElement(env, array, index, boxed);
    (*env)->DeleteLocalRef(env, boxed);
}

static jbyteArray make_bytes(JNIEnv *env, const uint8_t *data, size_t length) {
    jbyteArray array = (*env)->NewByteArray(env, (jsize)length);
    if (array != NULL && length > 0) {
        (*env)->SetByteArrayRegion(env, array, 0, (jsize)length,
                                   (const jbyte *)data);
    }
    return array;
}

static cadb_err_t auth_sign(void *context, const uint8_t *challenge,
                            size_t challenge_length, uint8_t *signature,
                            size_t signature_capacity,
                            size_t *out_signature_length) {
    cadb_jni_auth_ctx_t *ctx = (cadb_jni_auth_ctx_t *)context;
    JNIEnv *env = ctx->env;
    jbyteArray input = make_bytes(env, challenge, challenge_length);
    if (input == NULL) return CADB_ERR_NO_MEMORY;
    jbyteArray output = (jbyteArray)(*env)->CallObjectMethod(
        env, ctx->provider, ctx->sign_method, input);
    (*env)->DeleteLocalRef(env, input);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return CADB_ERR_AUTH;
    }
    if (output == NULL) return CADB_ERR_AUTH;
    jsize length = (*env)->GetArrayLength(env, output);
    if (length < 0 || (size_t)length > signature_capacity) {
        (*env)->DeleteLocalRef(env, output);
        return CADB_ERR_NO_MEMORY;
    }
    (*env)->GetByteArrayRegion(env, output, 0, length, (jbyte *)signature);
    (*env)->DeleteLocalRef(env, output);
    *out_signature_length = (size_t)length;
    return CADB_OK;
}

static cadb_err_t auth_public_key(void *context, uint8_t *public_key,
                                  size_t capacity,
                                  size_t *out_public_key_length) {
    cadb_jni_auth_ctx_t *ctx = (cadb_jni_auth_ctx_t *)context;
    JNIEnv *env = ctx->env;
    jbyteArray output = (jbyteArray)(*env)->CallObjectMethod(
        env, ctx->provider, ctx->public_key_method);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return CADB_ERR_AUTH;
    }
    if (output == NULL) return CADB_ERR_AUTH;
    jsize length = (*env)->GetArrayLength(env, output);
    if (length < 0 || (size_t)length > capacity) {
        (*env)->DeleteLocalRef(env, output);
        return CADB_ERR_NO_MEMORY;
    }
    (*env)->GetByteArrayRegion(env, output, 0, length, (jbyte *)public_key);
    (*env)->DeleteLocalRef(env, output);
    *out_public_key_length = (size_t)length;
    return CADB_OK;
}

static cadb_err_t progress_callback(void *context,
                                    const cadb_progress_t *progress) {
    cadb_jni_progress_ctx_t *ctx = (cadb_jni_progress_ctx_t *)context;
    JNIEnv *env = ctx->env;
    jboolean keep = (*env)->CallBooleanMethod(
        env, ctx->handler, ctx->method, (jlong)progress->completed_bytes,
        (jlong)progress->total_bytes, (jint)progress->percent);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return CADB_ERR_CANCELLED;
    }
    return keep ? CADB_OK : CADB_ERR_CANCELLED;
}

static cadb_err_t task_progress_callback(void *context, uint64_t task_id,
                                         const cadb_progress_t *progress) {
    (void)task_id;
    return progress_callback(context, progress);
}

static int init_progress_ctx(JNIEnv *env, jobject handler,
                             cadb_jni_progress_ctx_t *ctx) {
    if (handler == NULL) return 0;
    jclass cls = (*env)->GetObjectClass(env, handler);
    ctx->env = env;
    ctx->handler = handler;
    ctx->method = (*env)->GetMethodID(env, cls, "onProgress", "(JJI)Z");
    return ctx->method != NULL;
}

JNIEXPORT jstring JNICALL
Java_com_weenas_cadb_CadbNative_version(JNIEnv *env, jobject thiz) {
    (void)thiz;
    return (*env)->NewStringUTF(env, cadb_version_string());
}

JNIEXPORT jstring JNICALL Java_com_weenas_cadb_CadbNative_errorString(
    JNIEnv *env, jobject thiz, jint code) {
    (void)thiz;
    return (*env)->NewStringUTF(env, cadb_err_str((cadb_err_t)code));
}

JNIEXPORT jlong JNICALL
Java_com_weenas_cadb_CadbNative_createCancel(JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    cadb_cancel_t *cancel = NULL;
    if (cadb_cancel_create(&cancel) != CADB_OK) return 0;
    return (jlong)(intptr_t)cancel;
}

JNIEXPORT void JNICALL Java_com_weenas_cadb_CadbNative_triggerCancel(
    JNIEnv *env, jobject thiz, jlong handle) {
    (void)env;
    (void)thiz;
    if (handle != 0) cadb_cancel_trigger((cadb_cancel_t *)(intptr_t)handle);
}

JNIEXPORT void JNICALL Java_com_weenas_cadb_CadbNative_destroyCancel(
    JNIEnv *env, jobject thiz, jlong handle) {
    (void)env;
    (void)thiz;
    if (handle != 0) cadb_cancel_destroy((cadb_cancel_t *)(intptr_t)handle);
}

JNIEXPORT jobjectArray JNICALL Java_com_weenas_cadb_CadbNative_connect(
    JNIEnv *env, jobject thiz, jstring host, jint port, jint timeout_ms,
    jobject auth_provider, jlong cancel_handle) {
    (void)thiz;
    jobjectArray result = make_result(env, 2);
    if (result == NULL) return NULL;
    cadb_jni_client_t *client =
        (cadb_jni_client_t *)calloc(1, sizeof(*client));
    if (client == NULL) {
        set_int(env, result, 0, CADB_ERR_NO_MEMORY);
        set_long(env, result, 1, 0);
        return result;
    }
    client->socket_handle = CADB_INVALID_SOCKET;

    cadb_net_config_t net_config;
    memset(&net_config, 0, sizeof(net_config));
    net_config.default_timeout_ms = (uint32_t)timeout_ms;
    cadb_err_t err = cadb_net_create(&net_config, &client->net);
    if (err != CADB_OK) goto fail;

    cadb_endpoint_t endpoint;
    memset(&endpoint, 0, sizeof(endpoint));
    const char *host_chars = (*env)->GetStringUTFChars(env, host, NULL);
    if (host_chars == NULL) {
        err = CADB_ERR_NO_MEMORY;
        goto fail;
    }
    size_t host_length = strlen(host_chars);
    if (host_length >= sizeof(endpoint.host)) {
        (*env)->ReleaseStringUTFChars(env, host, host_chars);
        err = CADB_ERR_INVALID_ARGUMENT;
        goto fail;
    }
    memcpy(endpoint.host, host_chars, host_length + 1);
    (*env)->ReleaseStringUTFChars(env, host, host_chars);
    endpoint.port = (uint16_t)port;

    cadb_cancel_t *cancel = (cadb_cancel_t *)(intptr_t)cancel_handle;
    err = cadb_net_connect(client->net, &endpoint, (uint32_t)timeout_ms,
                           cancel, &client->socket_handle);
    if (err != CADB_OK) goto fail;

    cadb_jni_auth_ctx_t auth_ctx;
    memset(&auth_ctx, 0, sizeof(auth_ctx));
    cadb_config_t config;
    memset(&config, 0, sizeof(config));
    config.net = client->net;
    config.socket_handle = client->socket_handle;
    config.timeout_ms = (uint32_t)timeout_ms;
    if (auth_provider != NULL) {
        jclass cls = (*env)->GetObjectClass(env, auth_provider);
        auth_ctx.env = env;
        auth_ctx.provider = auth_provider;
        auth_ctx.sign_method =
            (*env)->GetMethodID(env, cls, "sign", "([B)[B");
        auth_ctx.public_key_method =
            (*env)->GetMethodID(env, cls, "publicKey", "()[B");
        if (auth_ctx.sign_method == NULL ||
            auth_ctx.public_key_method == NULL) {
            err = CADB_ERR_INVALID_ARGUMENT;
            goto fail;
        }
        config.auth.context = &auth_ctx;
        config.auth.sign = auth_sign;
        config.auth.get_public_key = auth_public_key;
    }
    err = cadb_create(&config, &client->session);
    if (err != CADB_OK) goto fail;
    err = cadb_connect(client->session, cancel);
    if (err != CADB_OK) goto fail;

    if (auth_provider != NULL) {
        client->auth_provider = (*env)->NewGlobalRef(env, auth_provider);
    }
    set_int(env, result, 0, CADB_OK);
    set_long(env, result, 1, (jlong)(intptr_t)client);
    return result;

fail:
    if (client->session != NULL) cadb_destroy(client->session);
    if (client->net != NULL) {
        if (client->socket_handle != CADB_INVALID_SOCKET) {
            cadb_net_close(client->net, client->socket_handle);
        }
        cadb_net_destroy(client->net);
    }
    free(client);
    set_int(env, result, 0, err);
    set_long(env, result, 1, 0);
    return result;
}

JNIEXPORT void JNICALL Java_com_weenas_cadb_CadbNative_close(
    JNIEnv *env, jobject thiz, jlong handle) {
    (void)thiz;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL) return;
    if (client->session != NULL) cadb_destroy(client->session);
    if (client->net != NULL) {
        if (client->socket_handle != CADB_INVALID_SOCKET) {
            cadb_net_close(client->net, client->socket_handle);
        }
        cadb_net_destroy(client->net);
    }
    if (client->auth_provider != NULL) {
        (*env)->DeleteGlobalRef(env, client->auth_provider);
    }
    free(client);
}

JNIEXPORT jboolean JNICALL Java_com_weenas_cadb_CadbNative_isConnected(
    JNIEnv *env, jobject thiz, jlong handle) {
    (void)env;
    (void)thiz;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL) return JNI_FALSE;
    return cadb_is_connected(client->session) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_com_weenas_cadb_CadbNative_peerBanner(
    JNIEnv *env, jobject thiz, jlong handle) {
    (void)thiz;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL) return NULL;
    const char *banner = cadb_get_peer_banner(client->session);
    if (banner == NULL) return NULL;
    return (*env)->NewStringUTF(env, banner);
}

JNIEXPORT jobjectArray JNICALL Java_com_weenas_cadb_CadbNative_shell(
    JNIEnv *env, jobject thiz, jlong handle, jstring command, jint capacity,
    jlong cancel_handle) {
    (void)thiz;
    jobjectArray result = make_result(env, 6);
    if (result == NULL) return NULL;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL || capacity < 0) {
        set_int(env, result, 0, CADB_ERR_INVALID_ARGUMENT);
        return result;
    }
    uint8_t *stdout_buf = (uint8_t *)malloc(capacity > 0 ? capacity : 1);
    uint8_t *stderr_buf = (uint8_t *)malloc(capacity > 0 ? capacity : 1);
    const char *command_chars =
        (*env)->GetStringUTFChars(env, command, NULL);
    if (stdout_buf == NULL || stderr_buf == NULL || command_chars == NULL) {
        free(stdout_buf);
        free(stderr_buf);
        if (command_chars != NULL) {
            (*env)->ReleaseStringUTFChars(env, command, command_chars);
        }
        set_int(env, result, 0, CADB_ERR_NO_MEMORY);
        return result;
    }
    cadb_shell_v2_result_t shell_result;
    memset(&shell_result, 0, sizeof(shell_result));
    cadb_err_t err = cadb_exec_shell_v2(
        client->session, command_chars, stdout_buf, (size_t)capacity,
        stderr_buf, (size_t)capacity, &shell_result,
        (cadb_cancel_t *)(intptr_t)cancel_handle);
    (*env)->ReleaseStringUTFChars(env, command, command_chars);
    set_int(env, result, 0, err);
    set_int(env, result, 1, shell_result.exit_code);
    (*env)->SetObjectArrayElement(
        env, result, 2,
        make_bytes(env, stdout_buf, shell_result.stdout_length));
    (*env)->SetObjectArrayElement(
        env, result, 3,
        make_bytes(env, stderr_buf, shell_result.stderr_length));
    set_bool(env, result, 4, shell_result.stdout_truncated);
    set_bool(env, result, 5, shell_result.stderr_truncated);
    free(stdout_buf);
    free(stderr_buf);
    return result;
}

JNIEXPORT jobjectArray JNICALL Java_com_weenas_cadb_CadbNative_exec(
    JNIEnv *env, jobject thiz, jlong handle, jstring service, jint capacity,
    jlong cancel_handle) {
    (void)thiz;
    jobjectArray result = make_result(env, 2);
    if (result == NULL) return NULL;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL || capacity < 0) {
        set_int(env, result, 0, CADB_ERR_INVALID_ARGUMENT);
        return result;
    }
    uint8_t *buffer = (uint8_t *)malloc(capacity > 0 ? capacity : 1);
    const char *service_chars =
        (*env)->GetStringUTFChars(env, service, NULL);
    if (buffer == NULL || service_chars == NULL) {
        free(buffer);
        if (service_chars != NULL) {
            (*env)->ReleaseStringUTFChars(env, service, service_chars);
        }
        set_int(env, result, 0, CADB_ERR_NO_MEMORY);
        return result;
    }
    size_t length = 0;
    cadb_err_t err = cadb_exec(client->session, service_chars, buffer,
                               (size_t)capacity, &length,
                               (cadb_cancel_t *)(intptr_t)cancel_handle);
    (*env)->ReleaseStringUTFChars(env, service, service_chars);
    set_int(env, result, 0, err);
    (*env)->SetObjectArrayElement(env, result, 1,
                                  make_bytes(env, buffer, length));
    free(buffer);
    return result;
}

/* Creates a sync handle, runs fn, destroys it. fn returns cadb_err_t. */
typedef cadb_err_t (*sync_fn)(cadb_sync_t *sync, void *arg);

static cadb_err_t with_sync(JNIEnv *env, cadb_jni_client_t *client,
                            jobject progress, sync_fn fn, void *arg) {
    cadb_jni_progress_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    cadb_sync_config_t config;
    memset(&config, 0, sizeof(config));
    config.adb = client->session;
    if (init_progress_ctx(env, progress, &ctx)) {
        config.progress = progress_callback;
        config.progress_context = &ctx;
    }
    cadb_sync_t *sync = NULL;
    cadb_err_t err = cadb_sync_create(&config, &sync);
    if (err != CADB_OK) return err;
    err = fn(sync, arg);
    cadb_sync_destroy(sync);
    return err;
}

typedef struct push_pull_arg {
    const char *first;
    const char *second;
    uint32_t mode;
    cadb_cancel_t *cancel;
    int is_push;
} push_pull_arg_t;

static cadb_err_t push_pull_fn(cadb_sync_t *sync, void *arg) {
    push_pull_arg_t *a = (push_pull_arg_t *)arg;
    if (a->is_push) {
        return cadb_sync_push_file(sync, a->first, a->second, a->mode,
                                   a->cancel);
    }
    return cadb_sync_pull_file(sync, a->first, a->second, a->cancel);
}

static jint push_pull(JNIEnv *env, jlong handle, jstring first,
                      jstring second, jint mode, jobject progress,
                      jlong cancel_handle, int is_push) {
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    const char *first_chars = (*env)->GetStringUTFChars(env, first, NULL);
    const char *second_chars = (*env)->GetStringUTFChars(env, second, NULL);
    if (first_chars == NULL || second_chars == NULL) {
        if (first_chars != NULL) {
            (*env)->ReleaseStringUTFChars(env, first, first_chars);
        }
        if (second_chars != NULL) {
            (*env)->ReleaseStringUTFChars(env, second, second_chars);
        }
        return CADB_ERR_NO_MEMORY;
    }
    push_pull_arg_t arg;
    arg.first = first_chars;
    arg.second = second_chars;
    arg.mode = (uint32_t)mode;
    arg.cancel = (cadb_cancel_t *)(intptr_t)cancel_handle;
    arg.is_push = is_push;
    cadb_err_t err = with_sync(env, client, progress, push_pull_fn, &arg);
    (*env)->ReleaseStringUTFChars(env, first, first_chars);
    (*env)->ReleaseStringUTFChars(env, second, second_chars);
    return err;
}

JNIEXPORT jint JNICALL Java_com_weenas_cadb_CadbNative_push(
    JNIEnv *env, jobject thiz, jlong handle, jstring local_path,
    jstring remote_path, jint mode, jobject progress, jlong cancel_handle) {
    (void)thiz;
    return push_pull(env, handle, local_path, remote_path, mode, progress,
                     cancel_handle, 1);
}

JNIEXPORT jint JNICALL Java_com_weenas_cadb_CadbNative_pull(
    JNIEnv *env, jobject thiz, jlong handle, jstring remote_path,
    jstring local_path, jobject progress, jlong cancel_handle) {
    (void)thiz;
    return push_pull(env, handle, remote_path, local_path, 0, progress,
                     cancel_handle, 0);
}

typedef struct stat_arg {
    const char *path;
    cadb_cancel_t *cancel;
    cadb_sync_stat_t stat;
} stat_arg_t;

static cadb_err_t stat_fn(cadb_sync_t *sync, void *arg) {
    stat_arg_t *a = (stat_arg_t *)arg;
    return cadb_sync_stat(sync, a->path, &a->stat, a->cancel);
}

JNIEXPORT jobjectArray JNICALL Java_com_weenas_cadb_CadbNative_stat(
    JNIEnv *env, jobject thiz, jlong handle, jstring remote_path,
    jlong cancel_handle) {
    (void)thiz;
    jobjectArray result = make_result(env, 5);
    if (result == NULL) return NULL;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL) {
        set_int(env, result, 0, CADB_ERR_INVALID_ARGUMENT);
        return result;
    }
    const char *path_chars =
        (*env)->GetStringUTFChars(env, remote_path, NULL);
    if (path_chars == NULL) {
        set_int(env, result, 0, CADB_ERR_NO_MEMORY);
        return result;
    }
    stat_arg_t arg;
    memset(&arg, 0, sizeof(arg));
    arg.path = path_chars;
    arg.cancel = (cadb_cancel_t *)(intptr_t)cancel_handle;
    cadb_err_t err = with_sync(env, client, NULL, stat_fn, &arg);
    (*env)->ReleaseStringUTFChars(env, remote_path, path_chars);
    set_int(env, result, 0, err);
    set_bool(env, result, 1, arg.stat.exists);
    set_int(env, result, 2, (jint)arg.stat.mode);
    set_long(env, result, 3, (jlong)arg.stat.size);
    set_long(env, result, 4, (jlong)arg.stat.mtime);
    return result;
}

typedef struct list_arg {
    const char *path;
    cadb_cancel_t *cancel;
    cadb_sync_entry_t *entries;
    size_t capacity;
    size_t count;
    bool truncated;
} list_arg_t;

static cadb_err_t list_fn(cadb_sync_t *sync, void *arg) {
    list_arg_t *a = (list_arg_t *)arg;
    return cadb_sync_list(sync, a->path, a->entries, a->capacity, &a->count,
                          &a->truncated, a->cancel);
}

JNIEXPORT jobjectArray JNICALL Java_com_weenas_cadb_CadbNative_list(
    JNIEnv *env, jobject thiz, jlong handle, jstring remote_path, jint limit,
    jlong cancel_handle) {
    (void)thiz;
    jobjectArray result = make_result(env, 3);
    if (result == NULL) return NULL;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL || limit < 0 ||
        limit > (jint)CADB_SYNC_LIST_MAX_LIMIT) {
        set_int(env, result, 0, CADB_ERR_INVALID_ARGUMENT);
        return result;
    }
    const char *path_chars =
        (*env)->GetStringUTFChars(env, remote_path, NULL);
    cadb_sync_entry_t *entries = (cadb_sync_entry_t *)calloc(
        limit > 0 ? (size_t)limit : 1, sizeof(cadb_sync_entry_t));
    if (path_chars == NULL || entries == NULL) {
        free(entries);
        if (path_chars != NULL) {
            (*env)->ReleaseStringUTFChars(env, remote_path, path_chars);
        }
        set_int(env, result, 0, CADB_ERR_NO_MEMORY);
        return result;
    }
    list_arg_t arg;
    memset(&arg, 0, sizeof(arg));
    arg.path = path_chars;
    arg.cancel = (cadb_cancel_t *)(intptr_t)cancel_handle;
    arg.entries = entries;
    arg.capacity = (size_t)limit;
    cadb_err_t err = with_sync(env, client, NULL, list_fn, &arg);
    (*env)->ReleaseStringUTFChars(env, remote_path, path_chars);
    set_int(env, result, 0, err);
    set_bool(env, result, 2, arg.truncated);

    jclass entry_class =
        (*env)->FindClass(env, "com/weenas/cadb/NativeEntry");
    if (entry_class == NULL) {
        free(entries);
        return result;
    }
    jmethodID ctor = (*env)->GetMethodID(
        env, entry_class, "<init>", "(Ljava/lang/String;ZIJJ)V");
    jobjectArray array =
        (*env)->NewObjectArray(env, (jsize)arg.count, entry_class, NULL);
    for (size_t i = 0; i < arg.count; i++) {
        jstring name = (*env)->NewStringUTF(env, entries[i].name);
        jobject entry = (*env)->NewObject(
            env, entry_class, ctor, name,
            entries[i].name_truncated ? JNI_TRUE : JNI_FALSE,
            (jint)entries[i].mode, (jlong)entries[i].size,
            (jlong)entries[i].mtime);
        (*env)->SetObjectArrayElement(env, array, (jsize)i, entry);
        (*env)->DeleteLocalRef(env, name);
        (*env)->DeleteLocalRef(env, entry);
    }
    (*env)->SetObjectArrayElement(env, result, 1, array);
    free(entries);
    return result;
}

typedef struct remove_arg {
    const char *path;
    cadb_cancel_t *cancel;
} remove_arg_t;

static cadb_err_t remove_fn(cadb_sync_t *sync, void *arg) {
    remove_arg_t *a = (remove_arg_t *)arg;
    return cadb_sync_remove_remote(sync, a->path, a->cancel);
}

JNIEXPORT jint JNICALL Java_com_weenas_cadb_CadbNative_removeRemote(
    JNIEnv *env, jobject thiz, jlong handle, jstring remote_path,
    jlong cancel_handle) {
    (void)thiz;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    const char *path_chars =
        (*env)->GetStringUTFChars(env, remote_path, NULL);
    if (path_chars == NULL) return CADB_ERR_NO_MEMORY;
    remove_arg_t arg;
    arg.path = path_chars;
    arg.cancel = (cadb_cancel_t *)(intptr_t)cancel_handle;
    cadb_err_t err = with_sync(env, client, NULL, remove_fn, &arg);
    (*env)->ReleaseStringUTFChars(env, remote_path, path_chars);
    return err;
}

/* Install: creates sync + task runner, runs one install request. */
typedef struct install_arg {
    const char *const *local_paths;
    const char *const *remote_paths;
    size_t count;
    const char *package_name;
    cadb_cancel_t *cancel;
    char *output;
    size_t output_capacity;
    size_t output_length;
    bool output_truncated;
    cadb_task_info_t task;
    int multiple;
} install_arg_t;

static cadb_err_t install_with_runner(cadb_task_runner_t *runner,
                                      install_arg_t *arg) {
    if (arg->multiple) {
        cadb_install_multiple_request_t request;
        memset(&request, 0, sizeof(request));
        request.local_apk_paths = arg->local_paths;
        request.remote_temp_paths = arg->remote_paths;
        request.apk_count = arg->count;
        request.package_name = arg->package_name;
        request.install_output = arg->output;
        request.install_output_capacity = arg->output_capacity;
        request.install_output_length = &arg->output_length;
        request.install_output_truncated = &arg->output_truncated;
        return cadb_task_install_multiple(runner, &request, arg->cancel,
                                          &arg->task);
    }
    cadb_install_apk_request_t request;
    memset(&request, 0, sizeof(request));
    request.local_apk_path = arg->local_paths[0];
    request.remote_temp_path = arg->remote_paths[0];
    request.package_name = arg->package_name;
    request.install_output = arg->output;
    request.install_output_capacity = arg->output_capacity;
    request.install_output_length = &arg->output_length;
    request.install_output_truncated = &arg->output_truncated;
    return cadb_task_install_apk(runner, &request, arg->cancel, &arg->task);
}

static cadb_err_t run_install(JNIEnv *env, cadb_jni_client_t *client,
                              jobject progress, install_arg_t *arg) {
    cadb_sync_config_t sync_config;
    memset(&sync_config, 0, sizeof(sync_config));
    sync_config.adb = client->session;
    cadb_sync_t *sync = NULL;
    cadb_err_t err = cadb_sync_create(&sync_config, &sync);
    if (err != CADB_OK) return err;

    cadb_jni_progress_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    cadb_task_config_t config;
    memset(&config, 0, sizeof(config));
    config.adb = client->session;
    config.sync = sync;
    if (init_progress_ctx(env, progress, &ctx)) {
        config.progress = task_progress_callback;
        config.progress_context = &ctx;
    }
    cadb_task_runner_t *runner = NULL;
    err = cadb_task_runner_create(&config, &runner);
    if (err == CADB_OK) {
        err = install_with_runner(runner, arg);
        cadb_task_runner_destroy(runner);
    }
    cadb_sync_destroy(sync);
    return err;
}

static jobjectArray install_result(JNIEnv *env, cadb_err_t err,
                                   install_arg_t *arg) {
    jobjectArray result = make_result(env, 4);
    if (result == NULL) return NULL;
    set_int(env, result, 0, err);
    (*env)->SetObjectArrayElement(env, result, 1,
                                  (*env)->NewStringUTF(env, arg->output));
    set_bool(env, result, 2, arg->output_truncated);
    set_int(env, result, 3, arg->task.cleanup_result);
    return result;
}

JNIEXPORT jobjectArray JNICALL Java_com_weenas_cadb_CadbNative_install(
    JNIEnv *env, jobject thiz, jlong handle, jstring apk_path,
    jstring remote_temp_path, jstring package_name, jobject progress,
    jlong cancel_handle) {
    (void)thiz;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    install_arg_t arg;
    memset(&arg, 0, sizeof(arg));
    arg.output_capacity = 65536;
    arg.output = (char *)calloc(1, arg.output_capacity);
    if (client == NULL || client->session == NULL || arg.output == NULL) {
        free(arg.output);
        arg.output = (char *)"";
        return install_result(env, CADB_ERR_INVALID_ARGUMENT, &arg);
    }
    const char *local = (*env)->GetStringUTFChars(env, apk_path, NULL);
    const char *remote =
        (*env)->GetStringUTFChars(env, remote_temp_path, NULL);
    const char *package =
        package_name != NULL
            ? (*env)->GetStringUTFChars(env, package_name, NULL)
            : NULL;
    const char *local_paths[1] = {local};
    const char *remote_paths[1] = {remote};
    arg.local_paths = local_paths;
    arg.remote_paths = remote_paths;
    arg.count = 1;
    arg.package_name = package;
    arg.cancel = (cadb_cancel_t *)(intptr_t)cancel_handle;
    cadb_err_t err = (local == NULL || remote == NULL)
                         ? CADB_ERR_NO_MEMORY
                         : run_install(env, client, progress, &arg);
    if (local != NULL) (*env)->ReleaseStringUTFChars(env, apk_path, local);
    if (remote != NULL) {
        (*env)->ReleaseStringUTFChars(env, remote_temp_path, remote);
    }
    if (package != NULL) {
        (*env)->ReleaseStringUTFChars(env, package_name, package);
    }
    jobjectArray result = install_result(env, err, &arg);
    free(arg.output);
    return result;
}

JNIEXPORT jobjectArray JNICALL
Java_com_weenas_cadb_CadbNative_installMultiple(
    JNIEnv *env, jobject thiz, jlong handle, jobjectArray apk_paths,
    jobjectArray remote_temp_paths, jstring package_name, jobject progress,
    jlong cancel_handle) {
    (void)thiz;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    install_arg_t arg;
    memset(&arg, 0, sizeof(arg));
    arg.multiple = 1;
    arg.output_capacity = 65536;
    arg.output = (char *)calloc(1, arg.output_capacity);
    jsize count = apk_paths != NULL ? (*env)->GetArrayLength(env, apk_paths)
                                    : 0;
    if (client == NULL || client->session == NULL || arg.output == NULL ||
        count < 1 || count > (jsize)CADB_INSTALL_MULTIPLE_MAX_APKS ||
        remote_temp_paths == NULL ||
        (*env)->GetArrayLength(env, remote_temp_paths) != count) {
        free(arg.output);
        arg.output = (char *)"";
        return install_result(env, CADB_ERR_INVALID_ARGUMENT, &arg);
    }
    const char **local_paths =
        (const char **)calloc((size_t)count, sizeof(char *));
    const char **remote_paths =
        (const char **)calloc((size_t)count, sizeof(char *));
    jstring *local_strings =
        (jstring *)calloc((size_t)count, sizeof(jstring));
    jstring *remote_strings =
        (jstring *)calloc((size_t)count, sizeof(jstring));
    cadb_err_t err = CADB_OK;
    if (local_paths == NULL || remote_paths == NULL ||
        local_strings == NULL || remote_strings == NULL) {
        err = CADB_ERR_NO_MEMORY;
    }
    for (jsize i = 0; err == CADB_OK && i < count; i++) {
        local_strings[i] =
            (jstring)(*env)->GetObjectArrayElement(env, apk_paths, i);
        remote_strings[i] =
            (jstring)(*env)->GetObjectArrayElement(env, remote_temp_paths, i);
        local_paths[i] =
            (*env)->GetStringUTFChars(env, local_strings[i], NULL);
        remote_paths[i] =
            (*env)->GetStringUTFChars(env, remote_strings[i], NULL);
        if (local_paths[i] == NULL || remote_paths[i] == NULL) {
            err = CADB_ERR_NO_MEMORY;
        }
    }
    const char *package =
        package_name != NULL
            ? (*env)->GetStringUTFChars(env, package_name, NULL)
            : NULL;
    if (err == CADB_OK) {
        arg.local_paths = local_paths;
        arg.remote_paths = remote_paths;
        arg.count = (size_t)count;
        arg.package_name = package;
        arg.cancel = (cadb_cancel_t *)(intptr_t)cancel_handle;
        err = run_install(env, client, progress, &arg);
    }
    for (jsize i = 0; i < count; i++) {
        if (local_paths != NULL && local_paths[i] != NULL) {
            (*env)->ReleaseStringUTFChars(env, local_strings[i],
                                          local_paths[i]);
        }
        if (remote_paths != NULL && remote_paths[i] != NULL) {
            (*env)->ReleaseStringUTFChars(env, remote_strings[i],
                                          remote_paths[i]);
        }
    }
    if (package != NULL) {
        (*env)->ReleaseStringUTFChars(env, package_name, package);
    }
    free(local_paths);
    free(remote_paths);
    free(local_strings);
    free(remote_strings);
    jobjectArray result = install_result(env, err, &arg);
    free(arg.output);
    return result;
}

JNIEXPORT jobjectArray JNICALL
Java_com_weenas_cadb_CadbNative_openTcpStream(JNIEnv *env, jobject thiz,
                                              jlong handle, jint device_port,
                                              jlong cancel_handle) {
    (void)thiz;
    jobjectArray result = make_result(env, 2);
    if (result == NULL) return NULL;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL) {
        set_int(env, result, 0, CADB_ERR_INVALID_ARGUMENT);
        set_long(env, result, 1, 0);
        return result;
    }
    cadb_stream_t *stream = NULL;
    cadb_err_t err = cadb_open_tcp_stream(
        client->session, (uint16_t)device_port,
        (cadb_cancel_t *)(intptr_t)cancel_handle, &stream);
    set_int(env, result, 0, err);
    set_long(env, result, 1, (jlong)(intptr_t)stream);
    return result;
}

JNIEXPORT jint JNICALL Java_com_weenas_cadb_CadbNative_streamWrite(
    JNIEnv *env, jobject thiz, jlong stream_handle, jbyteArray data,
    jlong cancel_handle) {
    (void)thiz;
    cadb_stream_t *stream = (cadb_stream_t *)(intptr_t)stream_handle;
    if (stream == NULL || data == NULL) return CADB_ERR_INVALID_ARGUMENT;
    jsize length = (*env)->GetArrayLength(env, data);
    jbyte *bytes = (*env)->GetByteArrayElements(env, data, NULL);
    if (bytes == NULL) return CADB_ERR_NO_MEMORY;
    cadb_err_t err = cadb_stream_write(
        stream, (const uint8_t *)bytes, (size_t)length,
        (cadb_cancel_t *)(intptr_t)cancel_handle);
    (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT);
    return err;
}

JNIEXPORT jobjectArray JNICALL Java_com_weenas_cadb_CadbNative_streamRead(
    JNIEnv *env, jobject thiz, jlong stream_handle, jint capacity,
    jlong cancel_handle) {
    (void)thiz;
    jobjectArray result = make_result(env, 2);
    if (result == NULL) return NULL;
    cadb_stream_t *stream = (cadb_stream_t *)(intptr_t)stream_handle;
    if (stream == NULL || capacity < 0) {
        set_int(env, result, 0, CADB_ERR_INVALID_ARGUMENT);
        return result;
    }
    uint8_t *buffer = (uint8_t *)malloc(capacity > 0 ? capacity : 1);
    if (buffer == NULL) {
        set_int(env, result, 0, CADB_ERR_NO_MEMORY);
        return result;
    }
    size_t read = 0;
    cadb_err_t err = cadb_stream_read(
        stream, buffer, (size_t)capacity, &read,
        (cadb_cancel_t *)(intptr_t)cancel_handle);
    set_int(env, result, 0, err);
    (*env)->SetObjectArrayElement(env, result, 1,
                                  make_bytes(env, buffer, read));
    free(buffer);
    return result;
}

JNIEXPORT void JNICALL Java_com_weenas_cadb_CadbNative_streamClose(
    JNIEnv *env, jobject thiz, jlong stream_handle) {
    (void)env;
    (void)thiz;
    cadb_stream_t *stream = (cadb_stream_t *)(intptr_t)stream_handle;
    if (stream != NULL) cadb_stream_close(stream);
}

JNIEXPORT jint JNICALL Java_com_weenas_cadb_CadbNative_forward(
    JNIEnv *env, jobject thiz, jlong handle, jint device_port, jint local_fd,
    jlong cancel_handle) {
    (void)env;
    (void)thiz;
    cadb_jni_client_t *client = (cadb_jni_client_t *)(intptr_t)handle;
    if (client == NULL || client->session == NULL || client->net == NULL) {
        return CADB_ERR_INVALID_ARGUMENT;
    }
    cadb_tcp_forward_config_t config;
    memset(&config, 0, sizeof(config));
    config.adb = client->session;
    config.device_port = (uint16_t)device_port;
    return cadb_tcp_forward(&config, client->net, (cadb_socket_t)local_fd,
                            (cadb_cancel_t *)(intptr_t)cancel_handle, NULL);
}

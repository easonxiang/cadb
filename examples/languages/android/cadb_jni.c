/* SPDX-License-Identifier: MIT */
#include <jni.h>
#include "cadb_sample.h"

JNIEXPORT jstring JNICALL
Java_com_example_cadb_NativeBridge_queryModel(JNIEnv *env, jclass type,
                                               jstring host, jint port)
{
    const char *host_utf8;
    char model[256] = {0};
    int32_t result;
    jstring output;
    (void)type;

    if (host == NULL || port <= 0 || port > 65535) {
        return NULL;
    }
    host_utf8 = (*env)->GetStringUTFChars(env, host, NULL);
    if (host_utf8 == NULL) {
        return NULL; /* JVM has raised OutOfMemoryError. */
    }
    result = cadb_sample_query_model(host_utf8, (uint16_t)port, model,
                                     sizeof(model));
    (*env)->ReleaseStringUTFChars(env, host, host_utf8);

    if (result != 0) {
        return NULL; /* Production bridges should map result to an exception. */
    }
    output = (*env)->NewStringUTF(env, model);
    return output;
}

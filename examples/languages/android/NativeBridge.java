/* SPDX-License-Identifier: MIT */
package com.example.cadb;

public final class NativeBridge {
    static {
        System.loadLibrary("cadb_jni");
    }

    private NativeBridge() {}

    public static native String queryModel(String host, int port);
}

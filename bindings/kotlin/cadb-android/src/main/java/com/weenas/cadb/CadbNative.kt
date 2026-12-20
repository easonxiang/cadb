// SPDX-License-Identifier: MIT
package com.weenas.cadb

/** Progress callback invoked synchronously from native code. */
internal interface NativeProgress {
    /** Return false to cancel the transfer. */
    fun onProgress(completedBytes: Long, totalBytes: Long, percent: Int): Boolean
}

internal class NativeEntry(
    @JvmField val name: String,
    @JvmField val nameTruncated: Boolean,
    @JvmField val mode: Int,
    @JvmField val size: Long,
    @JvmField val mtime: Long,
)

/**
 * Raw JNI surface. Every call returns a cadb_err_t code (directly or as
 * element 0 of the result array); [CadbClient] maps codes to
 * [CadbException]. Handles are opaque native pointers owned by the caller.
 */
internal object CadbNative {
    init {
        System.loadLibrary("cadb_jni")
    }

    external fun version(): String
    external fun errorString(code: Int): String
    external fun createCancel(): Long
    external fun triggerCancel(handle: Long)
    external fun destroyCancel(handle: Long)
    external fun connect(
        host: String,
        port: Int,
        timeoutMs: Int,
        authProvider: CadbAuthProvider?,
        cancel: Long,
    ): Array<Any?>

    external fun close(handle: Long)
    external fun isConnected(handle: Long): Boolean
    external fun peerBanner(handle: Long): String?
    external fun shell(
        handle: Long,
        command: String,
        capacity: Int,
        cancel: Long,
    ): Array<Any?>

    external fun exec(
        handle: Long,
        service: String,
        capacity: Int,
        cancel: Long,
    ): Array<Any?>

    external fun push(
        handle: Long,
        localPath: String,
        remotePath: String,
        mode: Int,
        progress: NativeProgress?,
        cancel: Long,
    ): Int

    external fun pull(
        handle: Long,
        remotePath: String,
        localPath: String,
        progress: NativeProgress?,
        cancel: Long,
    ): Int

    external fun stat(handle: Long, remotePath: String, cancel: Long): Array<Any?>
    external fun list(
        handle: Long,
        remotePath: String,
        limit: Int,
        cancel: Long,
    ): Array<Any?>

    external fun removeRemote(handle: Long, remotePath: String, cancel: Long): Int
    external fun install(
        handle: Long,
        apkPath: String,
        remoteTempPath: String,
        packageName: String?,
        progress: NativeProgress?,
        cancel: Long,
    ): Array<Any?>

    external fun installMultiple(
        handle: Long,
        apkPaths: Array<String>,
        remoteTempPaths: Array<String>,
        packageName: String?,
        progress: NativeProgress?,
        cancel: Long,
    ): Array<Any?>

    external fun openTcpStream(handle: Long, devicePort: Int, cancel: Long): Array<Any?>
    external fun streamWrite(stream: Long, data: ByteArray, cancel: Long): Int
    external fun streamRead(stream: Long, capacity: Int, cancel: Long): Array<Any?>
    external fun streamClose(stream: Long)
    external fun forward(handle: Long, devicePort: Int, localFd: Int, cancel: Long): Int
}

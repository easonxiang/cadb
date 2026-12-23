// SPDX-License-Identifier: MIT
package com.weenas.cadb

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import java.io.Closeable
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * Supplies RSA AUTH material for classic ADB authentication.
 *
 * cadb never stores private keys: the host signs the 20-byte SHA-1
 * challenge directly (PKCS#1 v1.5 DigestInfo, no second hash) and
 * provides the ADB-encoded public key ("<base64> <comment>").
 * Wireless-debugging pairing (SPAKE2/TLS) is not part of this binding;
 * hosts that pair out of band can still use the session APIs.
 * Callbacks run synchronously on the calling (IO) thread.
 */
public interface CadbAuthProvider {
    public fun sign(challenge: ByteArray): ByteArray
    public fun publicKey(): ByteArray
}

/** Transfer progress. Return false from a progress handler to cancel. */
public data class CadbProgress(
    public val completedBytes: Long,
    public val totalBytes: Long,
    public val percent: Int,
)

public typealias CadbProgressHandler = (CadbProgress) -> Boolean

public data class CadbShellResult(
    public val exitCode: Int,
    public val stdout: ByteArray,
    public val stderr: ByteArray,
    public val stdoutTruncated: Boolean,
    public val stderrTruncated: Boolean,
) {
    override fun equals(other: Any?): Boolean =
        other is CadbShellResult &&
            exitCode == other.exitCode &&
            stdout.contentEquals(other.stdout) &&
            stderr.contentEquals(other.stderr) &&
            stdoutTruncated == other.stdoutTruncated &&
            stderrTruncated == other.stderrTruncated

    override fun hashCode(): Int {
        var result = exitCode
        result = 31 * result + stdout.contentHashCode()
        result = 31 * result + stderr.contentHashCode()
        result = 31 * result + stdoutTruncated.hashCode()
        result = 31 * result + stderrTruncated.hashCode()
        return result
    }
}

public data class CadbFileStat(
    public val exists: Boolean,
    public val mode: Int,
    public val size: Long,
    /** Seconds since the Unix epoch. */
    public val modifiedAtEpochSeconds: Long,
)

public data class CadbDirectoryEntry(
    public val name: String,
    public val nameTruncated: Boolean,
    public val mode: Int,
    public val size: Long,
    /** Seconds since the Unix epoch. */
    public val modifiedAtEpochSeconds: Long,
)

public data class CadbInstallResult(
    public val output: String,
    public val outputTruncated: Boolean,
    /** Cleanup failure reported separately from the install result. */
    public val cleanupError: CadbError?,
)

private fun CadbProgressHandler?.toNative(): NativeProgress? =
    this?.let { handler ->
        object : NativeProgress {
            override fun onProgress(
                completedBytes: Long,
                totalBytes: Long,
                percent: Int,
            ): Boolean = handler(CadbProgress(completedBytes, totalBytes, percent))
        }
    }

/**
 * Runs a blocking cadb call on Dispatchers.IO, wiring coroutine
 * cancellation to a cadb cancellation token.
 */
private suspend fun <T> runBlockingCadb(body: (cancel: Long) -> T): T {
    val cancel = CadbNative.createCancel()
    val job = currentCoroutineContext()[kotlinx.coroutines.Job]
    val registration = job?.invokeOnCompletion { cause ->
        if (cause is CancellationException && cancel != 0L) {
            CadbNative.triggerCancel(cancel)
        }
    }
    try {
        val result = withContext(Dispatchers.IO) { body(cancel) }
        currentCoroutineContext().ensureActive()
        return result
    } catch (e: CadbException) {
        if (e.error == CadbError.CANCELLED) {
            currentCoroutineContext().ensureActive()
        }
        throw e
    } finally {
        registration?.dispose()
        if (cancel != 0L) CadbNative.destroyCancel(cancel)
    }
}

/**
 * A connected cadb session to one adbd endpoint.
 *
 * Operations on different streams may run concurrently (the C session
 * demultiplexes up to 64 streams); [close] must not race in-flight
 * operations. After a protocol error or a cancelled/timed-out write,
 * discard the client and reconnect. The built-in transport accepts
 * numeric IPv4/IPv6 hosts only.
 */
public class CadbClient(
    private val host: String,
    private val port: Int = 5555,
    private val timeoutMs: Int = 10_000,
    private val authProvider: CadbAuthProvider? = null,
) : Closeable {
    private val handle = AtomicLong(0)

    init {
        require(host.isNotEmpty() && host.toByteArray(Charsets.UTF_8).size < 256) {
            "host must be non-empty and shorter than 256 bytes"
        }
        require(port in 1..65535) { "port must be in 1..65535" }
        require(timeoutMs > 0) { "timeoutMs must be positive" }
    }

    public companion object {
        public val version: String get() = CadbNative.version()

        /** Binding version; kept in sync with the C core version. */
        public const val VERSION: String = "0.5.0"
    }

    public val isConnected: Boolean
        get() {
            val h = handle.get()
            return h != 0L && CadbNative.isConnected(h)
        }

    public val peerBanner: String?
        get() {
            val h = handle.get()
            return if (h == 0L) null else CadbNative.peerBanner(h)
        }

    private fun requireHandle(): Long {
        val h = handle.get()
        if (h == 0L) throw CadbException(CadbError.IO)
        return h
    }

    public suspend fun connect() {
        val result = runBlockingCadb { cancel ->
            CadbNative.connect(host, port, timeoutMs, authProvider, cancel)
        }
        checkCadb(result[0] as Int)
        val newHandle = result[1] as Long
        val previous = handle.getAndSet(newHandle)
        if (previous != 0L) CadbNative.close(previous)
    }

    override fun close() {
        val h = handle.getAndSet(0)
        if (h != 0L) CadbNative.close(h)
    }

    /** Runs a shell v2 command and reports its exit code and output. */
    public suspend fun shell(
        command: String,
        capacity: Int = 1 shl 20,
    ): CadbShellResult {
        val h = requireHandle()
        val result = runBlockingCadb { cancel ->
            CadbNative.shell(h, command, capacity, cancel)
        }
        checkCadb(result[0] as Int)
        return CadbShellResult(
            exitCode = result[1] as Int,
            stdout = result[2] as ByteArray,
            stderr = result[3] as ByteArray,
            stdoutTruncated = result[4] as Boolean,
            stderrTruncated = result[5] as Boolean,
        )
    }

    /** Opens a service stream, drains its output, and closes it. */
    public suspend fun exec(
        service: String,
        capacity: Int = 1 shl 20,
    ): ByteArray {
        val h = requireHandle()
        val result = runBlockingCadb { cancel ->
            CadbNative.exec(h, service, capacity, cancel)
        }
        checkCadb(result[0] as Int)
        return result[1] as ByteArray
    }

    public suspend fun push(
        localPath: String,
        remotePath: String,
        mode: Int = 0b110100100, // 0644
        progress: CadbProgressHandler? = null,
    ) {
        val h = requireHandle()
        val code = runBlockingCadb { cancel ->
            CadbNative.push(h, localPath, remotePath, mode, progress.toNative(), cancel)
        }
        checkCadb(code)
    }

    public suspend fun pull(
        remotePath: String,
        localPath: String,
        progress: CadbProgressHandler? = null,
    ) {
        val h = requireHandle()
        val code = runBlockingCadb { cancel ->
            CadbNative.pull(h, remotePath, localPath, progress.toNative(), cancel)
        }
        checkCadb(code)
    }

    public suspend fun stat(remotePath: String): CadbFileStat {
        val h = requireHandle()
        val result = runBlockingCadb { cancel ->
            CadbNative.stat(h, remotePath, cancel)
        }
        checkCadb(result[0] as Int)
        return CadbFileStat(
            exists = result[1] as Boolean,
            mode = result[2] as Int,
            size = result[3] as Long,
            modifiedAtEpochSeconds = result[4] as Long,
        )
    }

    public suspend fun list(
        remotePath: String,
        limit: Int = 512,
    ): List<CadbDirectoryEntry> {
        val h = requireHandle()
        val result = runBlockingCadb { cancel ->
            CadbNative.list(h, remotePath, limit, cancel)
        }
        checkCadb(result[0] as Int)
        @Suppress("UNCHECKED_CAST")
        val entries = result[1] as Array<NativeEntry>
        return entries.map { entry ->
            CadbDirectoryEntry(
                name = entry.name,
                nameTruncated = entry.nameTruncated,
                mode = entry.mode,
                size = entry.size,
                modifiedAtEpochSeconds = entry.mtime,
            )
        }
    }

    public suspend fun removeRemote(remotePath: String) {
        val h = requireHandle()
        val code = runBlockingCadb { cancel ->
            CadbNative.removeRemote(h, remotePath, cancel)
        }
        checkCadb(code)
    }

    public suspend fun install(
        apkPath: String,
        remoteTempPath: String = "/data/local/tmp/cadb-install.apk",
        packageName: String? = null,
        progress: CadbProgressHandler? = null,
    ): CadbInstallResult {
        val h = requireHandle()
        val result = runBlockingCadb { cancel ->
            CadbNative.install(
                h, apkPath, remoteTempPath, packageName,
                progress.toNative(), cancel,
            )
        }
        return installResult(result)
    }

    /** Installs a base APK plus config splits in one pm install-multiple. */
    public suspend fun installMultiple(
        apkPaths: List<String>,
        remoteTempPaths: List<String>,
        packageName: String? = null,
        progress: CadbProgressHandler? = null,
    ): CadbInstallResult {
        require(apkPaths.size == remoteTempPaths.size && apkPaths.size in 1..64) {
            "apkPaths and remoteTempPaths must have equal size in 1..64"
        }
        val h = requireHandle()
        val result = runBlockingCadb { cancel ->
            CadbNative.installMultiple(
                h,
                apkPaths.toTypedArray(),
                remoteTempPaths.toTypedArray(),
                packageName,
                progress.toNative(),
                cancel,
            )
        }
        return installResult(result)
    }

    private fun installResult(result: Array<Any?>): CadbInstallResult {
        checkCadb(result[0] as Int)
        val cleanup = result[3] as Int
        return CadbInstallResult(
            output = result[1] as String,
            outputTruncated = result[2] as Boolean,
            cleanupError = if (cleanup == CadbError.OK.code) {
                null
            } else {
                CadbError.fromCode(cleanup)
            },
        )
    }

    /** Opens a stream to a device TCP port ("tcp:<port>"). */
    public suspend fun openTcpStream(devicePort: Int): CadbStream {
        require(devicePort in 1..65535) { "devicePort must be in 1..65535" }
        val h = requireHandle()
        val result = runBlockingCadb { cancel ->
            CadbNative.openTcpStream(h, devicePort, cancel)
        }
        checkCadb(result[0] as Int)
        return CadbStream(result[1] as Long)
    }

    /**
     * Bridges one accepted local socket to a device TCP port until either
     * side closes or the coroutine is cancelled. The local descriptor
     * stays caller-owned and is not closed by cadb. Listening/accepting
     * is the host app's job.
     */
    public suspend fun forward(devicePort: Int, localSocketFd: Int) {
        require(devicePort in 1..65535) { "devicePort must be in 1..65535" }
        val h = requireHandle()
        val code = runBlockingCadb { cancel ->
            CadbNative.forward(h, devicePort, localSocketFd, cancel)
        }
        checkCadb(code)
    }
}

/**
 * One open service/TCP stream. At most one operation may be in flight;
 * close must not race an operation on the same stream.
 */
public class CadbStream internal constructor(
    private val streamHandle: Long,
) : Closeable {
    private val closed = AtomicBoolean(false)

    public suspend fun write(data: ByteArray) {
        val code = runBlockingCadb { cancel ->
            CadbNative.streamWrite(streamHandle, data, cancel)
        }
        checkCadb(code)
    }

    /** Reads up to [capacity] bytes; empty data means the peer closed. */
    public suspend fun read(capacity: Int = 65_536): ByteArray {
        val result = runBlockingCadb { cancel ->
            CadbNative.streamRead(streamHandle, capacity, cancel)
        }
        checkCadb(result[0] as Int)
        return result[1] as ByteArray
    }

    override fun close() {
        if (closed.compareAndSet(false, true)) {
            CadbNative.streamClose(streamHandle)
        }
    }
}

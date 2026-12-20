// SPDX-License-Identifier: MIT
import CCadb
import Foundation

/// Supplies RSA AUTH material for classic ADB authentication.
///
/// cadb never stores private keys: the host signs the 20-byte SHA-1
/// challenge directly (PKCS#1 v1.5 DigestInfo, no second hash) and
/// provides the ADB-encoded public key ("<base64> <comment>").
/// Wireless-debugging pairing (SPAKE2/TLS) is not part of this binding;
/// hosts that pair out of band can still use the resulting session APIs.
public protocol CadbAuthProvider: AnyObject, Sendable {
    func sign(challenge: Data) throws -> Data
    func publicKey() throws -> Data
}

/// Transfer progress. Return false from a progress handler to cancel.
public struct CadbProgress: Sendable {
    public let completedBytes: UInt64
    public let totalBytes: UInt64
    public let percent: UInt32
}

public typealias CadbProgressHandler = @Sendable (CadbProgress) -> Bool

public struct CadbShellResult: Sendable {
    public let exitCode: Int32
    public let stdout: Data
    public let stderr: Data
    public let stdoutTruncated: Bool
    public let stderrTruncated: Bool
}

public struct CadbFileStat: Sendable {
    public let exists: Bool
    public let mode: UInt32
    public let size: UInt64
    public let modifiedAt: Date
}

public struct CadbDirectoryEntry: Sendable {
    public let name: String
    public let nameTruncated: Bool
    public let mode: UInt32
    public let size: UInt64
    public let modifiedAt: Date
}

public struct CadbInstallResult: Sendable {
    public let output: String
    public let outputTruncated: Bool
    /// Cleanup failure reported separately from the install result.
    public let cleanupError: CadbError?
}

private final class AuthBox: @unchecked Sendable {
    let provider: CadbAuthProvider
    init(_ provider: CadbAuthProvider) { self.provider = provider }
}

private final class ProgressBox: @unchecked Sendable {
    let handler: CadbProgressHandler
    init(_ handler: @escaping CadbProgressHandler) { self.handler = handler }
}

private func authSignCallback(
    context: UnsafeMutableRawPointer?,
    challenge: UnsafePointer<UInt8>?,
    challengeLength: Int,
    signature: UnsafeMutablePointer<UInt8>?,
    signatureCapacity: Int,
    outSignatureLength: UnsafeMutablePointer<Int>?
) -> cadb_err_t {
    guard let context, let challenge, let signature, let outSignatureLength else {
        return CADB_ERR_INVALID_ARGUMENT
    }
    let box = Unmanaged<AuthBox>.fromOpaque(context).takeUnretainedValue()
    do {
        let signed = try box.provider.sign(
            challenge: Data(bytes: challenge, count: challengeLength))
        guard signed.count <= signatureCapacity else { return CADB_ERR_NO_MEMORY }
        signed.copyBytes(to: signature, count: signed.count)
        outSignatureLength.pointee = signed.count
        return CADB_OK
    } catch {
        return CADB_ERR_AUTH
    }
}

private func authPublicKeyCallback(
    context: UnsafeMutableRawPointer?,
    publicKey: UnsafeMutablePointer<UInt8>?,
    capacity: Int,
    outPublicKeyLength: UnsafeMutablePointer<Int>?
) -> cadb_err_t {
    guard let context, let publicKey, let outPublicKeyLength else {
        return CADB_ERR_INVALID_ARGUMENT
    }
    let box = Unmanaged<AuthBox>.fromOpaque(context).takeUnretainedValue()
    do {
        let key = try box.provider.publicKey()
        guard key.count <= capacity else { return CADB_ERR_NO_MEMORY }
        key.copyBytes(to: publicKey, count: key.count)
        outPublicKeyLength.pointee = key.count
        return CADB_OK
    } catch {
        return CADB_ERR_AUTH
    }
}

private func progressCallback(
    context: UnsafeMutableRawPointer?,
    progress: UnsafePointer<cadb_progress_t>?
) -> cadb_err_t {
    guard let context, let progress else { return CADB_ERR_INVALID_ARGUMENT }
    let box = Unmanaged<ProgressBox>.fromOpaque(context).takeUnretainedValue()
    let value = CadbProgress(
        completedBytes: progress.pointee.completed_bytes,
        totalBytes: progress.pointee.total_bytes,
        percent: progress.pointee.percent)
    return box.handler(value) ? CADB_OK : CADB_ERR_CANCELLED
}

private func taskProgressCallback(
    context: UnsafeMutableRawPointer?,
    taskID: UInt64,
    progress: UnsafePointer<cadb_progress_t>?
) -> cadb_err_t {
    progressCallback(context: context, progress: progress)
}

private final class CancelBox: @unchecked Sendable {
    private let lock = NSLock()
    private var token: OpaquePointer?
    private var cancelled = false

    func set(_ token: OpaquePointer?) {
        lock.lock()
        self.token = token
        let cancelled = self.cancelled
        lock.unlock()
        if cancelled, let token { cadb_cancel_trigger(token) }
    }

    func trigger() {
        lock.lock()
        cancelled = true
        let token = self.token
        lock.unlock()
        if let token { cadb_cancel_trigger(token) }
    }
}

/// Runs a blocking cadb call on a background queue, wiring Swift task
/// cancellation to a cadb cancellation token.
private final class BodyBox<T>: @unchecked Sendable {
    let body: (OpaquePointer?) throws -> T
    init(_ body: @escaping (OpaquePointer?) throws -> T) { self.body = body }
}

private func runBlocking<T: Sendable>(
    _ body: @escaping (OpaquePointer?) throws -> T
) async throws -> T {
    let box = CancelBox()
    let bodyBox = BodyBox(body)
    return try await withTaskCancellationHandler {
        try await withCheckedThrowingContinuation { continuation in
            DispatchQueue.global(qos: .userInitiated).async {
                var token: OpaquePointer?
                _ = cadb_cancel_create(&token)
                box.set(token)
                defer {
                    box.set(nil)
                    if let token { cadb_cancel_destroy(token) }
                }
                do {
                    continuation.resume(returning: try bodyBox.body(token))
                } catch {
                    continuation.resume(throwing: error)
                }
            }
        }
    } onCancel: {
        box.trigger()
    }
}

/// A connected cadb session to one adbd endpoint.
///
/// Operations on different streams may run concurrently (the C session
/// demultiplexes up to 64 streams); `close()` must not race in-flight
/// operations. After a protocol error or a cancelled/timed-out write,
/// discard the client and reconnect. The built-in transport accepts
/// numeric IPv4/IPv6 hosts only.
public final class CadbClient: @unchecked Sendable {
    public static var version: String { String(cString: cadb_version_string()) }

    private let host: String
    private let port: UInt16
    private let timeoutMs: UInt32
    private let authBox: AuthBox?

    private let lock = NSLock()
    private var net: OpaquePointer?
    private var socketHandle: Int = -1
    private var session: OpaquePointer?

    public init(
        host: String,
        port: UInt16 = 5555,
        timeoutMs: UInt32 = 10_000,
        authProvider: CadbAuthProvider? = nil
    ) throws {
        guard !host.isEmpty, host.utf8.count < 256 else {
            throw CadbError.invalidArgument
        }
        self.host = host
        self.port = port
        self.timeoutMs = timeoutMs
        self.authBox = authProvider.map(AuthBox.init)
    }

    deinit { close() }

    public var isConnected: Bool {
        lock.lock()
        defer { lock.unlock() }
        guard let session else { return false }
        return cadb_is_connected(session)
    }

    public var peerBanner: String? {
        lock.lock()
        defer { lock.unlock() }
        guard let session, let banner = cadb_get_peer_banner(session) else { return nil }
        return String(cString: banner)
    }

    private func requireSession() throws -> OpaquePointer {
        lock.lock()
        defer { lock.unlock() }
        guard let session else { throw CadbError.io }
        return session
    }

    public func connect() async throws {
        let host = self.host
        let port = self.port
        let timeoutMs = self.timeoutMs
        let authBox = self.authBox
        struct Handles: @unchecked Sendable {
            let net: OpaquePointer
            let socket: Int
            let session: OpaquePointer
        }
        let handles: Handles = try await runBlocking { cancel in
                var netConfig = cadb_net_config_t()
                netConfig.default_timeout_ms = timeoutMs
                var net: OpaquePointer?
                try cadb_net_create(&netConfig, &net).check()
                guard let net else { throw CadbError.internal }

                var endpoint = cadb_endpoint_t()
                endpoint.port = port
                let hostBytes = Array(host.utf8)
                withUnsafeMutableBytes(of: &endpoint.host) { buffer in
                    buffer.copyBytes(from: hostBytes)
                    buffer[hostBytes.count] = 0
                }
                var socket: Int = -1
                do {
                    try cadb_net_connect(net, &endpoint, timeoutMs, cancel, &socket).check()
                } catch {
                    cadb_net_destroy(net)
                    throw error
                }

                var config = cadb_config_t()
                config.net = net
                config.socket_handle = socket
                config.timeout_ms = timeoutMs
                if let authBox {
                    config.auth.context = Unmanaged.passUnretained(authBox).toOpaque()
                    config.auth.sign = authSignCallback
                    config.auth.get_public_key = authPublicKeyCallback
                }
                var session: OpaquePointer?
                do {
                    try cadb_create(&config, &session).check()
                    guard let session else { throw CadbError.internal }
                    try cadb_connect(session, cancel).check()
                } catch {
                    if let session { cadb_destroy(session) }
                    cadb_net_close(net, socket)
                    cadb_net_destroy(net)
                    throw error
                }
                return Handles(net: net, socket: socket, session: session!)
            }
        lock.lock()
        net = handles.net
        socketHandle = handles.socket
        session = handles.session
        lock.unlock()
    }

    public func close() {
        lock.lock()
        let session = self.session
        let net = self.net
        let socket = socketHandle
        self.session = nil
        self.net = nil
        socketHandle = -1
        lock.unlock()
        if let session { cadb_destroy(session) }
        if let net {
            if socket != -1 { cadb_net_close(net, socket) }
            cadb_net_destroy(net)
        }
    }

    /// Runs a shell v2 command and reports its exit code and output.
    /// Output beyond `capacity` per stream is drained and flagged truncated.
    public func shell(_ command: String, capacity: Int = 1 << 20) async throws -> CadbShellResult {
        let session = try requireSession()
        return try await runBlocking { cancel in
            var stdout = [UInt8](repeating: 0, count: capacity)
            var stderr = [UInt8](repeating: 0, count: capacity)
            var result = cadb_shell_v2_result_t()
            try command.withCString { commandPtr in
                try stdout.withUnsafeMutableBufferPointer { outBuf in
                    try stderr.withUnsafeMutableBufferPointer { errBuf in
                        try cadb_exec_shell_v2(
                            session, commandPtr,
                            outBuf.baseAddress, capacity,
                            errBuf.baseAddress, capacity,
                            &result, cancel
                        ).check()
                    }
                }
            }
            return CadbShellResult(
                exitCode: result.exit_code,
                stdout: Data(stdout.prefix(result.stdout_length)),
                stderr: Data(stderr.prefix(result.stderr_length)),
                stdoutTruncated: result.stdout_truncated,
                stderrTruncated: result.stderr_truncated)
        }
    }

    /// Opens a service stream, drains its output, and closes it.
    public func exec(service: String, capacity: Int = 1 << 20) async throws -> Data {
        let session = try requireSession()
        return try await runBlocking { cancel in
            var buffer = [UInt8](repeating: 0, count: capacity)
            var length = 0
            try service.withCString { servicePtr in
                try buffer.withUnsafeMutableBufferPointer { buf in
                    try cadb_exec(session, servicePtr, buf.baseAddress, capacity,
                                  &length, cancel).check()
                }
            }
            return Data(buffer.prefix(length))
        }
    }

    private func withSync<T: Sendable>(
        progress: CadbProgressHandler?,
        _ body: @escaping (OpaquePointer, OpaquePointer?) throws -> T
    ) async throws -> T {
        let session = try requireSession()
        return try await runBlocking { cancel in
            let box = progress.map(ProgressBox.init)
            var config = cadb_sync_config_t()
            config.adb = session
            if let box {
                config.progress = progressCallback
                config.progress_context = Unmanaged.passUnretained(box).toOpaque()
            }
            var sync: OpaquePointer?
            try cadb_sync_create(&config, &sync).check()
            guard let sync else { throw CadbError.internal }
            defer { cadb_sync_destroy(sync) }
            return try body(sync, cancel)
        }
    }

    public func push(
        localPath: String,
        remotePath: String,
        mode: UInt32 = 0o644,
        progress: CadbProgressHandler? = nil
    ) async throws {
        _ = try await withSync(progress: progress) { sync, cancel -> Bool in
            try localPath.withCString { local in
                try remotePath.withCString { remote in
                    try cadb_sync_push_file(sync, local, remote, mode, cancel).check()
                }
            }
            return true
        }
    }

    public func pull(
        remotePath: String,
        localPath: String,
        progress: CadbProgressHandler? = nil
    ) async throws {
        _ = try await withSync(progress: progress) { sync, cancel -> Bool in
            try remotePath.withCString { remote in
                try localPath.withCString { local in
                    try cadb_sync_pull_file(sync, remote, local, cancel).check()
                }
            }
            return true
        }
    }

    public func stat(remotePath: String) async throws -> CadbFileStat {
        try await withSync(progress: nil) { sync, cancel in
            var stat = cadb_sync_stat_t()
            try remotePath.withCString { remote in
                try cadb_sync_stat(sync, remote, &stat, cancel).check()
            }
            return CadbFileStat(
                exists: stat.exists,
                mode: stat.mode,
                size: stat.size,
                modifiedAt: Date(timeIntervalSince1970: TimeInterval(stat.mtime)))
        }
    }

    public func list(remotePath: String, limit: Int = 512) async throws -> [CadbDirectoryEntry] {
        try await withSync(progress: nil) { sync, cancel in
            var entries = [cadb_sync_entry_t](repeating: cadb_sync_entry_t(), count: limit)
            var count = 0
            var truncated = false
            try remotePath.withCString { remote in
                try entries.withUnsafeMutableBufferPointer { buf in
                    try cadb_sync_list(sync, remote, buf.baseAddress, limit,
                                       &count, &truncated, cancel).check()
                }
            }
            return entries.prefix(count).map { entry in
                var entry = entry
                let name = withUnsafeBytes(of: &entry.name) { raw in
                    String(decoding: raw.prefix(entry.name_length), as: UTF8.self)
                }
                return CadbDirectoryEntry(
                    name: name,
                    nameTruncated: entry.name_truncated,
                    mode: entry.mode,
                    size: entry.size,
                    modifiedAt: Date(timeIntervalSince1970: TimeInterval(entry.mtime)))
            }
        }
    }

    public func removeRemote(remotePath: String) async throws {
        _ = try await withSync(progress: nil) { sync, cancel -> Bool in
            try remotePath.withCString { remote in
                try cadb_sync_remove_remote(sync, remote, cancel).check()
            }
            return true
        }
    }

    private func withRunner<T: Sendable>(
        progress: CadbProgressHandler?,
        _ body: @escaping (OpaquePointer, OpaquePointer?) throws -> T
    ) async throws -> T {
        let session = try requireSession()
        return try await runBlocking { cancel in
            var syncConfig = cadb_sync_config_t()
            syncConfig.adb = session
            var sync: OpaquePointer?
            try cadb_sync_create(&syncConfig, &sync).check()
            guard let sync else { throw CadbError.internal }
            defer { cadb_sync_destroy(sync) }

            let box = progress.map(ProgressBox.init)
            var config = cadb_task_config_t()
            config.adb = session
            config.sync = sync
            if let box {
                config.progress = taskProgressCallback
                config.progress_context = Unmanaged.passUnretained(box).toOpaque()
            }
            var runner: OpaquePointer?
            try cadb_task_runner_create(&config, &runner).check()
            guard let runner else { throw CadbError.internal }
            defer { cadb_task_runner_destroy(runner) }
            return try body(runner, cancel)
        }
    }

    public func install(
        apkPath: String,
        remoteTempPath: String = "/data/local/tmp/cadb-install.apk",
        packageName: String? = nil,
        progress: CadbProgressHandler? = nil
    ) async throws -> CadbInstallResult {
        try await withRunner(progress: progress) { runner, cancel in
            var output = [CChar](repeating: 0, count: 65_536)
            var outputLength = 0
            var outputTruncated = false
            var task = cadb_task_info_t()
            try apkPath.withCString { apk in
                try remoteTempPath.withCString { remote in
                    try withOptionalCString(packageName) { package in
                        try output.withUnsafeMutableBufferPointer { buf in
                            try withUnsafeMutablePointer(to: &outputLength) { lengthPtr in
                                try withUnsafeMutablePointer(to: &outputTruncated) { truncatedPtr in
                                    var request = cadb_install_apk_request_t()
                                    request.local_apk_path = apk
                                    request.remote_temp_path = remote
                                    request.package_name = package
                                    request.install_output = buf.baseAddress
                                    request.install_output_capacity = buf.count
                                    request.install_output_length = lengthPtr
                                    request.install_output_truncated = truncatedPtr
                                    try cadb_task_install_apk(runner, &request, cancel, &task).check()
                                }
                            }
                        }
                    }
                }
            }
            return CadbInstallResult(
                output: String(cString: output),
                outputTruncated: outputTruncated,
                cleanupError: task.cleanup_result == CADB_OK
                    ? nil : CadbError(task.cleanup_result))
        }
    }

    /// Installs a base APK plus config splits in one pm install-multiple.
    public func installMultiple(
        apkPaths: [String],
        remoteTempPaths: [String],
        packageName: String? = nil,
        progress: CadbProgressHandler? = nil
    ) async throws -> CadbInstallResult {
        guard apkPaths.count == remoteTempPaths.count,
              (1...64).contains(apkPaths.count) else {
            throw CadbError.invalidArgument
        }
        return try await withRunner(progress: progress) { runner, cancel in
            let localPtrs: [UnsafePointer<CChar>?] = apkPaths.map { UnsafePointer(strdup($0)) }
            let remotePtrs: [UnsafePointer<CChar>?] = remoteTempPaths.map { UnsafePointer(strdup($0)) }
            defer {
                localPtrs.forEach { free(UnsafeMutableRawPointer(mutating: $0)) }
                remotePtrs.forEach { free(UnsafeMutableRawPointer(mutating: $0)) }
            }
            var output = [CChar](repeating: 0, count: 65_536)
            var outputLength = 0
            var outputTruncated = false
            var task = cadb_task_info_t()
            try withOptionalCString(packageName) { package in
                try output.withUnsafeMutableBufferPointer { buf in
                    try localPtrs.withUnsafeBufferPointer { localBuf in
                        try remotePtrs.withUnsafeBufferPointer { remoteBuf in
                            try withUnsafeMutablePointer(to: &outputLength) { lengthPtr in
                                try withUnsafeMutablePointer(to: &outputTruncated) { truncatedPtr in
                                    var request = cadb_install_multiple_request_t()
                                    request.local_apk_paths = localBuf.baseAddress
                                    request.remote_temp_paths = remoteBuf.baseAddress
                                    request.apk_count = apkPaths.count
                                    request.package_name = package
                                    request.install_output = buf.baseAddress
                                    request.install_output_capacity = buf.count
                                    request.install_output_length = lengthPtr
                                    request.install_output_truncated = truncatedPtr
                                    try cadb_task_install_multiple(runner, &request, cancel, &task).check()
                                }
                            }
                        }
                    }
                }
            }
            return CadbInstallResult(
                output: String(cString: output),
                outputTruncated: outputTruncated,
                cleanupError: task.cleanup_result == CADB_OK
                    ? nil : CadbError(task.cleanup_result))
        }
    }

    /// Opens a stream to a device TCP port ("tcp:<port>").
    public func openTCPStream(devicePort: UInt16) async throws -> CadbStream {
        let session = try requireSession()
        let stream: StreamHandle = try await runBlocking { cancel in
            var stream: OpaquePointer?
            try cadb_open_tcp_stream(session, devicePort, cancel, &stream).check()
            guard let stream else { throw CadbError.internal }
            return StreamHandle(stream)
        }
        return CadbStream(handle: stream, client: self)
    }

    /// Bridges one accepted local socket to a device TCP port until either
    /// side closes or the task is cancelled. The local descriptor stays
    /// caller-owned and is not closed by cadb. Listening/accepting is the
    /// host app's job.
    public func forward(devicePort: UInt16, localSocketFD: Int32) async throws {
        let session = try requireSession()
        lock.lock()
        let net = self.net
        lock.unlock()
        guard let net else { throw CadbError.io }
        _ = try await runBlocking { cancel -> Bool in
            var config = cadb_tcp_forward_config_t()
            config.adb = session
            config.device_port = devicePort
            try cadb_tcp_forward(&config, net, Int(localSocketFD), cancel, nil).check()
            return true
        }
    }
}

private func withOptionalCString<T>(
    _ string: String?,
    _ body: (UnsafePointer<CChar>?) throws -> T
) throws -> T {
    if let string {
        return try string.withCString { try body($0) }
    }
    return try body(nil)
}

final class StreamHandle: @unchecked Sendable {
    let pointer: OpaquePointer
    init(_ pointer: OpaquePointer) { self.pointer = pointer }
}

/// One open service/TCP stream. At most one operation may be in flight;
/// close must not race an operation on the same stream.
public final class CadbStream: @unchecked Sendable {
    private let handle: StreamHandle
    private let client: CadbClient
    private let lock = NSLock()
    private var closed = false

    init(handle: StreamHandle, client: CadbClient) {
        self.handle = handle
        self.client = client
    }

    deinit { close() }

    public func write(_ data: Data) async throws {
        let pointer = handle.pointer
        _ = try await runBlocking { cancel -> Bool in
            try data.withUnsafeBytes { raw in
                try cadb_stream_write(
                    pointer,
                    raw.baseAddress?.assumingMemoryBound(to: UInt8.self),
                    data.count, cancel
                ).check()
            }
            return true
        }
    }

    /// Reads up to `capacity` bytes; empty data means the peer closed.
    public func read(capacity: Int = 65_536) async throws -> Data {
        let pointer = handle.pointer
        return try await runBlocking { cancel in
            var buffer = [UInt8](repeating: 0, count: capacity)
            var read = 0
            try buffer.withUnsafeMutableBufferPointer { buf in
                try cadb_stream_read(pointer, buf.baseAddress, capacity, &read, cancel).check()
            }
            return Data(buffer.prefix(read))
        }
    }

    public func close() {
        lock.lock()
        let wasClosed = closed
        closed = true
        lock.unlock()
        if !wasClosed { cadb_stream_close(handle.pointer) }
        _ = client
    }
}

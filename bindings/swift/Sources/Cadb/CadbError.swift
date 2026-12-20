// SPDX-License-Identifier: MIT
import CCadb
import Foundation

/// Error returned by cadb operations, wrapping a `cadb_err_t` code.
public struct CadbError: Error, Equatable, Sendable, CustomStringConvertible {
    /// Raw `cadb_err_t` value.
    public let code: Int32

    public init(code: Int32) {
        self.code = code
    }

    init(_ err: cadb_err_t) {
        self.code = Int32(err.rawValue)
    }

    /// Static identifier from the C library, e.g. "CADB_ERR_TIMEOUT".
    public var name: String {
        String(cString: cadb_err_str(cadb_err_t(rawValue: UInt32(bitPattern: code))))
    }

    public var description: String { "\(name) (\(code))" }

    public static let invalidArgument = CadbError(CADB_ERR_INVALID_ARGUMENT)
    public static let noMemory = CadbError(CADB_ERR_NO_MEMORY)
    public static let io = CadbError(CADB_ERR_IO)
    public static let timeout = CadbError(CADB_ERR_TIMEOUT)
    public static let cancelled = CadbError(CADB_ERR_CANCELLED)
    public static let `protocol` = CadbError(CADB_ERR_PROTOCOL)
    public static let auth = CadbError(CADB_ERR_AUTH)
    public static let notSupported = CadbError(CADB_ERR_NOT_SUPPORTED)
    public static let install = CadbError(CADB_ERR_INSTALL)
    public static let `internal` = CadbError(CADB_ERR_INTERNAL)
    public static let commandFailed = CadbError(CADB_ERR_COMMAND_FAILED)
    public static let busy = CadbError(CADB_ERR_BUSY)
    public static let permissionDenied = CadbError(CADB_ERR_PERMISSION_DENIED)
}

extension cadb_err_t {
    /// Throws `CadbError` unless the code is `CADB_OK`.
    func check() throws {
        if self != CADB_OK { throw CadbError(self) }
    }
}

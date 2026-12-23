// SPDX-License-Identifier: MIT
import XCTest
@testable import Cadb

final class CadbTests: XCTestCase {
    func testVersionIsAligned() {
        XCTAssertEqual(CadbClient.version, "0.5.0")
    }

    func testErrorNames() {
        XCTAssertEqual(CadbError.timeout.name, "CADB_ERR_TIMEOUT")
        XCTAssertEqual(CadbError.invalidArgument.code, 1)
        XCTAssertNotEqual(CadbError.io, CadbError.auth)
    }

    func testInvalidHostRejected() {
        XCTAssertThrowsError(try CadbClient(host: "")) { error in
            XCTAssertEqual(error as? CadbError, .invalidArgument)
        }
        XCTAssertThrowsError(try CadbClient(host: String(repeating: "a", count: 256)))
    }

    func testConnectToClosedLoopbackPortThrows() async {
        // Bind then release an ephemeral port so nothing listens on it.
        // A dropped SYN may surface as timeout instead of io; either is a
        // CadbError, never a hang or a success.
        let client = try! CadbClient(host: "127.0.0.1", port: 1, timeoutMs: 2_000)
        do {
            try await client.connect()
            XCTFail("connect to a closed port must throw")
        } catch let error as CadbError {
            XCTAssertTrue(error == .io || error == .timeout, "unexpected \(error)")
        } catch {
            XCTFail("unexpected error type: \(error)")
        }
        XCTAssertFalse(client.isConnected)
    }

    func testOperationsBeforeConnectThrow() async {
        let client = try! CadbClient(host: "127.0.0.1")
        do {
            _ = try await client.shell("echo hi")
            XCTFail("shell before connect must throw")
        } catch let error as CadbError {
            XCTAssertEqual(error, .io)
        } catch {
            XCTFail("unexpected error type: \(error)")
        }
    }

    func testInstallMultipleCountValidation() async {
        let client = try! CadbClient(host: "127.0.0.1")
        do {
            _ = try await client.installMultiple(apkPaths: [], remoteTempPaths: [])
            XCTFail("empty installMultiple must throw")
        } catch let error as CadbError {
            XCTAssertEqual(error, .invalidArgument)
        } catch {
            XCTFail("unexpected error type: \(error)")
        }
    }
}

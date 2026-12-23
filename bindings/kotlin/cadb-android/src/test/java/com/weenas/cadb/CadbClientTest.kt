// SPDX-License-Identifier: MIT
package com.weenas.cadb

import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Test

/**
 * JVM unit tests for the pure-Kotlin surface. Native calls are covered
 * by the CI AAR build plus on-device use in the host app; these tests
 * must not load libcadb_jni.
 */
class CadbClientTest {
    @Test
    fun versionConstantMatchesCore() {
        assertEquals("0.5.0", CadbClient.VERSION)
    }

    @Test
    fun errorMapping() {
        assertEquals(CadbError.OK, CadbError.fromCode(0))
        assertEquals(CadbError.TIMEOUT, CadbError.fromCode(4))
        assertEquals(CadbError.PERMISSION_DENIED, CadbError.fromCode(13))
        assertEquals(CadbError.INTERNAL, CadbError.fromCode(999))
    }

    @Test
    fun checkCadbThrows() {
        checkCadb(0)
        val e = assertThrows(CadbException::class.java) { checkCadb(3) }
        assertEquals(CadbError.IO, e.error)
    }

    @Test
    fun invalidHostRejected() {
        assertThrows(IllegalArgumentException::class.java) {
            CadbClient(host = "")
        }
        assertThrows(IllegalArgumentException::class.java) {
            CadbClient(host = "x".repeat(256))
        }
        assertThrows(IllegalArgumentException::class.java) {
            CadbClient(host = "127.0.0.1", port = 0)
        }
    }

    @Test
    fun installMultipleCountValidatedBeforeNative(): Unit = runBlocking {
        val client = CadbClient(host = "127.0.0.1")
        assertThrows(IllegalArgumentException::class.java) {
            runBlocking {
                client.installMultiple(emptyList(), emptyList())
            }
        }
        assertThrows(IllegalArgumentException::class.java) {
            runBlocking {
                client.installMultiple(listOf("a.apk"), emptyList())
            }
        }
        assertThrows(IllegalArgumentException::class.java) {
            runBlocking {
                client.installMultiple(
                    List(65) { "a$it.apk" },
                    List(65) { "/data/local/tmp/a$it.apk" },
                )
            }
        }
    }

    @Test
    fun notConnectedOperationsThrow(): Unit = runBlocking {
        val client = CadbClient(host = "127.0.0.1")
        assertEquals(false, client.isConnected)
        assertEquals(null, client.peerBanner)
        val e = assertThrows(CadbException::class.java) {
            runBlocking { client.shell("id") }
        }
        assertEquals(CadbError.IO, e.error)
        client.close()
    }
}

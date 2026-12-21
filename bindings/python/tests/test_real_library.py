# SPDX-License-Identifier: MIT
"""Smoke tests against a real libcadb shared library.

Skipped unless CADB_LIBRARY points at a built libcadb. No device is
needed: version/error symbols resolve, and connecting to a closed
loopback port fails with a CadbError instead of crashing.
"""

import os
import socket
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "src"))

import cadb
from cadb import CadbClient, CadbError, CancelToken


@unittest.skipUnless(
    os.environ.get("CADB_LIBRARY"), "CADB_LIBRARY not set; skipping real-library smoke test"
)
class RealLibraryTest(unittest.TestCase):
    def test_version_and_cancel(self):
        version = CadbClient.library_version()
        self.assertRegex(version, r"^\d+\.\d+\.\d+$")
        with CancelToken() as token:
            self.assertFalse(token.is_triggered)
            token.trigger()
            self.assertTrue(token.is_triggered)

    def test_connect_to_closed_port_raises(self):
        sock = socket.socket()
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
        sock.close()
        client = CadbClient("127.0.0.1", port=port, timeout_ms=2000)
        with self.assertRaises(CadbError):
            client.connect()
        client.close()  # idempotent after a failed connect


if __name__ == "__main__":
    unittest.main()

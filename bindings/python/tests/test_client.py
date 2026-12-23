# SPDX-License-Identifier: MIT
"""Unit tests for the cadb Python binding.

A fake libcadb (plain Python callables with the C signatures) stands
in for the shared library, so these tests need no device and no native
build. ``test_real_library.py`` covers the real shared library when
``CADB_LIBRARY`` points at one.
"""

import ctypes
import os
import sys
import unittest

sys.path.insert(
    0, os.path.join(os.path.dirname(__file__), "..", "src")
)

import cadb
from cadb import CadbClient, CadbError, CancelToken, ErrorCode


class FakeLibrary:
    """Records calls and fills out-parameters like libcadb would.

    ``ctypes.byref`` arguments expose the wrapped object as ``_obj``;
    the fake writes through it exactly where C would write through
    the pointer.
    """

    def __init__(self):
        self.calls = []
        self.next_handle = 0x1000
        self.fail = {}  # function name -> error code to return
        self.shell_stdout = b"Pixel\n"
        self.shell_stderr = b""
        self.shell_exit = 0
        self.exec_output = b"OKAY"
        self.connected = False
        self.progress_seen = []
        self.auth_config = None
        self.install_output = b"Success\n"
        self.cleanup_result = 0
        self.cancel_triggered = False

    def _handle(self):
        self.next_handle += 0x10
        return self.next_handle

    def _result(self, name):
        self.calls.append(name)
        return self.fail.get(name, 0)

    # version / errors
    def cadb_version_string(self):
        return b"0.5.0"

    def cadb_version_number(self):
        return (0 << 16) | (4 << 8) | 0

    def cadb_err_str(self, code):
        return b"CADB_ERR_IO" if code == 3 else b"CADB_OK"

    # cancel
    def cadb_cancel_create(self, out):
        out._obj.value = self._handle()
        return self._result("cadb_cancel_create")

    def cadb_cancel_destroy(self, handle):
        self.calls.append("cadb_cancel_destroy")

    def cadb_cancel_trigger(self, handle):
        self.cancel_triggered = True

    def cadb_cancel_reset(self, handle):
        self.cancel_triggered = False

    def cadb_cancel_is_triggered(self, handle):
        return self.cancel_triggered

    # net / session
    def cadb_net_create(self, config, out):
        out._obj.value = self._handle()
        return self._result("cadb_net_create")

    def cadb_net_destroy(self, net):
        self.calls.append("cadb_net_destroy")

    def cadb_net_connect(self, net, endpoint, timeout_ms, cancel, out_socket):
        self.endpoint = (endpoint._obj.host, endpoint._obj.port)
        out_socket._obj.value = 42
        return self._result("cadb_net_connect")

    def cadb_net_close(self, net, socket):
        self.calls.append(("cadb_net_close", socket))

    def cadb_create(self, config, out):
        self.auth_config = config._obj.auth
        self.socket_handle = config._obj.socket_handle
        out._obj.value = self._handle()
        return self._result("cadb_create")

    def cadb_destroy(self, session):
        self.calls.append("cadb_destroy")
        self.connected = False

    def cadb_connect(self, session, cancel):
        code = self._result("cadb_connect")
        self.connected = code == 0
        return code

    def cadb_is_connected(self, session):
        return self.connected

    def cadb_get_max_payload(self, session):
        return 1024 * 1024

    def cadb_get_peer_banner(self, session):
        return b"device::features=shell_v2,cmd"

    # exec / shell
    def cadb_exec(self, session, service, buffer, capacity, out_length, cancel):
        self.service = service
        data = self.exec_output[:capacity]
        if data:
            ctypes.memmove(buffer, data, len(data))
        out_length._obj.value = len(data)
        return self._result("cadb_exec")

    def cadb_exec_shell_v2(
        self, session, command, out_buf, out_cap, err_buf, err_cap, result, cancel
    ):
        self.command = command
        stdout = self.shell_stdout[:out_cap]
        stderr = self.shell_stderr[:err_cap]
        if stdout:
            ctypes.memmove(out_buf, stdout, len(stdout))
        if stderr:
            ctypes.memmove(err_buf, stderr, len(stderr))
        result._obj.exit_code = self.shell_exit
        result._obj.stdout_length = len(stdout)
        result._obj.stderr_length = len(stderr)
        result._obj.stdout_total_bytes = len(self.shell_stdout)
        result._obj.stderr_total_bytes = len(self.shell_stderr)
        result._obj.stdout_truncated = len(self.shell_stdout) > out_cap
        result._obj.stderr_truncated = len(self.shell_stderr) > err_cap
        return self._result("cadb_exec_shell_v2")

    # sync
    def cadb_sync_create(self, config, out):
        self.sync_progress = config._obj.progress
        out._obj.value = self._handle()
        return self._result("cadb_sync_create")

    def cadb_sync_destroy(self, sync):
        self.calls.append("cadb_sync_destroy")

    def _emit_progress(self, callback, task=False):
        if not callback:
            return 0
        from cadb._ffi import ProgressStruct

        progress = ProgressStruct(completed_bytes=5, total_bytes=10, percent=50)
        if task:
            return callback(None, 7, ctypes.byref(progress))
        return callback(None, ctypes.byref(progress))

    def cadb_sync_push_file(self, sync, local, remote, mode, cancel):
        self.push_args = (local, remote, mode)
        code = self._emit_progress(self.sync_progress)
        if code != 0:
            return code
        return self._result("cadb_sync_push_file")

    def cadb_sync_pull_file(self, sync, remote, local, cancel):
        self.pull_args = (remote, local)
        return self._result("cadb_sync_pull_file")

    def cadb_sync_stat(self, sync, remote, out_stat, cancel):
        out_stat._obj.mode = 0o100644
        out_stat._obj.size = 123
        out_stat._obj.mtime = 1700000000
        out_stat._obj.exists = True
        return self._result("cadb_sync_stat")

    def cadb_sync_list(self, sync, remote, entries, capacity, out_count, out_trunc, cancel):
        names = [b"a.txt", b"b.apk"]
        count = min(len(names), capacity)
        for index in range(count):
            entry = entries[index]
            entry.name = names[index]
            entry.name_length = len(names[index])
            entry.mode = 0o100644
            entry.size = 10 + index
            entry.mtime = 1700000000
        out_count._obj.value = count
        out_trunc._obj.value = len(names) > capacity
        return self._result("cadb_sync_list")

    def cadb_sync_remove_remote(self, sync, remote, cancel):
        self.removed = remote
        return self._result("cadb_sync_remove_remote")

    # task / install
    def cadb_task_runner_create(self, config, out):
        self.task_progress = config._obj.progress
        out._obj.value = self._handle()
        return self._result("cadb_task_runner_create")

    def cadb_task_runner_destroy(self, runner):
        self.calls.append("cadb_task_runner_destroy")

    def _fill_install(self, request, task):
        output = self.install_output[: request._obj.install_output_capacity]
        ctypes.memmove(request._obj.install_output, output, len(output))
        request._obj.install_output_length[0] = len(output)
        request._obj.install_output_truncated[0] = False
        task._obj.cleanup_result = self.cleanup_result

    def cadb_task_install_apk(self, runner, request, cancel, task):
        self.install_args = (
            request._obj.local_apk_path,
            request._obj.remote_temp_path,
            request._obj.package_name,
        )
        code = self._emit_progress(self.task_progress, task=True)
        if code != 0:
            return code
        self._fill_install(request, task)
        return self._result("cadb_task_install_apk")

    def cadb_task_install_multiple(self, runner, request, cancel, task):
        count = request._obj.apk_count
        self.install_multiple_args = (
            [request._obj.local_apk_paths[i] for i in range(count)],
            [request._obj.remote_temp_paths[i] for i in range(count)],
        )
        self._fill_install(request, task)
        return self._result("cadb_task_install_multiple")


class ClientTest(unittest.TestCase):
    def setUp(self):
        self.lib = FakeLibrary()
        self.client = CadbClient("192.168.1.50", library=self.lib)

    def connect(self):
        self.client.connect()
        self.addCleanup(self.client.close)

    def test_validation(self):
        with self.assertRaises(ValueError):
            CadbClient("", library=self.lib)
        with self.assertRaises(ValueError):
            CadbClient("192.168.1.50", port=0, library=self.lib)
        with self.assertRaises(ValueError):
            CadbClient("192.168.1.50", port=70000, library=self.lib)

    def test_connect_shell_exec(self):
        self.connect()
        self.assertEqual(self.lib.endpoint, (b"192.168.1.50", 5555))
        self.assertEqual(self.lib.socket_handle, 42)
        self.assertTrue(self.client.is_connected)
        self.assertIn("shell_v2", self.client.peer_banner)
        self.assertEqual(self.client.max_payload, 1024 * 1024)

        result = self.client.shell("getprop ro.product.model")
        self.assertEqual(self.lib.command, b"getprop ro.product.model")
        self.assertEqual(result.exit_code, 0)
        self.assertEqual(result.stdout_text, "Pixel\n")
        self.assertFalse(result.stdout_truncated)

        self.assertEqual(self.client.exec("shell:echo hi"), b"OKAY")
        self.assertEqual(self.lib.service, b"shell:echo hi")

    def test_shell_truncation_and_exit_code(self):
        self.lib.shell_stdout = b"0123456789"
        self.lib.shell_exit = 3
        self.connect()
        result = self.client.shell("cmd", capacity=4)
        self.assertEqual(result.stdout, b"0123")
        self.assertTrue(result.stdout_truncated)
        self.assertEqual(result.exit_code, 3)

    def test_not_connected_and_double_connect(self):
        with self.assertRaises(CadbError) as ctx:
            self.client.shell("id")
        self.assertEqual(ctx.exception.code, ErrorCode.IO)
        self.connect()
        with self.assertRaises(CadbError) as ctx:
            self.client.connect()
        self.assertEqual(ctx.exception.code, ErrorCode.BUSY)

    def test_connect_failure_cleans_up(self):
        self.lib.fail["cadb_connect"] = int(ErrorCode.AUTH)
        with self.assertRaises(CadbError) as ctx:
            self.client.connect()
        self.assertEqual(ctx.exception.code, ErrorCode.AUTH)
        self.assertIn("cadb_destroy", self.lib.calls)
        self.assertIn(("cadb_net_close", 42), self.lib.calls)
        self.assertIn("cadb_net_destroy", self.lib.calls)
        self.assertFalse(self.client.is_connected)

    def test_push_pull_stat_list_remove(self):
        self.connect()
        seen = []
        self.client.push(
            "/tmp/app.apk",
            "/data/local/tmp/app.apk",
            progress=lambda p: seen.append(p) or True,
        )
        self.assertEqual(
            self.lib.push_args,
            (b"/tmp/app.apk", b"/data/local/tmp/app.apk", 0o644),
        )
        self.assertEqual(seen[0].percent, 50)
        self.assertEqual(seen[0].completed_bytes, 5)

        self.client.pull("/sdcard/a.txt", "/tmp/a.txt")
        self.assertEqual(self.lib.pull_args, (b"/sdcard/a.txt", b"/tmp/a.txt"))

        stat = self.client.stat("/sdcard/a.txt")
        self.assertTrue(stat.exists)
        self.assertEqual(stat.size, 123)

        entries = self.client.list_dir("/sdcard")
        self.assertEqual([e.name for e in entries], ["a.txt", "b.apk"])
        self.assertEqual(entries[1].size, 11)

        self.client.remove_remote("/sdcard/a.txt")
        self.assertEqual(self.lib.removed, b"/sdcard/a.txt")

    def test_progress_cancel_and_exception(self):
        self.connect()
        with self.assertRaises(CadbError) as ctx:
            self.client.push("/tmp/a", "/data/local/tmp/a", progress=lambda p: False)
        self.assertEqual(ctx.exception.code, ErrorCode.CANCELLED)

        def boom(_progress):
            raise RuntimeError("handler failed")

        with self.assertRaises(RuntimeError):
            self.client.push("/tmp/a", "/data/local/tmp/a", progress=boom)

    def test_install_and_install_multiple(self):
        self.connect()
        seen = []
        result = self.client.install(
            "/tmp/app.apk",
            package_name="com.example.app",
            progress=lambda p: seen.append(p.percent) or True,
        )
        self.assertEqual(result.output, "Success\n")
        self.assertIsNone(result.cleanup_error)
        self.assertEqual(seen, [50])
        self.assertEqual(
            self.lib.install_args,
            (
                b"/tmp/app.apk",
                b"/data/local/tmp/cadb-install.apk",
                b"com.example.app",
            ),
        )

        self.lib.cleanup_result = int(ErrorCode.IO)
        result = self.client.install_multiple(["/tmp/base.apk", "/tmp/split.apk"])
        self.assertEqual(result.cleanup_error.code, ErrorCode.IO)
        self.assertEqual(
            self.lib.install_multiple_args,
            (
                [b"/tmp/base.apk", b"/tmp/split.apk"],
                [
                    b"/data/local/tmp/cadb-install-0.apk",
                    b"/data/local/tmp/cadb-install-1.apk",
                ],
            ),
        )
        with self.assertRaises(ValueError):
            self.client.install_multiple([])
        with self.assertRaises(ValueError):
            self.client.install_multiple(["/tmp/a.apk"], ["/x", "/y"])

    def test_auth_provider_callbacks(self):
        class Provider:
            def sign(self, challenge):
                assert challenge == b"\x01" * 20
                return b"signature"

            def public_key(self):
                return b"AAAA user@host"

        client = CadbClient(
            "192.168.1.50", auth_provider=Provider(), library=self.lib
        )
        client.connect()
        self.addCleanup(client.close)
        auth = self.lib.auth_config
        signature = ctypes.create_string_buffer(64)
        out_length = ctypes.c_size_t()
        challenge = (ctypes.c_uint8 * 20)(*([1] * 20))
        code = auth.sign(
            None, challenge, 20, ctypes.cast(signature, ctypes.POINTER(ctypes.c_uint8)),
            64, ctypes.byref(out_length),
        )
        self.assertEqual(code, 0)
        self.assertEqual(signature.raw[: out_length.value], b"signature")

        key = ctypes.create_string_buffer(64)
        code = auth.get_public_key(
            None, ctypes.cast(key, ctypes.POINTER(ctypes.c_uint8)), 64,
            ctypes.byref(out_length),
        )
        self.assertEqual(code, 0)
        self.assertEqual(key.raw[: out_length.value], b"AAAA user@host")

    def test_cancel_token(self):
        with CancelToken(library=self.lib) as token:
            self.assertFalse(token.is_triggered)
            token.trigger()
            self.assertTrue(token.is_triggered)
            token.reset()
            self.assertFalse(token.is_triggered)

    def test_error_mapping_and_version(self):
        self.assertEqual(CadbClient.library_version(library=self.lib), "0.5.0")
        error = CadbError(ErrorCode.PERMISSION_DENIED)
        self.assertEqual(error.name, "CADB_ERR_PERMISSION_DENIED")
        self.assertIn("13", str(error))
        self.assertEqual(cadb.__version__, "0.5.0")


if __name__ == "__main__":
    unittest.main()

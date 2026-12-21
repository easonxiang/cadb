# SPDX-License-Identifier: MIT
"""Synchronous Python client for libcadb.

The API mirrors the Swift and Kotlin/Android bindings: connect, shell
v2, exec, SYNC push/pull/stat/list/remove, and APK / split-APK install.
Operations block the calling thread; run them in a worker thread (or
``asyncio.to_thread``) from async code. A :class:`CancelToken` may be
triggered from any thread to cancel an in-flight operation, and a
progress handler returning ``False`` cancels a transfer.
"""

from __future__ import annotations

import ctypes
import enum
import os
import threading
from dataclasses import dataclass
from typing import Any, Callable, List, Optional, Protocol, Sequence, Union

from . import _ffi

PathLike = Union[str, os.PathLike]

DEFAULT_PORT = 5555
DEFAULT_TIMEOUT_MS = 10_000
DEFAULT_CAPACITY = 1 << 20
_INSTALL_OUTPUT_CAPACITY = 65_536
_SYNC_LIST_MAX_LIMIT = 4096
_INSTALL_MULTIPLE_MAX_APKS = 64


class ErrorCode(enum.IntEnum):
    """Mirror of the C ``cadb_err_t`` codes."""

    OK = 0
    INVALID_ARGUMENT = 1
    NO_MEMORY = 2
    IO = 3
    TIMEOUT = 4
    CANCELLED = 5
    PROTOCOL = 6
    AUTH = 7
    NOT_SUPPORTED = 8
    INSTALL = 9
    INTERNAL = 10
    COMMAND_FAILED = 11
    BUSY = 12
    PERMISSION_DENIED = 13


_ERROR_NAMES = {
    ErrorCode.OK: "CADB_OK",
    ErrorCode.INVALID_ARGUMENT: "CADB_ERR_INVALID_ARGUMENT",
    ErrorCode.NO_MEMORY: "CADB_ERR_NO_MEMORY",
    ErrorCode.IO: "CADB_ERR_IO",
    ErrorCode.TIMEOUT: "CADB_ERR_TIMEOUT",
    ErrorCode.CANCELLED: "CADB_ERR_CANCELLED",
    ErrorCode.PROTOCOL: "CADB_ERR_PROTOCOL",
    ErrorCode.AUTH: "CADB_ERR_AUTH",
    ErrorCode.NOT_SUPPORTED: "CADB_ERR_NOT_SUPPORTED",
    ErrorCode.INSTALL: "CADB_ERR_INSTALL",
    ErrorCode.INTERNAL: "CADB_ERR_INTERNAL",
    ErrorCode.COMMAND_FAILED: "CADB_ERR_COMMAND_FAILED",
    ErrorCode.BUSY: "CADB_ERR_BUSY",
    ErrorCode.PERMISSION_DENIED: "CADB_ERR_PERMISSION_DENIED",
}


class CadbError(Exception):
    """A libcadb failure, wrapping a ``cadb_err_t`` code."""

    def __init__(self, code: Union[int, ErrorCode], message: Optional[str] = None):
        try:
            self.code = ErrorCode(code)
        except ValueError:
            self.code = int(code)  # type: ignore[assignment]
        self.name = _ERROR_NAMES.get(self.code, "CADB_ERR_UNKNOWN")  # type: ignore[arg-type]
        super().__init__(message or "%s (%d)" % (self.name, int(self.code)))


def _check(code: int) -> None:
    if code != ErrorCode.OK:
        raise CadbError(code)


@dataclass(frozen=True)
class Progress:
    completed_bytes: int
    total_bytes: int
    percent: int


# Return False to cancel the transfer.
ProgressHandler = Callable[[Progress], bool]


@dataclass(frozen=True)
class ShellResult:
    exit_code: int
    stdout: bytes
    stderr: bytes
    stdout_truncated: bool = False
    stderr_truncated: bool = False

    @property
    def stdout_text(self) -> str:
        return self.stdout.decode("utf-8", errors="replace")

    @property
    def stderr_text(self) -> str:
        return self.stderr.decode("utf-8", errors="replace")


@dataclass(frozen=True)
class FileStat:
    exists: bool
    mode: int
    size: int
    mtime: int  # seconds since the Unix epoch


@dataclass(frozen=True)
class DirectoryEntry:
    name: str
    name_truncated: bool
    mode: int
    size: int
    mtime: int  # seconds since the Unix epoch


@dataclass(frozen=True)
class InstallResult:
    output: str
    output_truncated: bool = False
    cleanup_error: Optional[CadbError] = None


class AuthProvider(Protocol):
    """Supplies RSA AUTH material for classic ADB authentication.

    cadb never stores private keys: the host signs the 20-byte SHA-1
    challenge directly (PKCS#1 v1.5 DigestInfo, no second hash) and
    provides the ADB-encoded public key (``"<base64> <comment>"``).
    Wireless-debugging pairing (SPAKE2/TLS) is not part of this
    binding; pair out of band and use the session APIs.
    """

    def sign(self, challenge: bytes) -> bytes:
        ...

    def public_key(self) -> bytes:
        ...


class CancelToken:
    """Thread-safe cancellation token (``cadb_cancel_t``)."""

    def __init__(self, library: Optional[_ffi.LibraryLike] = None):
        self._lib = _ffi.load_library(library)
        handle = ctypes.c_void_p()
        _check(self._lib.cadb_cancel_create(ctypes.byref(handle)))
        if not handle.value:
            raise CadbError(ErrorCode.INTERNAL)
        self._handle: Optional[int] = handle.value

    @property
    def _ptr(self) -> Optional[int]:
        return self._handle

    def trigger(self) -> None:
        if self._handle is not None:
            self._lib.cadb_cancel_trigger(self._handle)

    def reset(self) -> None:
        if self._handle is not None:
            self._lib.cadb_cancel_reset(self._handle)

    @property
    def is_triggered(self) -> bool:
        if self._handle is None:
            return False
        return bool(self._lib.cadb_cancel_is_triggered(self._handle))

    def close(self) -> None:
        if self._handle is not None:
            self._lib.cadb_cancel_destroy(self._handle)
            self._handle = None

    def __enter__(self) -> "CancelToken":
        return self

    def __exit__(self, *exc: Any) -> None:
        self.close()


def _cancel_ptr(cancel: Optional[CancelToken]) -> Optional[int]:
    return cancel._ptr if cancel is not None else None


def _encode(value: Union[str, PathLike], what: str) -> bytes:
    text = os.fspath(value)
    if isinstance(text, bytes):
        raw = text
    else:
        raw = text.encode("utf-8")
    if b"\x00" in raw:
        raise ValueError("%s must not contain NUL bytes" % what)
    return raw


class _ProgressBridge:
    """Owns a ctypes progress callback and any handler exception."""

    def __init__(self, handler: Optional[ProgressHandler], task: bool = False):
        self.handler = handler
        self.error: Optional[BaseException] = None
        if handler is None:
            self.callback = None
        elif task:
            self.callback = _ffi.TaskProgressFn(self._on_task_progress)
        else:
            self.callback = _ffi.ProgressFn(self._on_progress)

    def _dispatch(self, progress_ptr: Any) -> int:
        if self.handler is None:
            return int(ErrorCode.OK)
        progress = progress_ptr.contents
        try:
            keep_going = self.handler(
                Progress(
                    completed_bytes=progress.completed_bytes,
                    total_bytes=progress.total_bytes,
                    percent=progress.percent,
                )
            )
        except BaseException as exc:  # re-raised on the calling thread
            self.error = exc
            return int(ErrorCode.CANCELLED)
        return int(ErrorCode.OK if keep_going else ErrorCode.CANCELLED)

    def _on_progress(self, _context: Any, progress_ptr: Any) -> int:
        return self._dispatch(progress_ptr)

    def _on_task_progress(
        self, _context: Any, _task_id: int, progress_ptr: Any
    ) -> int:
        return self._dispatch(progress_ptr)

    def raise_if_error(self) -> None:
        if self.error is not None:
            raise self.error


class CadbClient:
    """A connected cadb session to one adbd endpoint.

    The built-in transport accepts numeric IPv4/IPv6 hosts only.
    Operations on different streams may run concurrently from multiple
    threads; :meth:`close` must not race in-flight operations. After a
    protocol error or a cancelled/timed-out write, discard the client
    and reconnect.
    """

    def __init__(
        self,
        host: str,
        port: int = DEFAULT_PORT,
        timeout_ms: int = DEFAULT_TIMEOUT_MS,
        auth_provider: Optional[AuthProvider] = None,
        library: Optional[_ffi.LibraryLike] = None,
    ):
        host_bytes = _encode(host, "host")
        if not host_bytes or len(host_bytes) >= 256:
            raise ValueError("host must be 1..255 bytes")
        if not 1 <= port <= 65535:
            raise ValueError("port must be in 1..65535")
        if timeout_ms < 0:
            raise ValueError("timeout_ms must be >= 0")
        self._host = host_bytes
        self._port = port
        self._timeout_ms = timeout_ms
        self._auth_provider = auth_provider
        self._lib = _ffi.load_library(library)
        self._lock = threading.Lock()
        self._net: Optional[int] = None
        self._socket: int = -1
        self._session: Optional[int] = None
        # ctypes callbacks must outlive the session that references them.
        self._auth_callbacks: List[Any] = []

    @staticmethod
    def library_version(library: Optional[_ffi.LibraryLike] = None) -> str:
        lib = _ffi.load_library(library)
        raw = lib.cadb_version_string()
        return raw.decode("utf-8") if isinstance(raw, bytes) else str(raw)

    @property
    def is_connected(self) -> bool:
        with self._lock:
            session = self._session
        return bool(session) and bool(self._lib.cadb_is_connected(session))

    @property
    def peer_banner(self) -> Optional[str]:
        with self._lock:
            session = self._session
        if not session:
            return None
        raw = self._lib.cadb_get_peer_banner(session)
        if not raw:
            return None
        return raw.decode("utf-8", errors="replace") if isinstance(raw, bytes) else str(raw)

    @property
    def max_payload(self) -> int:
        return int(self._lib.cadb_get_max_payload(self._require_session()))

    def _require_session(self) -> int:
        with self._lock:
            session = self._session
        if not session:
            raise CadbError(ErrorCode.IO, "cadb client is not connected")
        return session

    def _make_auth_callbacks(self) -> _ffi.AuthProviderStruct:
        provider = self._auth_provider
        auth = _ffi.AuthProviderStruct()
        if provider is None:
            return auth

        def sign(_context, challenge, challenge_length, signature, capacity, out_length):
            try:
                signed = provider.sign(
                    ctypes.string_at(challenge, challenge_length)
                )
            except Exception:
                return int(ErrorCode.AUTH)
            if len(signed) > capacity:
                return int(ErrorCode.NO_MEMORY)
            ctypes.memmove(signature, signed, len(signed))
            out_length[0] = len(signed)
            return int(ErrorCode.OK)

        def public_key(_context, buffer, capacity, out_length):
            try:
                key = provider.public_key()
            except Exception:
                return int(ErrorCode.AUTH)
            if len(key) > capacity:
                return int(ErrorCode.NO_MEMORY)
            ctypes.memmove(buffer, key, len(key))
            out_length[0] = len(key)
            return int(ErrorCode.OK)

        sign_cb = _ffi.SignFn(sign)
        key_cb = _ffi.PublicKeyFn(public_key)
        self._auth_callbacks = [sign_cb, key_cb]
        auth.sign = sign_cb
        auth.get_public_key = key_cb
        return auth

    def connect(self, cancel: Optional[CancelToken] = None) -> None:
        with self._lock:
            if self._session is not None:
                raise CadbError(ErrorCode.BUSY, "cadb client is already connected")
        lib = self._lib
        net_config = _ffi.NetConfigStruct()
        net_config.default_timeout_ms = self._timeout_ms
        net = ctypes.c_void_p()
        _check(lib.cadb_net_create(ctypes.byref(net_config), ctypes.byref(net)))
        if not net.value:
            raise CadbError(ErrorCode.INTERNAL)

        endpoint = _ffi.EndpointStruct()
        endpoint.host = self._host
        endpoint.port = self._port
        socket = ctypes.c_ssize_t(-1)
        try:
            _check(
                lib.cadb_net_connect(
                    net.value,
                    ctypes.byref(endpoint),
                    self._timeout_ms,
                    _cancel_ptr(cancel),
                    ctypes.byref(socket),
                )
            )
        except BaseException:
            lib.cadb_net_destroy(net.value)
            raise

        config = _ffi.ConfigStruct()
        config.net = net.value
        config.socket_handle = socket.value
        config.timeout_ms = self._timeout_ms
        config.auth = self._make_auth_callbacks()
        session = ctypes.c_void_p()
        try:
            _check(lib.cadb_create(ctypes.byref(config), ctypes.byref(session)))
            if not session.value:
                raise CadbError(ErrorCode.INTERNAL)
            _check(lib.cadb_connect(session.value, _cancel_ptr(cancel)))
        except BaseException:
            if session.value:
                lib.cadb_destroy(session.value)
            lib.cadb_net_close(net.value, socket.value)
            lib.cadb_net_destroy(net.value)
            raise

        with self._lock:
            self._net = net.value
            self._socket = socket.value
            self._session = session.value

    def close(self) -> None:
        with self._lock:
            session, net, socket = self._session, self._net, self._socket
            self._session = None
            self._net = None
            self._socket = -1
        if session:
            self._lib.cadb_destroy(session)
        if net:
            if socket != -1:
                self._lib.cadb_net_close(net, socket)
            self._lib.cadb_net_destroy(net)

    def __enter__(self) -> "CadbClient":
        self.connect()
        return self

    def __exit__(self, *exc: Any) -> None:
        self.close()

    def shell(
        self,
        command: str,
        capacity: int = DEFAULT_CAPACITY,
        cancel: Optional[CancelToken] = None,
    ) -> ShellResult:
        """Run a shell v2 command; output past ``capacity`` per stream
        is drained and flagged truncated. The exit code is data, not
        an exception."""
        if capacity < 0:
            raise ValueError("capacity must be >= 0")
        session = self._require_session()
        stdout_buf = ctypes.create_string_buffer(capacity) if capacity else None
        stderr_buf = ctypes.create_string_buffer(capacity) if capacity else None
        result = _ffi.ShellV2ResultStruct()
        _check(
            self._lib.cadb_exec_shell_v2(
                session,
                _encode(command, "command"),
                ctypes.cast(stdout_buf, ctypes.POINTER(ctypes.c_uint8))
                if stdout_buf is not None
                else None,
                capacity,
                ctypes.cast(stderr_buf, ctypes.POINTER(ctypes.c_uint8))
                if stderr_buf is not None
                else None,
                capacity,
                ctypes.byref(result),
                _cancel_ptr(cancel),
            )
        )
        return ShellResult(
            exit_code=result.exit_code,
            stdout=stdout_buf.raw[: result.stdout_length] if stdout_buf else b"",
            stderr=stderr_buf.raw[: result.stderr_length] if stderr_buf else b"",
            stdout_truncated=bool(result.stdout_truncated),
            stderr_truncated=bool(result.stderr_truncated),
        )

    def exec(
        self,
        service: str,
        capacity: int = DEFAULT_CAPACITY,
        cancel: Optional[CancelToken] = None,
    ) -> bytes:
        """Open a service stream, drain its output, and close it."""
        if capacity < 0:
            raise ValueError("capacity must be >= 0")
        session = self._require_session()
        buffer = ctypes.create_string_buffer(capacity) if capacity else None
        length = ctypes.c_size_t()
        _check(
            self._lib.cadb_exec(
                session,
                _encode(service, "service"),
                ctypes.cast(buffer, ctypes.POINTER(ctypes.c_uint8))
                if buffer is not None
                else None,
                capacity,
                ctypes.byref(length),
                _cancel_ptr(cancel),
            )
        )
        return buffer.raw[: length.value] if buffer else b""

    def _with_sync(self, progress: Optional[ProgressHandler], body: Callable[[int, _ProgressBridge], Any]) -> Any:
        session = self._require_session()
        bridge = _ProgressBridge(progress)
        config = _ffi.SyncConfigStruct()
        config.adb = session
        if bridge.callback is not None:
            config.progress = bridge.callback
        sync = ctypes.c_void_p()
        _check(self._lib.cadb_sync_create(ctypes.byref(config), ctypes.byref(sync)))
        if not sync.value:
            raise CadbError(ErrorCode.INTERNAL)
        try:
            return body(sync.value, bridge)
        finally:
            self._lib.cadb_sync_destroy(sync.value)

    def push(
        self,
        local_path: PathLike,
        remote_path: str,
        mode: int = 0o644,
        progress: Optional[ProgressHandler] = None,
        cancel: Optional[CancelToken] = None,
    ) -> None:
        def body(sync: int, bridge: _ProgressBridge) -> None:
            try:
                _check(
                    self._lib.cadb_sync_push_file(
                        sync,
                        _encode(local_path, "local_path"),
                        _encode(remote_path, "remote_path"),
                        mode,
                        _cancel_ptr(cancel),
                    )
                )
            except CadbError:
                bridge.raise_if_error()
                raise

        self._with_sync(progress, body)

    def pull(
        self,
        remote_path: str,
        local_path: PathLike,
        progress: Optional[ProgressHandler] = None,
        cancel: Optional[CancelToken] = None,
    ) -> None:
        def body(sync: int, bridge: _ProgressBridge) -> None:
            try:
                _check(
                    self._lib.cadb_sync_pull_file(
                        sync,
                        _encode(remote_path, "remote_path"),
                        _encode(local_path, "local_path"),
                        _cancel_ptr(cancel),
                    )
                )
            except CadbError:
                bridge.raise_if_error()
                raise

        self._with_sync(progress, body)

    def stat(
        self, remote_path: str, cancel: Optional[CancelToken] = None
    ) -> FileStat:
        def body(sync: int, _bridge: _ProgressBridge) -> FileStat:
            stat = _ffi.SyncStatStruct()
            _check(
                self._lib.cadb_sync_stat(
                    sync,
                    _encode(remote_path, "remote_path"),
                    ctypes.byref(stat),
                    _cancel_ptr(cancel),
                )
            )
            return FileStat(
                exists=bool(stat.exists),
                mode=stat.mode,
                size=stat.size,
                mtime=stat.mtime,
            )

        return self._with_sync(None, body)

    def list_dir(
        self,
        remote_path: str,
        limit: int = 512,
        cancel: Optional[CancelToken] = None,
    ) -> List[DirectoryEntry]:
        """List a remote directory (at most ``limit`` entries stored;
        extra entries are drained by libcadb)."""
        if not 0 <= limit <= _SYNC_LIST_MAX_LIMIT:
            raise ValueError("limit must be in 0..%d" % _SYNC_LIST_MAX_LIMIT)

        def body(sync: int, _bridge: _ProgressBridge) -> List[DirectoryEntry]:
            entries = (_ffi.SyncEntryStruct * limit)() if limit else None
            count = ctypes.c_size_t()
            truncated = ctypes.c_bool()
            _check(
                self._lib.cadb_sync_list(
                    sync,
                    _encode(remote_path, "remote_path"),
                    entries,
                    limit,
                    ctypes.byref(count),
                    ctypes.byref(truncated),
                    _cancel_ptr(cancel),
                )
            )
            result = []
            for index in range(count.value):
                entry = entries[index]
                result.append(
                    DirectoryEntry(
                        name=bytes(entry.name[: entry.name_length]).decode(
                            "utf-8", errors="replace"
                        ),
                        name_truncated=bool(entry.name_truncated),
                        mode=entry.mode,
                        size=entry.size,
                        mtime=entry.mtime,
                    )
                )
            return result

        return self._with_sync(None, body)

    def remove_remote(
        self, remote_path: str, cancel: Optional[CancelToken] = None
    ) -> None:
        def body(sync: int, _bridge: _ProgressBridge) -> None:
            _check(
                self._lib.cadb_sync_remove_remote(
                    sync, _encode(remote_path, "remote_path"), _cancel_ptr(cancel)
                )
            )

        self._with_sync(None, body)

    def _with_runner(
        self, progress: Optional[ProgressHandler], body: Callable[[int, _ProgressBridge], Any]
    ) -> Any:
        session = self._require_session()
        sync_config = _ffi.SyncConfigStruct()
        sync_config.adb = session
        sync = ctypes.c_void_p()
        _check(
            self._lib.cadb_sync_create(ctypes.byref(sync_config), ctypes.byref(sync))
        )
        if not sync.value:
            raise CadbError(ErrorCode.INTERNAL)
        try:
            bridge = _ProgressBridge(progress, task=True)
            config = _ffi.TaskConfigStruct()
            config.adb = session
            config.sync = sync.value
            if bridge.callback is not None:
                config.progress = bridge.callback
            runner = ctypes.c_void_p()
            _check(
                self._lib.cadb_task_runner_create(
                    ctypes.byref(config), ctypes.byref(runner)
                )
            )
            if not runner.value:
                raise CadbError(ErrorCode.INTERNAL)
            try:
                return body(runner.value, bridge)
            finally:
                self._lib.cadb_task_runner_destroy(runner.value)
        finally:
            self._lib.cadb_sync_destroy(sync.value)

    @staticmethod
    def _install_result(
        output: Any, length: int, truncated: bool, task: _ffi.TaskInfoStruct
    ) -> InstallResult:
        return InstallResult(
            output=output.raw[:length].decode("utf-8", errors="replace"),
            output_truncated=truncated,
            cleanup_error=(
                CadbError(task.cleanup_result)
                if task.cleanup_result != ErrorCode.OK
                else None
            ),
        )

    def install(
        self,
        apk_path: PathLike,
        remote_temp_path: str = "/data/local/tmp/cadb-install.apk",
        package_name: Optional[str] = None,
        progress: Optional[ProgressHandler] = None,
        cancel: Optional[CancelToken] = None,
    ) -> InstallResult:
        def body(runner: int, bridge: _ProgressBridge) -> InstallResult:
            output = ctypes.create_string_buffer(_INSTALL_OUTPUT_CAPACITY)
            length = ctypes.c_size_t()
            truncated = ctypes.c_bool()
            request = _ffi.InstallApkRequestStruct()
            request.local_apk_path = _encode(apk_path, "apk_path")
            request.remote_temp_path = _encode(remote_temp_path, "remote_temp_path")
            request.package_name = (
                _encode(package_name, "package_name") if package_name else None
            )
            request.install_output = ctypes.cast(
                output, ctypes.POINTER(ctypes.c_char)
            )
            request.install_output_capacity = _INSTALL_OUTPUT_CAPACITY
            request.install_output_length = ctypes.pointer(length)
            request.install_output_truncated = ctypes.pointer(truncated)
            task = _ffi.TaskInfoStruct()
            try:
                _check(
                    self._lib.cadb_task_install_apk(
                        runner, ctypes.byref(request), _cancel_ptr(cancel), ctypes.byref(task)
                    )
                )
            except CadbError:
                bridge.raise_if_error()
                raise
            return self._install_result(output, length.value, bool(truncated.value), task)

        return self._with_runner(progress, body)

    def install_multiple(
        self,
        apk_paths: Sequence[PathLike],
        remote_temp_paths: Optional[Sequence[str]] = None,
        package_name: Optional[str] = None,
        progress: Optional[ProgressHandler] = None,
        cancel: Optional[CancelToken] = None,
    ) -> InstallResult:
        """Install a base APK plus config splits in one
        ``pm install-multiple``. Remote temp paths default to
        ``/data/local/tmp/cadb-install-<index>.apk``."""
        if not 1 <= len(apk_paths) <= _INSTALL_MULTIPLE_MAX_APKS:
            raise ValueError(
                "apk_paths must contain 1..%d paths" % _INSTALL_MULTIPLE_MAX_APKS
            )
        if remote_temp_paths is None:
            remote_temp_paths = [
                "/data/local/tmp/cadb-install-%d.apk" % index
                for index in range(len(apk_paths))
            ]
        if len(remote_temp_paths) != len(apk_paths):
            raise ValueError("remote_temp_paths must match apk_paths in length")
        local_encoded = [_encode(path, "apk_path") for path in apk_paths]
        remote_encoded = [
            _encode(path, "remote_temp_path") for path in remote_temp_paths
        ]

        def body(runner: int, bridge: _ProgressBridge) -> InstallResult:
            local_array = (ctypes.c_char_p * len(local_encoded))(*local_encoded)
            remote_array = (ctypes.c_char_p * len(remote_encoded))(*remote_encoded)
            output = ctypes.create_string_buffer(_INSTALL_OUTPUT_CAPACITY)
            length = ctypes.c_size_t()
            truncated = ctypes.c_bool()
            request = _ffi.InstallMultipleRequestStruct()
            request.local_apk_paths = local_array
            request.remote_temp_paths = remote_array
            request.apk_count = len(local_encoded)
            request.package_name = (
                _encode(package_name, "package_name") if package_name else None
            )
            request.install_output = ctypes.cast(
                output, ctypes.POINTER(ctypes.c_char)
            )
            request.install_output_capacity = _INSTALL_OUTPUT_CAPACITY
            request.install_output_length = ctypes.pointer(length)
            request.install_output_truncated = ctypes.pointer(truncated)
            task = _ffi.TaskInfoStruct()
            try:
                _check(
                    self._lib.cadb_task_install_multiple(
                        runner, ctypes.byref(request), _cancel_ptr(cancel), ctypes.byref(task)
                    )
                )
            except CadbError:
                bridge.raise_if_error()
                raise
            return self._install_result(output, length.value, bool(truncated.value), task)

        return self._with_runner(progress, body)

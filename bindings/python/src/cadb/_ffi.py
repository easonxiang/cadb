# SPDX-License-Identifier: MIT
"""ctypes declarations for the public libcadb C ABI.

Only the symbols used by the Python client are declared. Struct layouts
mirror ``include/cadb/*.h`` exactly; opaque handles stay ``c_void_p``.
"""

from __future__ import annotations

import ctypes
import ctypes.util
import os
import sys
from pathlib import Path
from typing import Any, Iterable, List, Optional, Union

LibraryLike = Union[str, os.PathLike, Any]

_ENV_VAR = "CADB_LIBRARY"


class CadbLibraryError(RuntimeError):
    """Raised when the native libcadb shared library cannot be loaded."""


class ProgressStruct(ctypes.Structure):
    _fields_ = [
        ("completed_bytes", ctypes.c_uint64),
        ("total_bytes", ctypes.c_uint64),
        ("percent", ctypes.c_uint32),
    ]


class EndpointStruct(ctypes.Structure):
    _fields_ = [
        ("host", ctypes.c_char * 256),
        ("port", ctypes.c_uint16),
    ]


class NetConfigStruct(ctypes.Structure):
    _fields_ = [
        ("ops", ctypes.c_void_p),
        ("context", ctypes.c_void_p),
        ("default_timeout_ms", ctypes.c_uint32),
    ]


SignFn = ctypes.CFUNCTYPE(
    ctypes.c_int,
    ctypes.c_void_p,
    ctypes.POINTER(ctypes.c_uint8),
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_uint8),
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t),
)
PublicKeyFn = ctypes.CFUNCTYPE(
    ctypes.c_int,
    ctypes.c_void_p,
    ctypes.POINTER(ctypes.c_uint8),
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t),
)
ProgressFn = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ProgressStruct)
)
TaskProgressFn = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64, ctypes.POINTER(ProgressStruct)
)


class AuthProviderStruct(ctypes.Structure):
    _fields_ = [
        ("context", ctypes.c_void_p),
        ("sign", SignFn),
        ("get_public_key", PublicKeyFn),
    ]


class ConfigStruct(ctypes.Structure):
    _fields_ = [
        ("net", ctypes.c_void_p),
        ("socket_handle", ctypes.c_ssize_t),  # cadb_socket_t is intptr_t
        ("protocol_version", ctypes.c_uint32),
        ("max_payload", ctypes.c_uint32),
        ("timeout_ms", ctypes.c_uint32),
        ("auth_timeout_ms", ctypes.c_uint32),
        ("banner", ctypes.c_char_p),
        ("auth", AuthProviderStruct),
    ]


class ShellV2ResultStruct(ctypes.Structure):
    _fields_ = [
        ("exit_code", ctypes.c_int),
        ("stdout_length", ctypes.c_size_t),
        ("stderr_length", ctypes.c_size_t),
        ("stdout_total_bytes", ctypes.c_uint64),
        ("stderr_total_bytes", ctypes.c_uint64),
        ("stdout_truncated", ctypes.c_bool),
        ("stderr_truncated", ctypes.c_bool),
    ]


class SyncConfigStruct(ctypes.Structure):
    _fields_ = [
        ("adb", ctypes.c_void_p),
        ("chunk_size", ctypes.c_size_t),
        ("progress", ProgressFn),
        ("progress_context", ctypes.c_void_p),
    ]


class SyncStatStruct(ctypes.Structure):
    _fields_ = [
        ("mode", ctypes.c_uint32),
        ("size", ctypes.c_uint64),
        ("mtime", ctypes.c_uint32),
        ("exists", ctypes.c_bool),
    ]


class SyncEntryStruct(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char * 256),
        ("name_length", ctypes.c_size_t),
        ("name_truncated", ctypes.c_bool),
        ("mode", ctypes.c_uint32),
        ("size", ctypes.c_uint64),
        ("mtime", ctypes.c_uint32),
    ]


class TaskConfigStruct(ctypes.Structure):
    _fields_ = [
        ("adb", ctypes.c_void_p),
        ("sync", ctypes.c_void_p),
        ("progress", TaskProgressFn),
        ("progress_context", ctypes.c_void_p),
        ("update", ctypes.c_void_p),
    ]


class InstallApkRequestStruct(ctypes.Structure):
    _fields_ = [
        ("local_apk_path", ctypes.c_char_p),
        ("remote_temp_path", ctypes.c_char_p),
        ("package_name", ctypes.c_char_p),
        ("install_output", ctypes.POINTER(ctypes.c_char)),
        ("install_output_capacity", ctypes.c_size_t),
        ("install_output_length", ctypes.POINTER(ctypes.c_size_t)),
        ("install_output_truncated", ctypes.POINTER(ctypes.c_bool)),
    ]


class InstallMultipleRequestStruct(ctypes.Structure):
    _fields_ = [
        ("local_apk_paths", ctypes.POINTER(ctypes.c_char_p)),
        ("remote_temp_paths", ctypes.POINTER(ctypes.c_char_p)),
        ("apk_count", ctypes.c_size_t),
        ("package_name", ctypes.c_char_p),
        ("install_output", ctypes.POINTER(ctypes.c_char)),
        ("install_output_capacity", ctypes.c_size_t),
        ("install_output_length", ctypes.POINTER(ctypes.c_size_t)),
        ("install_output_truncated", ctypes.POINTER(ctypes.c_bool)),
    ]


class TaskInfoStruct(ctypes.Structure):
    _fields_ = [
        ("task_id", ctypes.c_uint64),
        ("kind", ctypes.c_int),
        ("state", ctypes.c_int),
        ("result", ctypes.c_int),
        ("stage", ctypes.c_int),
        ("cleanup_result", ctypes.c_int),
    ]


def _candidate_names() -> List[str]:
    if sys.platform == "win32":
        return ["cadb.dll", "libcadb.dll"]
    if sys.platform == "darwin":
        return ["libcadb.dylib"]
    return ["libcadb.so"]


def _bundled_candidates() -> Iterable[Path]:
    # Platform wheels may bundle the shared library next to the package
    # (cadb/_libs/); source installs simply have no such directory.
    libs_dir = Path(__file__).resolve().parent / "_libs"
    for name in _candidate_names():
        yield libs_dir / name


def load_library(library: Optional[LibraryLike] = None) -> Any:
    """Load libcadb, or return an already-loaded / fake library object.

    Resolution order: explicit path or object, ``$CADB_LIBRARY``, a
    bundled ``cadb/_libs/`` copy (platform wheels), then the system
    library search path.
    """
    if library is not None and not isinstance(library, (str, os.PathLike)):
        _bind(library)
        return library

    tried: List[str] = []
    explicit = library if library is not None else os.environ.get(_ENV_VAR)
    if explicit:
        tried.append(str(explicit))
        try:
            lib = ctypes.CDLL(str(explicit))
        except OSError as exc:
            raise CadbLibraryError(
                "could not load libcadb from %r: %s" % (str(explicit), exc)
            ) from exc
        _bind(lib)
        return lib

    for candidate in _bundled_candidates():
        if candidate.is_file():
            tried.append(str(candidate))
            try:
                lib = ctypes.CDLL(str(candidate))
            except OSError:
                continue
            _bind(lib)
            return lib

    found = ctypes.util.find_library("cadb")
    names = ([found] if found else []) + _candidate_names()
    for name in names:
        tried.append(name)
        try:
            lib = ctypes.CDLL(name)
        except OSError:
            continue
        _bind(lib)
        return lib

    raise CadbLibraryError(
        "could not find the libcadb shared library (tried: %s). "
        "Build cadb with -DBUILD_SHARED_LIBS=ON and set %s to the "
        "resulting libcadb path, or install libcadb system-wide."
        % (", ".join(tried), _ENV_VAR)
    )


def _bind(lib: Any) -> None:
    """Declare argument/return types for every symbol the client uses."""
    void_p = ctypes.c_void_p
    size_t = ctypes.c_size_t
    cancel_p = void_p
    signatures = {
        "cadb_version_string": ([], ctypes.c_char_p),
        "cadb_version_number": ([], ctypes.c_uint),
        "cadb_err_str": ([ctypes.c_int], ctypes.c_char_p),
        "cadb_cancel_create": ([ctypes.POINTER(void_p)], ctypes.c_int),
        "cadb_cancel_destroy": ([void_p], None),
        "cadb_cancel_trigger": ([void_p], None),
        "cadb_cancel_reset": ([void_p], None),
        "cadb_cancel_is_triggered": ([void_p], ctypes.c_bool),
        "cadb_net_create": (
            [ctypes.POINTER(NetConfigStruct), ctypes.POINTER(void_p)],
            ctypes.c_int,
        ),
        "cadb_net_destroy": ([void_p], None),
        "cadb_net_connect": (
            [
                void_p,
                ctypes.POINTER(EndpointStruct),
                ctypes.c_uint32,
                cancel_p,
                ctypes.POINTER(ctypes.c_ssize_t),
            ],
            ctypes.c_int,
        ),
        "cadb_net_close": ([void_p, ctypes.c_ssize_t], None),
        "cadb_create": (
            [ctypes.POINTER(ConfigStruct), ctypes.POINTER(void_p)],
            ctypes.c_int,
        ),
        "cadb_destroy": ([void_p], None),
        "cadb_connect": ([void_p, cancel_p], ctypes.c_int),
        "cadb_is_connected": ([void_p], ctypes.c_bool),
        "cadb_get_max_payload": ([void_p], ctypes.c_uint32),
        "cadb_get_peer_banner": ([void_p], ctypes.c_char_p),
        "cadb_exec": (
            [
                void_p,
                ctypes.c_char_p,
                ctypes.POINTER(ctypes.c_uint8),
                size_t,
                ctypes.POINTER(size_t),
                cancel_p,
            ],
            ctypes.c_int,
        ),
        "cadb_exec_shell_v2": (
            [
                void_p,
                ctypes.c_char_p,
                ctypes.POINTER(ctypes.c_uint8),
                size_t,
                ctypes.POINTER(ctypes.c_uint8),
                size_t,
                ctypes.POINTER(ShellV2ResultStruct),
                cancel_p,
            ],
            ctypes.c_int,
        ),
        "cadb_sync_create": (
            [ctypes.POINTER(SyncConfigStruct), ctypes.POINTER(void_p)],
            ctypes.c_int,
        ),
        "cadb_sync_destroy": ([void_p], None),
        "cadb_sync_push_file": (
            [void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32, cancel_p],
            ctypes.c_int,
        ),
        "cadb_sync_pull_file": (
            [void_p, ctypes.c_char_p, ctypes.c_char_p, cancel_p],
            ctypes.c_int,
        ),
        "cadb_sync_stat": (
            [void_p, ctypes.c_char_p, ctypes.POINTER(SyncStatStruct), cancel_p],
            ctypes.c_int,
        ),
        "cadb_sync_list": (
            [
                void_p,
                ctypes.c_char_p,
                ctypes.POINTER(SyncEntryStruct),
                size_t,
                ctypes.POINTER(size_t),
                ctypes.POINTER(ctypes.c_bool),
                cancel_p,
            ],
            ctypes.c_int,
        ),
        "cadb_sync_remove_remote": (
            [void_p, ctypes.c_char_p, cancel_p],
            ctypes.c_int,
        ),
        "cadb_task_runner_create": (
            [ctypes.POINTER(TaskConfigStruct), ctypes.POINTER(void_p)],
            ctypes.c_int,
        ),
        "cadb_task_runner_destroy": ([void_p], None),
        "cadb_task_install_apk": (
            [
                void_p,
                ctypes.POINTER(InstallApkRequestStruct),
                cancel_p,
                ctypes.POINTER(TaskInfoStruct),
            ],
            ctypes.c_int,
        ),
        "cadb_task_install_multiple": (
            [
                void_p,
                ctypes.POINTER(InstallMultipleRequestStruct),
                cancel_p,
                ctypes.POINTER(TaskInfoStruct),
            ],
            ctypes.c_int,
        ),
    }
    for name, (argtypes, restype) in signatures.items():
        fn = getattr(lib, name)
        try:
            fn.argtypes = argtypes
            fn.restype = restype
        except (AttributeError, TypeError):
            # Plain Python callables used as fakes in tests may not
            # accept attribute assignment; real CDLL functions do.
            pass

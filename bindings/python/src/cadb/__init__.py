# SPDX-License-Identifier: MIT
"""Python binding for cadb, the C11 ADB client library.

Thin ctypes wrapper over the libcadb shared library; see
``bindings/python/README.md`` in the cadb repository.
"""

from ._ffi import CadbLibraryError, load_library
from .client import (
    DEFAULT_CAPACITY,
    DEFAULT_PORT,
    DEFAULT_TIMEOUT_MS,
    AuthProvider,
    CadbClient,
    CadbError,
    CancelToken,
    DirectoryEntry,
    ErrorCode,
    FileStat,
    InstallResult,
    Progress,
    ProgressHandler,
    ShellResult,
)

__version__ = "0.5.0"

__all__ = [
    "DEFAULT_CAPACITY",
    "DEFAULT_PORT",
    "DEFAULT_TIMEOUT_MS",
    "AuthProvider",
    "CadbClient",
    "CadbError",
    "CadbLibraryError",
    "CancelToken",
    "DirectoryEntry",
    "ErrorCode",
    "FileStat",
    "InstallResult",
    "Progress",
    "ProgressHandler",
    "ShellResult",
    "__version__",
    "load_library",
]
